"""Archive extraction conflict policy over loopback TLS, including cross-protocol receipts."""
import argparse
import base64
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import quote

from archive_links import Client, issue, process
from archive_preflight import report
from archive_receipts import cli, lookup
from native_archive_extract import direct, upstream
from native_archive_upload import ENDPOINT, archive, end, send, wait_for
from resumable_upload import protocol


SKIP = ("--on-conflict", "skip")
OLD = b"keep this file, even if the contents differ"


def contents(source):
    source.mkdir()
    for index in range(10):
        (source / str(index)).write_bytes(bytes([index]) * (1024 * 1024 + 377 if index == 1 else index))
    (source / "empty").mkdir()
    return sorted(p for p in source.iterdir() if p.is_file())


def existing(target, files, n):
    target.mkdir(parents=True)
    for item in files[:n]:
        (target / item.name).write_bytes(OLD)
    return dict(files=str(n), bytes=str(sum(item.stat().st_size for item in files[:n])))


def check(target, files, n, receipt, expected):
    assert receipt["skipped"] == expected and "links" not in receipt, receipt
    assert int(receipt["fileCount"]) == len(files)
    assert int(receipt["extractedSize"]) == sum(item.stat().st_size for item in files)
    assert (target / "empty").is_dir() and len(list(target.iterdir())) == len(files) + 1
    for i, item in enumerate(files):
        assert (target / item.name).read_bytes() == (OLD if i < n else item.read_bytes())


def wire(f):
    dest = f.output("wire")
    old = dest / "old"
    old.write_bytes(OLD)
    encoded = base64.b64encode(quote(str(dest), safe="").encode()).decode()
    headers = {**f.login(), "Content-Type": "application/octet-stream", "Transfer-Encoding": "chunked",
               "Trailer": "Content-Digest", "Netdisk-Archive-Method": "tar",
               "Netdisk-Archive-Skip-Existing-Directory": encoded}

    def begin(conn, **extra):
        conn.putrequest("POST", ENDPOINT)
        for key, value in {**headers, **extra}.items():
            conn.putheader(key, value)
        conn.endheaders()

    for conflict in ({"Netdisk-Archive-Directory": encoded}, {"Netdisk-Archive-Confirmed": "true"},
                     {"Netdisk-Archive-Links": "1", "Netdisk-Archive-Linked-Directory": encoded,
                      "Netdisk-Archive-Link-Fallback": "error"}):
        with closing(f.connect()) as conn:
            begin(conn, **conflict)
            assert conn.getresponse().status == 400

    def submit(payload, status, wrong=False):
        with closing(f.connect()) as conn:
            begin(conn)
            send(conn, payload)
            code, data = end(conn, hashlib.sha256(payload[:-377] if wrong else payload).digest())
            assert code == status, (code, data[:256])
            if code == 200:
                return json.loads(data)

    item = ("old", b"different")
    submit(archive(item), 422, wrong=True)
    submit(archive(item, ("new", b"data")), 422, wrong=True)
    submit(archive(item, item), 400)
    submit(archive(item, ("alias", None)), 400)
    submit(archive(item)[:514], 400)
    content = archive(item, ("new", os.urandom(256 * 1024)))
    with closing(f.connect()) as conn:
        begin(conn)
        send(conn, content)
        wait_for(lambda: len(list(dest.glob("*.part"))) == 1)
        assert not (dest / "new").exists() and old.read_bytes() == OLD
    wait_for(lambda: list(dest.iterdir()) == [old])
    result = submit(content, 200)
    assert result["skipped"] == {"files": "1", "bytes": "9"}
    assert old.read_bytes() == OLD and (dest / "new").stat().st_size == 256 * 1024
    print("PASS invalid policy headers, duplicate, link, bad SHA, truncation, disconnect and retry", flush=True)


def rpc(f):
    import grpc

    target = f.output("grpc-wire")
    (target / "old").write_bytes(OLD)
    selection = dict(skip_existing_directory=str(target), method="tar")
    payload = archive(("old", b"new"))
    header = dict(header=selection)
    chunk = dict(chunk=dict(data=payload))
    commit = dict(commit=dict(archive_size=len(payload), sha256=hashlib.sha256(payload).digest()))
    linked = dict(directory=str(target), options=dict(preserve=True, fallback=1))
    with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), f.login()["Token"]) as call:
        caps = call("GetCapabilities", {}).archive_conflicts
        assert caps.version == 1 and caps.skip_existing and not caps.skip_with_links
        for extra in [dict(confirmed=True), dict(directory=str(target)), dict(linked=linked)]:
            call("UploadArchive", [dict(header=dict(selection, **extra))], grpc.StatusCode.INVALID_ARGUMENT)
        call("UploadArchive", [header, chunk], grpc.StatusCode.INVALID_ARGUMENT)
        call("UploadArchive", [header, chunk, commit, chunk], grpc.StatusCode.INVALID_ARGUMENT)
        call("UploadArchive", [header, chunk, dict(commit=dict(archive_size=len(payload), sha256=bytes(32)))],
             grpc.StatusCode.DATA_LOSS)
        reply = call("UploadArchive", [header, chunk, commit])
        assert reply.skipped.files == reply.file_count == 1 and reply.skipped.bytes == reply.extracted_size == 3
        assert (target / "old").read_bytes() == OLD and not list(target.glob("*.part"))
    print("PASS gRPC exclusive fields, commit, digest and all-skipped receipt", flush=True)


def urls(f):
    data = archive(("old", b"new"), ("next", b"hello"))
    dest = f.output("urls")
    (dest / "old").write_bytes(OLD)
    with upstream(f, {"/normal": data, "/chunks": data}) as (http, https, seen, *_):
        cmd = [f.cli, "download", "--archive", "--extract", "--destination", dest, *SKIP,
               "--source", https + "/chunks", "--preflight"]
        proc = subprocess.run(cmd, text=True, encoding="utf-8", env=f.env, cwd=f.root, capture_output=True, timeout=15)
        assert proc.returncode == 2 and not seen, (proc.returncode, proc.stderr)
        plan = json.loads(proc.stdout)
        assert plan["incomplete"] and plan["conflictPolicy"] == "skip" and "estimatedWriteBytes" not in plan
        direct(f, [http + "/normal"], *SKIP, "--sha256", "00" * 32, error=True)
        assert not (dest / "next").exists()
        for url, counts in [(https + "/chunks", ("1", "3")), (http + "/normal", ("2", "8"))]:
            row, = direct(f, [url], *SKIP, "--sha256", hashlib.sha256(data).hexdigest())
            assert row["sha256Verified"] and row["skipped"] == dict(zip(("files", "bytes"), counts))
            assert (dest / "old").read_bytes() == OLD and (dest / "next").read_bytes() == b"hello"
    print("PASS HTTP(S) direct links, mixed/all skipped and digest failure", flush=True)


def transfer(f, source, files, transport, receipts):
    common = ("--archive", "--source", source, "--method", "tar")
    for op, options in (("upload", ()), ("download", ("--extract",))):
        for n in (0, 1, 5, 9, 10):
            target = f.output(f"{op}-{transport}-{n}") / source.name
            expected = existing(target, files, n)
            row = report(f, transport, op, *common[1:], *options, *SKIP)
            assert row["conflictPolicy"] == "skip", row
            assert (row["estimatedSkippedFiles"], row["estimatedSkippedBytes"]) == (str(n), expected["bytes"]), row
            assert int(row["estimatedWriteBytes"]) + int(expected["bytes"]) == int(row["payloadBytes"])
            assert sum(int(g["count"]) for g in row["issueGroups"] if g["code"] == "DESTINATION_WILL_SKIP") == n
            assert len(list(target.iterdir())) == n
            receipt, = f.call(op, *common, *options, *SKIP, protocol=transport)
            check(target, files, n, receipt, expected)
            if op == "upload":
                key = receipt["receiptId"]
                assert lookup(f, f.login(), key)["skipped"] == expected
                receipts.append((key, expected))
        print("PASS", transport, op, "0/10/50/90/100%, preflight, empty files, short tail", flush=True)
    f.call("upload", *common, protocol=transport, error=True)
    for args in [(*SKIP, "--confirmed"), (*SKIP, "--preserve-links"), ("--on-conflict", "unknown")]:
        f.call("upload", *common, *args, protocol=transport, error=True)
    f.call("download", *common, *SKIP, protocol=transport, error=True)
    f.call("upload", "--source", files[1], *SKIP, protocol=transport, error=True)
    f.call("upload", *common, "--on-conflict", "overwrite", protocol=transport)
    assert (target / "1").read_bytes() == files[1].read_bytes()
    changed = f.output("changed-" + transport) / source.name
    existing(changed, files, 1)
    plan = report(f, transport, "upload", *common[1:], *SKIP)
    assert plan["estimatedSkippedFiles"] == "1"
    (changed / "1").write_bytes(OLD)
    result, = f.call("upload", *common, *SKIP, protocol=transport)
    check(changed, files, 2, result, {"files": "2", "bytes": str(files[1].stat().st_size)})
    for name in ["dir", "link"]:
        target = f.output(name + transport) / source.name
        target.mkdir()
        if name == "dir":
            (target / "1").mkdir()
        else:
            (target / "1").symlink_to(files[1])
        f.call("upload", *common, *SKIP, protocol=transport, error=True)
        assert not (target / "0").exists()


def tasks(f, peer, roots, source, files, control, data):
    for op in ("upload", "extract"):
        dest = f.root / ("task-" + op + control + data)
        expected = existing(dest / source.name, files, 5)
        flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
            ["--https-mode", "verified"] if op == "upload" else [])
        args = (op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                "--directory", dest, "--relative-to", f.root, "--source", source,
                "--method", "tar", *SKIP, "--peer-protocol", data, *flags)
        plan, = f.invoke(*args, "--preflight", lines=(peer.secret,), protocol=control)
        assert plan["estimatedSkippedFiles"] == "5" and plan["conflictPolicy"] == "skip", plan
        item, = f.invoke(*args, "--wait", lines=(peer.secret,), protocol=control)
        assert item["state"] == "SUCCEEDED" and item["skipExisting"], item
        receipt = item["archivePull"]["receipt"] if op == "extract" else (
            item["archiveReceipt"] if data == "grpc" else item["verifiedHttpsUpload"]["receipt"])
        check(dest / source.name, files, 5, receipt, expected)
        print("PASS task", op, control, data, flush=True)
        yield item


def run(f, args):
    src = f.root / "测试包"
    files = contents(src)
    protocols = ("http", "grpc") if args.grpc else ("http",)
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    cmd = [*f.base, "--tls-ca-file", roots, "--task-history", "sqlite", "--archive-receipts", "sqlite"]
    items, receipts = [], []
    with process(peer.base, home), process(cmd, f.root):
        f.login()
        wire(f)
        if args.grpc:
            rpc(f)
        urls(f)
        for p in protocols:
            transfer(f, src, files, p, receipts)
        for control in protocols:
            for mode in ("legacy", "java"):
                f.invoke("upload", "--peer", peer.origin, "--peer-username", "user", "--directory", f.destination,
                         "--source", src, "--https-mode", mode, *SKIP, lines=(peer.secret,), protocol=control, code=1)
            for data in protocols:
                items.extend(tasks(f, peer, roots, src, files, control, data))
        if args.browser:
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(["node", script, f.origin, peer.origin[8:], f.root, src, files[0], files[1], f.root, "skip"],
                           env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                           timeout=90, check=True)
    with process(cmd, f.root):
        f.login()
        for receipt, expected in receipts:
            assert cli(f, receipt, args.grpc)["skipped"] == expected
        for item in items:
            row, = f.invoke("status", "--task", item["taskId"], protocol=protocols[-1])
            assert row["skipExisting"] and row["restored"], row
            for k in ("archiveReceipt", "verifiedHttpsUpload", "archivePull"):
                assert item.get(k) == row.get(k), row
        print("PASS receipt and task restart", flush=True)
    if args.previous:
        old_root = f.root / "old"
        old_root.mkdir()
        old = Client(old_root, args.previous.resolve(), f.cli, args.grpc)
        with process(old.base, old.root):
            old.login()
            for p in protocols:
                old.call("upload", "--archive", "--source", src, *SKIP, protocol=p, error=True)
                assert not list(old.destination.iterdir())
        print("PASS unsupported receivers never publish")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="conflicts-") as tmp:
        run(Client(Path(tmp), exe, exe, args.grpc), args)
