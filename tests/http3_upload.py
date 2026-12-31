"""HTTP/3 (QUIC) upload, archive upload, resumable, delta, fallback, and cross-protocol resume tests."""
import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import tempfile

from http3_download import H3Fixture, digest, free_udp_port
from server import process

MIB = 1024 * 1024
CHECKPOINT = 8 * MIB


class H3UploadFixture(H3Fixture):
    def __init__(self, cli, root, http3_enabled=True, max_packet=1452, uso="auto"):
        super().__init__(cli, root, http3_enabled=http3_enabled, max_packet=max_packet, uso=uso)
        self.base = [
            *self.base,
            "--resumable-upload", "http",
            "--archive-receipts", "sqlite",
        ]

    def uargs(self, op, *args, protocol=None, http3_port=None, max_packet=None):
        cmd = [str(self.cli), "upload"]
        if op != "upload":
            cmd.append(op)
        if op != "receipt":
            cmd.extend(["--state-dir", str(self.state)])
        cmd.append("--password-stdin")
        if protocol:
            cmd.extend(["--protocol", protocol])
        if http3_port is not None:
            cmd.extend(["--http3-port", str(http3_port)])
        if max_packet is not None:
            cmd.extend(["--http3-max-packet", str(max_packet)])
        if "--task" not in args:
            cmd.extend(["--server", self.origin, "--username", "user"])
        if op == "upload":
            cmd.extend(["--destination", str(self.destination)])
        return [str(x) for x in (*cmd, *args)]

    def run_upload(self, op, *args, protocol=None, http3_port=None, max_packet=None, error=False,
                   secret=None, ca_file=None):
        cmd = self.uargs(op, *args, protocol=protocol, http3_port=http3_port, max_packet=max_packet)
        env = dict(self.env)
        if ca_file is not None:
            env["SSL_CERT_FILE"] = str(ca_file)
            cmd.extend(["--tls-ca-file", str(ca_file)])
        res = subprocess.run(
            cmd,
            cwd=self.root,
            env=env,
            input=(self.secret if secret is None else secret) + "\n",
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        if error:
            assert res.returncode != 0, f"Expected failure, got 0: {res.stdout}\n{res.stderr}"
            return res.stderr
        assert res.returncode == 0, f"Upload CLI failed ({res.returncode}): {res.stdout}\n{res.stderr}"
        return [json.loads(line) for line in res.stdout.splitlines() if line.strip().startswith("{")]


def interrupt_upload(f, src, protocol, http3_port=None):
    cmd = f.uargs("upload", "--source", src, "--resume-mode", "required",
                  protocol=protocol, http3_port=http3_port)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
                          creationflags=flags) as child:
        child.stdin.write(f.secret + "\n")
        child.stdin.close()
        try:
            for line in child.stderr:
                if not line.startswith("{"):
                    continue
                step = json.loads(line)
                if step.get("confirmed", 0) < CHECKPOINT:
                    continue
                child.kill()
                child.wait(timeout=10)
                return step["task"]
        finally:
            if child.poll() is None:
                child.kill()
    raise AssertionError("No upload checkpoint reached before upload finished")


def test_disabled(cli, root):
    f = H3UploadFixture(cli, root, http3_enabled=False)
    src = f.root / "off_up.bin"
    data = secrets.token_bytes(65536)
    src.write_bytes(data)
    with process(f.base, f.root):
        err = f.run_upload("upload", "--source", src, "--resume-mode", "off",
                           protocol="http3", error=True)
        assert "without HTTP/3" in err, err
        row, = f.run_upload("upload", "--source", src, "--resume-mode", "off",
                            protocol="http3-auto")
        assert row["state"] == "UPLOADED"
        assert (f.destination / src.name).read_bytes() == data
    print("PASS HTTP/3 upload disabled-build rejection and http3-auto fallback")


def test_enabled(cli, root):
    f = H3UploadFixture(cli, root, http3_enabled=True, max_packet=1452, uso="auto")
    empty = f.root / "empty_up.dat"
    empty.touch()
    small = f.root / "上传 短尾+ %.dat"
    small_data = secrets.token_bytes(377)
    small.write_bytes(small_data)
    mid = f.root / "multi_ckpt_up.bin"
    mid_data = secrets.token_bytes(2 * CHECKPOINT + 377)
    mid.write_bytes(mid_data)
    batch_dir = f.root / "batch_up16"
    batch_dir.mkdir()
    batch_files = []
    for i in range(16):
        p = batch_dir / f"u{i}.bin"
        p.write_bytes(secrets.token_bytes(2 * MIB + i * 19))
        batch_files.append(p)
    arc_dir = f.root / "arc_up_src"
    (arc_dir / "nested").mkdir(parents=True)
    (arc_dir / "a.txt").write_text("alpha-http3-upload", encoding="utf-8")
    (arc_dir / "nested" / "b.bin").write_bytes(secrets.token_bytes(512 * 1024 + 29))

    with process(f.base, f.root):
        login = f.login()
        # 1. Verify capabilities.http3.upload == True
        with closing(f.connect()) as c:
            c.request("GET", "/service/capabilities", headers=login)
            resp = c.getresponse()
            body = json.loads(resp.read())
            assert resp.status == 200
            assert body["http3"] == {"version": 1, "port": f.h3_port, "download": True, "upload": True}, body.get("http3")
            alt = resp.getheader("Alt-Svc")
            assert alt and f'h3=":{f.h3_port}"' in alt, alt
        print("PASS capabilities.http3.upload == true")

        # 2. Ordinary uploads (empty, small Unicode, 16MiB+377B) + conflict/overwrite
        for proto in ("http3", "http3-auto"):
            for target_file, raw in ((empty, b""), (small, small_data), (mid, mid_data)):
                row, = f.run_upload("upload", "--source", target_file, "--resume-mode", "off",
                                    "--confirmed", protocol=proto)
                assert row["state"] == "UPLOADED", row
                assert (f.destination / target_file.name).read_bytes() == raw
                (f.destination / target_file.name).unlink()
        f.run_upload("upload", "--source", small, "--resume-mode", "off", protocol="http3")
        f.run_upload("upload", "--source", small, "--resume-mode", "off", protocol="http3", error=True)
        f.run_upload("upload", "--source", small, "--resume-mode", "off", "--confirmed", protocol="http3")
        (f.destination / small.name).unlink()
        print("PASS ordinary uploads (empty, Unicode, 16MiB+377B, conflict/overwrite) over http3/http3-auto")

        # 3. Resumable upload (stream Upload-Stream: 1 NDJSON acks) over http3
        row, = f.run_upload("upload", "--source", mid, "--resume-mode", "required",
                            "--confirmed", protocol="http3")
        assert row["state"] == "COMMITTED" and row["sha256"] == digest(mid_data), row
        assert (f.destination / mid.name).read_bytes() == mid_data
        print("PASS resumable streaming upload (Upload-Stream: 1) over http3")

        # 4. Delta resumable upload over http3
        mutated = bytearray(mid_data)
        mutated[1024:2048] = secrets.token_bytes(1024)
        mid.write_bytes(mutated)
        drow, = f.run_upload("upload", "--source", mid, "--delta", "--confirmed", protocol="http3")
        assert drow["state"] == "COMMITTED" and drow["sha256"] == digest(mutated), drow
        assert (f.destination / mid.name).read_bytes() == bytes(mutated)
        (f.destination / mid.name).unlink()
        print("PASS delta resumable upload over http3")

        # 5. Reuse lanes, then start all 16 file operations together.
        for jobs, files in ((4, batch_files[:8]), (16, batch_files)):
            src_args = [arg for path in files for arg in ("--source", path)]
            rows = f.run_upload("upload", *src_args, "--jobs", str(jobs), "--resume-mode", "off",
                                protocol="http3")
            assert len(rows) == len(files)
            assert {r["fileName"] for r in rows} == {path.name for path in files}
            assert all(r["state"] == "UPLOADED" and r["committedOffset"] == r["fileSize"]
                       for r in rows)
            for path in files:
                dst = f.destination / path.name
                assert dst.read_bytes() == path.read_bytes()
                dst.unlink()
            print("PASS concurrent HTTP/3 upload", jobs)

        # 6. Cross-protocol upload resume: H3 -> H1.1 and H1.1 -> H3
        large = f.root / "resume_cross_up.bin"
        large_data = secrets.token_bytes(32 * MIB + 377)
        large.write_bytes(large_data)
        t1 = interrupt_upload(f, large, protocol="http3", http3_port=f.h3_port)
        res1, = f.run_upload("resume", "--task", t1, protocol="http")
        assert res1["state"] == "COMMITTED" and res1["sha256"] == digest(large_data), res1
        assert (f.destination / large.name).read_bytes() == large_data
        (f.destination / large.name).unlink()

        t2 = interrupt_upload(f, large, protocol="http")
        res2, = f.run_upload("resume", "--task", t2, protocol="http3", http3_port=f.h3_port)
        assert res2["state"] == "COMMITTED" and res2["sha256"] == digest(large_data), res2
        assert (f.destination / large.name).read_bytes() == large_data
        (f.destination / large.name).unlink()
        print("PASS cross-protocol upload resume H3->H1.1 and H1.1->H3")

        # 7. Archive upload (tar, zstd, zip) + Content-Digest trailer + receipt query over http3
        for method, codec in (("tar", ""), ("zstd", ""), ("zip", "deflate")):
            ext_dir = f.destination / f"arc_ext_{method}"
            ext_dir.mkdir(parents=True, exist_ok=True)
            saved_dest = f.destination
            f.destination = ext_dir
            try:
                cmd_args = ["--archive", "--source", arc_dir, "--method", method]
                if codec:
                    cmd_args.extend(["--codec", codec])
                arow, = f.run_upload("upload", *cmd_args, protocol="http3")
            finally:
                f.destination = saved_dest
            assert arow["state"] == "COMMITTED" and arow["protocol"] == "http3", arow
            assert (ext_dir / "arc_up_src" / "a.txt").read_text(encoding="utf-8") == "alpha-http3-upload"
            assert (ext_dir / "arc_up_src" / "nested" / "b.bin").read_bytes() == (arc_dir / "nested" / "b.bin").read_bytes()
            if arow.get("receiptId"):
                rec, = f.run_upload("receipt", "--receipt-id", arow["receiptId"], protocol="http3")
                assert rec["state"] == "COMMITTED" and rec["sha256"] == arow["sha256"], rec
        print("PASS archive upload (tar, zstd, zip) + receipt lookup over http3")

        # 8. Dead UDP port rejection (http3) and fallback (http3-auto)
        dead_udp = free_udp_port()
        f.run_upload("upload", "--source", small, "--resume-mode", "off",
                     protocol="http3", http3_port=dead_udp, error=True)
        fb_row, = f.run_upload("upload", "--source", small, "--resume-mode", "off",
                               protocol="http3-auto", http3_port=dead_udp)
        assert fb_row["state"] == "UPLOADED"
        (f.destination / small.name).unlink()
        print("PASS dead UDP port rejection (http3) and fallback (http3-auto)")

        # 9. Also test H3 download delta plan using mutated vs original
        dl_src = f.root / "dl_delta_src.bin"
        dl_data = secrets.token_bytes(16 * MIB + 512)
        dl_src.write_bytes(dl_data)
        dl_dest = f.root / "dl_delta_dest"
        dl_dest.mkdir()
        dl_out = dl_dest / dl_src.name
        old_data = bytearray(dl_data)
        old_data[4096:8192] = secrets.token_bytes(4096)
        dl_out.write_bytes(old_data)
        saved_dest = f.destination
        f.destination = dl_dest
        try:
            drow, = f.run_cli("download", "--source", dl_src, "--delta", "--confirmed",
                              protocol="http3")
        finally:
            f.destination = saved_dest
        assert drow["sha256"] == digest(dl_data) and dl_out.read_bytes() == dl_data
        print("PASS HTTP/3 delta download plan & transfer")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli")
    parser.add_argument("--disabled", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="netdisk-h3-up-") as td:
        root = Path(td)
        if args.disabled:
            test_disabled(args.cli, root)
        else:
            test_enabled(args.cli, root)


if __name__ == "__main__":
    main()
