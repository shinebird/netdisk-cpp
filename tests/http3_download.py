"""HTTP/3 (QUIC) download, archive, fallback, and cross-protocol resume tests."""
import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import socket
import subprocess
import tempfile
from urllib.parse import urlencode

from native_upload import Fixture
from server import process

MIB = 1024 * 1024
CHECKPOINT = 8 * MIB


def digest(data):
    return hashlib.sha256(data).hexdigest()


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class H3Fixture(Fixture):
    def __init__(self, cli, root, http3_enabled=True, max_packet=1452, uso="auto"):
        root = Path(root)
        root.mkdir(parents=True, exist_ok=True)
        cli = Path(cli)
        super().__init__(root, cli, cli, False)
        self.h3_port = free_udp_port()
        self.http3_enabled = http3_enabled
        self.max_packet = max_packet
        self.uso = uso
        self.ca = Path(self.env["SSL_CERT_FILE"])
        self.cert = self.ca
        self.port = int(self.origin.rsplit(":", 1)[1])
        self.key = self.root / "server.key"
        self.db = self.root / "users.db"
        if not self.key.exists():
            keys = list(self.root.glob("*.key"))
            if keys:
                self.key = keys[0]
        if http3_enabled:
            self.base = [
                *self.base,
                "--http3-port", str(self.h3_port),
                "--http3-listen-address", "127.0.0.1",
                "--http3-max-packet", str(max_packet),
                "--http3-uso", uso,
            ]

    def args(self, op, *args, protocol=None, http3_port=None, max_packet=None):
        cmd = [str(self.cli), "download"]
        if op != "download":
            cmd.append(op)
        cmd.extend(["--state-dir", str(self.state)])
        if op in ("download", "resume"):
            cmd.append("--password-stdin")
            if protocol:
                cmd.extend(["--protocol", protocol])
            if http3_port is not None:
                cmd.extend(["--http3-port", str(http3_port)])
            if max_packet is not None:
                cmd.extend(["--http3-max-packet", str(max_packet)])
            if op == "download":
                cmd.extend(["--server", self.origin, "--username", "user",
                            "--destination", str(self.destination)])
        return [str(x) for x in (*cmd, *args)]

    def run_cli(self, op, *args, protocol=None, http3_port=None, max_packet=None, error=False,
                secret=None, ca_file=None):
        cmd = self.args(op, *args, protocol=protocol, http3_port=http3_port, max_packet=max_packet)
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
        assert res.returncode == 0, f"CLI failed ({res.returncode}): {res.stdout}\n{res.stderr}"
        return [json.loads(line) for line in res.stdout.splitlines() if line.strip().startswith("{")]


def interrupt_download(f, src, protocol, http3_port=None):
    cmd = f.args("download", "--source", src, "--resume-mode", "required",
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
    raise AssertionError("No checkpoint reached before download finished")


def test_disabled(cli, root):
    f = H3Fixture(cli, root, http3_enabled=False)
    bad = subprocess.run(
        [cli, "serve", "--http-port", str(f.port), "--http3-port", str(f.h3_port),
         "--database-path", f.db, "--tls-cert-chain", f.cert, "--tls-private-key", f.key],
        capture_output=True, text=True, timeout=15,
    )
    assert bad.returncode != 0 and "NETDISK_ENABLE_HTTP3=ON" in (bad.stderr + bad.stdout), bad.stderr
    src = f.root / "off.bin"
    data = secrets.token_bytes(65536)
    src.write_bytes(data)
    with process(f.base, f.root):
        err = f.run_cli("download", "--source", src, protocol="http3", error=True)
        assert "without HTTP/3" in err, err
        row, = f.run_cli("download", "--source", src, "--resume-mode", "off", protocol="http3-auto")
        assert row["sha256"] == digest(data) and (f.destination / src.name).read_bytes() == data
    print("PASS HTTP/3 disabled-build rejection and http3-auto HTTP/1.1 fallback")


def test_enabled(cli, bsdtar, root):
    f = H3Fixture(cli, root, http3_enabled=True, max_packet=1452, uso="auto")
    empty = f.root / "empty.dat"
    empty.touch()
    small = f.root / "短尾+ %.dat"
    small_data = secrets.token_bytes(377)
    small.write_bytes(small_data)
    mid = f.root / "multi_ckpt.bin"
    mid_data = secrets.token_bytes(2 * CHECKPOINT + 377)
    mid.write_bytes(mid_data)
    batch_dir = f.root / "batch16"
    batch_dir.mkdir()
    batch_files = []
    for i in range(16):
        p = batch_dir / f"f{i}.bin"
        p.write_bytes(secrets.token_bytes(2 * MIB + i * 17))
        batch_files.append(p)
    arc_dir = f.root / "arc_src"
    (arc_dir / "nested").mkdir(parents=True)
    (arc_dir / "a.txt").write_text("alpha-http3", encoding="utf-8")
    (arc_dir / "nested" / "b.bin").write_bytes(secrets.token_bytes(512 * 1024 + 13))

    # Wrong CA cert file for rejection test
    bad_ca = f.root / "bad_ca.pem"
    bad_ca_fixture = H3Fixture(cli, f.root / "other_ca", http3_enabled=False)
    shutil.copyfile(bad_ca_fixture.ca, bad_ca)

    with process(f.base, f.root):
        login = f.login()
        # 1. Check capabilities and Alt-Svc header on HTTP/1.1
        with closing(f.connect()) as c:
            c.request("GET", "/service/capabilities", headers=login)
            resp = c.getresponse()
            body = json.loads(resp.read())
            assert resp.status == 200
            alt = resp.getheader("Alt-Svc")
            assert alt and f'h3=":{f.h3_port}"' in alt, alt
            assert body["http3"] == {"version": 1, "port": f.h3_port, "download": True, "upload": True}, body.get("http3")
        print("PASS capabilities.http3 and Alt-Svc header")

        # 2. Auth and bad CA rejection
        f.run_cli("download", "--source", small, protocol="http3", secret="wrong", error=True)
        f.run_cli("download", "--source", small, protocol="http3", ca_file=bad_ca, error=True)
        print("PASS auth and bad CA rejection")

        # 3. Empty, small, multi-checkpoint (off & required), and http3-auto
        for proto in ("http3", "http3-auto"):
            for target_file, raw in ((empty, b""), (small, small_data), (mid, mid_data)):
                row, = f.run_cli("download", "--source", target_file, "--resume-mode", "off",
                                 "--confirmed", protocol=proto)
                assert row["sha256"] == digest(raw), (proto, target_file.name)
                assert (f.destination / target_file.name).read_bytes() == raw
                (f.destination / target_file.name).unlink()
            row, = f.run_cli("download", "--source", mid, "--resume-mode", "required",
                             "--sha256", digest(mid_data), protocol=proto)
            assert row["state"] == "DOWNLOADED" and row["version"] and row["sha256"] == digest(mid_data)
            (f.destination / mid.name).unlink()
        print("PASS empty, 377B, 16MiB+377B off/required over http3 and http3-auto")

        # 4. Reuse lanes, then start all 16 file operations together.
        for jobs, files in ((4, batch_files[:8]), (16, batch_files)):
            src_args = [arg for path in files for arg in ("--source", path)]
            rows = f.run_cli("download", *src_args, "--jobs", str(jobs), "--resume-mode", "off",
                             protocol="http3")
            assert len(rows) == len(files)
            assert {Path(r["path"]).name for r in rows} == {path.name for path in files}
            assert all(r["state"] == "DOWNLOADED" and r["protocol"] == "http3" for r in rows)
            for path in files:
                dst = f.destination / path.name
                assert dst.read_bytes() == path.read_bytes()
                dst.unlink()
            print("PASS concurrent HTTP/3 download", jobs)

        # 5. Cross-protocol resume: H3 -> H1.1 and H1.1 -> H3
        large = f.root / "resume_cross.bin"
        large_data = secrets.token_bytes(32 * MIB + 377)
        large.write_bytes(large_data)
        t1 = interrupt_download(f, large, protocol="http3", http3_port=f.h3_port)
        res1, = f.run_cli("resume", "--task", t1, protocol="http")
        assert res1["state"] == "DOWNLOADED" and res1["sha256"] == digest(large_data)
        assert (f.destination / large.name).read_bytes() == large_data
        (f.destination / large.name).unlink()

        t2 = interrupt_download(f, large, protocol="http")
        res2, = f.run_cli("resume", "--task", t2, protocol="http3", http3_port=f.h3_port)
        assert res2["state"] == "DOWNLOADED" and res2["sha256"] == digest(large_data)
        assert (f.destination / large.name).read_bytes() == large_data
        (f.destination / large.name).unlink()
        print("PASS cross-protocol resume H3->H1.1 and H1.1->H3")

        # 6. Unreachable UDP port: http3 fails cleanly, http3-auto falls back to HTTP/1.1
        dead_udp = free_udp_port()
        f.run_cli("download", "--source", small, "--resume-mode", "off",
                  protocol="http3", http3_port=dead_udp, error=True)
        fb_row, = f.run_cli("download", "--source", small, "--resume-mode", "off",
                            protocol="http3-auto", http3_port=dead_udp)
        assert fb_row["sha256"] == digest(small_data)
        (f.destination / small.name).unlink()
        print("PASS dead UDP port rejection (http3) and fallback (http3-auto)")

        # 7. Archive download (tar, zstd/tar.zst, zip) + extraction + bsdtar verify
        for method, codec in (("tar", ""), ("zstd", ""), ("zip", "deflate")):
            cmd_args = ["--archive", "--source", arc_dir, "--method", method]
            if codec:
                cmd_args.extend(["--codec", codec])
            arc_name = f"out_{method}_{codec or 'plain'}"
            arc_row, = f.run_cli("download", *cmd_args, "--name", arc_name, protocol="http3")
            arc_path = Path(arc_row["path"])
            assert arc_path.exists()
            with tempfile.TemporaryDirectory(dir=f.root) as td:
                subprocess.run([bsdtar, "-xf", arc_path, "-C", td], check=True, timeout=30)
                assert (Path(td) / "arc_src" / "a.txt").read_text(encoding="utf-8") == "alpha-http3"
                assert (Path(td) / "arc_src" / "nested" / "b.bin").read_bytes() == (arc_dir / "nested" / "b.bin").read_bytes()
            arc_path.unlink()

            ext_dir = f.destination / f"ext_{method}_{codec or 'plain'}"
            ext_dir.mkdir(parents=True, exist_ok=True)
            saved_dest = f.destination
            f.destination = ext_dir
            try:
                ext_row, = f.run_cli("download", *cmd_args, "--extract", protocol="http3")
            finally:
                f.destination = saved_dest
            assert ext_row["state"] == "EXTRACTED" and ext_row["protocol"] == "http3"
            assert (ext_dir / "arc_src" / "a.txt").read_text(encoding="utf-8") == "alpha-http3"
            assert (ext_dir / "arc_src" / "nested" / "b.bin").read_bytes() == (arc_dir / "nested" / "b.bin").read_bytes()
        print("PASS archive download & extract (tar, tar.zst, zip) over http3")

    # 8. 16384-byte loopback packet test
    f16 = H3Fixture(cli, root / "p16k", http3_enabled=True, max_packet=16384, uso="auto")
    big = f16.root / "big16k.bin"
    big_data = secrets.token_bytes(16 * MIB + 123)
    big.write_bytes(big_data)
    with process(f16.base, f16.root):
        row, = f16.run_cli("download", "--source", big, "--resume-mode", "off",
                           protocol="http3", http3_port=f16.h3_port, max_packet=16384)
        assert row["sha256"] == digest(big_data)
        assert (f16.destination / big.name).read_bytes() == big_data
    print("PASS 16384-byte UDP payload download over http3")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli")
    parser.add_argument("bsdtar")
    parser.add_argument("--disabled", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="netdisk-h3-") as td:
        root = Path(td)
        if args.disabled:
            test_disabled(args.cli, root)
        else:
            test_enabled(args.cli, args.bsdtar, root)


if __name__ == "__main__":
    main()
