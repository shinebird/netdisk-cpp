"""File-level incremental tar delivery, real TLS, private databases and destinations."""
import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import time
import tempfile

from archive_conflicts import Client, STRICT, UPDATE, issue, process, contents
from archive_receipts import cli, lookup
from native_archive_upload import ENDPOINT, archive, end, send
from resumable_upload import protocol
from server import request


def sha(data):
    return hashlib.sha256(data).hexdigest()


def counts(files, size):
    return dict(files=str(files), bytes=str(size))


def fixture(dest, src):
    root = dest / src.name
    root.mkdir(parents=True)
    (root / "same").write_bytes((src / "same").read_bytes())
    (root / "zero").touch()
    (root / "changed").write_bytes(b"old")
    (root / "longer").write_bytes(b"1")
    (root / "extra").write_bytes(b"unrelated")
    os.utime(root / "same", (1234567890, 1234567890))
    return root


def verify(row, src, root, all_same=False):
    stats = row["incremental"]
    same = (src / "same").stat().st_size
    assert stats["selected"] == counts(5, same + 13), row
    assert stats["reused"] == (counts(5, same + 13) if all_same else counts(2, same)), row
    actual = counts(0, 0) if all_same else counts(3, 13)
    assert stats["transferred"] == counts(row["fileCount"], row["extractedSize"]) == actual, row
    assert stats["sourceRead"] == stats["destinationRead"] == str(same + (13 if all_same else 3)), row
    assert len(bytes.fromhex(stats["planSha256"])) == 32
    assert int(row["archiveSize"]) < same // 2, row
    assert row["skipped"] == counts(0, 0)
    assert row["replaced"] == (counts(0, 0) if all_same else counts(2, 8))
    assert (root / "same").stat().st_mtime == 1234567890
    assert (root / "extra").read_bytes() == b"unrelated"
    assert (root / "empty").is_dir()
    for p in src.iterdir():
        if p.is_file():
            assert sha(p.read_bytes()) == sha((root / p.name).read_bytes())
    assert not list(root.rglob("*.part"))


def native(f, src, mode, receipts):
    for op in ("upload", "download"):
        root = fixture(f.output(mode + op), src)
        flags = ("--extract",) if op == "download" else ()
        args = ("--archive", *flags, "--source", src, "--incremental")
        for bad in (("--method", "zip", *STRICT), ("--method", "tar", "--on-conflict", "skip"),
                    ("--method", "tar", *STRICT, "--preflight"), ("--method", "tar", *STRICT)):
            f.call(op, *args, *bad, protocol=mode, error=True)
        assert not (root / "new").exists() and (root / "changed").read_bytes() == b"old"
        alias = root / "extra-link"
        os.link(root / "longer", alias)
        held, = f.call(op, *args, "--method", "tar", *UPDATE, "--preflight", protocol=mode)
        assert "RECLAIM_UNCERTAIN" in json.dumps(held), held
        assert alias.samefile(root / "longer") and alias.read_bytes() == b"1"
        alias.unlink()
        for method, policy in (("tar", UPDATE), ("zstd", STRICT)):
            report, = f.call(op, *args, "--method", method, *policy, "--preflight", protocol=mode)
            estimate = report["delta"]
            assert not estimate["block"] and int(estimate["reusedFiles"]) == (5 if policy == STRICT else 2), report
            assert int(estimate["estimatedPayloadBytes"]) == (0 if policy == STRICT else 13), report
            assert (root / "new").exists() == (policy == STRICT)
            row, = f.call(op, *args, "--method", method, *policy, protocol=mode)
            verify(row, src, root, policy == STRICT)
            if op == "upload":
                key = row["receiptId"]
                assert lookup(f, f.login(), key)["incremental"] == row["incremental"]
                receipts.append((key, row["incremental"]))
        print("PASS native", op, mode, "strict, selective overwrite, 100% reuse", flush=True)
    for op in ("upload", "download"):
        dest = f.output("all-reused-" + mode + op)
        file = src / "same"
        target = dest / "same"
        target.write_bytes(file.read_bytes())
        stamp = target.stat().st_mtime_ns
        extra = ("--extract",) if op == "download" else ()
        row, = f.call(op, "--archive", "--source", file, "--method", "tar", *extra,
                      "--incremental", *STRICT, protocol=mode)
        assert row["fileCount"] == "0" and row["directoryCount"] == "0"
        assert row["incremental"]["reused"] == counts(1, file.stat().st_size)
        assert target.stat().st_mtime_ns == stamp and target.read_bytes() == file.read_bytes()
    dest = f.output("batches-" + mode)
    many = f.root / ("many-" + mode)
    many.mkdir()
    for i in range(260):
        (many / str(i)).write_bytes(b"many")
    args = ("--archive", "--method", "tar", "--source", many, "--incremental", *STRICT)
    for n in (0, 260):
        row, = f.call("upload", *args, protocol=mode)
        assert row["incremental"]["reused"] == counts(n, n * 4)
        assert len(list((dest / many.name).iterdir())) == 260
    print("PASS bounded batches", mode, flush=True)


def coverage(f, mode):
    src = f.root / ("coverage-" + mode)
    src.mkdir()
    size = 256 * 1024 + 377
    files = [src / str(i) for i in range(10)]
    for file in files:
        file.write_bytes(os.urandom(size))
    for op in ("upload", "download"):
        base = ("--archive", "--source", src, *UPDATE)
        if op == "download":
            base += ("--extract",)
        f.output(f"full-{mode}-{op}")
        full, = f.call(op, *base, "--method", "tar", protocol=mode)
        assert "incremental" not in full and int(full["extractedSize"]) == size * 10
        results = []
        for n in (0, 1, 5, 9, 10):
            target = f.output(f"coverage-{mode}-{op}-{n}") / src.name
            target.mkdir()
            for file in files[:n]:
                (target / file.name).write_bytes(file.read_bytes())
            row, = f.call(op, *base, "--method", "tar", "--incremental", protocol=mode)
            stats = row["incremental"]
            assert stats["selected"] == counts(10, size * 10)
            assert stats["reused"] == counts(n, size * n)
            assert stats["sourceRead"] == stats["destinationRead"] == str(size * n)
            assert stats["transferred"] == counts(10 - n, size * (10 - n))
            assert all(sha((target / f.name).read_bytes()) == sha(f.read_bytes()) for f in files)
            results.append(int(row["archiveSize"]))
        assert results[0] == int(full["archiveSize"]) and all(a > b for a, b in zip(results, results[1:]))
        print("PASS tar bytes", mode, op, "0/10/50/90/100%", results, flush=True)
    for method in ("gzip", "bzip2", "xz", "zstd", "lz4", "lzma", "lzip", "lzop", "compress"):
        dest = f.output(method + "-" + mode)
        (dest / "0").write_bytes(files[0].read_bytes())
        row, = f.call("upload", "--archive", "--method", method, "--incremental", *UPDATE,
                      "--source", files[0], "--source", files[1], protocol=mode)
        assert row["incremental"]["reused"] == counts(1, size)
        assert (dest / "1").read_bytes() == files[1].read_bytes()
    print("PASS all advertised tar methods", mode, flush=True)


def tasks(f, peer, roots, src, control, data):
    for op in ("upload", "extract"):
        root = fixture(f.root / (op + control + data), src)
        flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
            ["--https-mode", "verified"] if op == "upload" else [])
        args = (op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                "--directory", root.parent, "--relative-to", f.root, "--source", src,
                "--method", "tar", *UPDATE, "--peer-protocol", data, *flags, "--incremental", "--wait")
        strict = tuple(STRICT[1] if arg == UPDATE[1] else arg for arg in args)
        stopped, = f.invoke(*strict, lines=(peer.secret,), protocol=control, code=1)
        assert stopped["state"] == "FAILED" and stopped["errorCode"] == "DESTINATION_CONTENT_MISMATCH", stopped
        assert not (root / "new").exists() and (root / "changed").read_bytes() == b"old"
        item, = f.invoke(*args, lines=(peer.secret,), protocol=control)
        assert item["state"] == "SUCCEEDED", item
        receipt = item["archivePull"]["receipt"] if op == "extract" else (
            item["archiveReceipt"] if data == "grpc" else item["verifiedHttpsUpload"]["receipt"])
        verify(receipt, src, root)
        print("PASS task", op, control, data, flush=True)
        yield item


def wire(f, grpc, expiry):
    dest = f.output("wire")
    auth = f.login()

    def call(action, sequence=0, code=200, headers=auth, **data):
        with closing(f.connect()) as conn:
            conn.request("POST", "/service/file/archive/incremental/" + action,
                         json.dumps(dict(version=1, sequence=sequence, **data)).encode(),
                         {**headers, "Content-Type": "application/json"})
            r = conn.getresponse()
            body = r.read()
            assert r.status == code, (action, r.status, body[:200])
            if code == 200:
                return json.loads(body)

    spec = dict(phase="push", policy=UPDATE[1], method="tar", directory=str(dest))
    key = call("open", **spec)["planId"]
    status, body = request(f.connect, username="other", password=f.secret)
    assert status == 200
    other = {"username": "other", "Token": json.loads(body)["Token"]}
    for action in ("status", "cancel"):
        call(action, planId=key, headers=other, code=400)
    assert call("status", planId=key)["phase"] == "ready"
    call("step", 2, code=400, planId=key, phase="probe")
    if grpc:
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as remote:
            caps = remote("GetCapabilities", {}).archive_incremental
            assert caps.version == 1 and caps.algorithm == "sha256" and "tar" in caps.methods
            assert remote("CancelArchiveIncremental", dict(version=1, plan_id=bytes.fromhex(key))).phase == "cancelled"
    else:
        call("cancel", planId=key)
    call("status", code=400, planId=key)
    if expiry:
        abandoned = call("open", **spec)["planId"]
        renewed = call("open", **spec)["planId"]
        time.sleep(62)
        call("status", planId=renewed)
        time.sleep(61)
        call("status", planId=abandoned, code=400)
        call("cancel", planId=renewed)
        print("PASS expiry and lease renewal", flush=True)
    ids = [call("open", **spec)["planId"] for _ in range(8)]
    call("open", code=503, **spec)
    for key in ids:
        call("cancel", planId=key)
    fresh = f.root / "mutable"
    fresh.write_bytes(b"abc")
    pull = dict(phase="pull", policy=UPDATE[1], method="tar", paths=[str(fresh)])
    key = call("open", **pull)["planId"]
    call("open", code=503, **pull)
    reply = call("step", 1, phase="next", planId=key)
    assert reply["entries"][0]["name"] == fresh.name and "local" not in json.dumps(reply)
    fresh.write_bytes(b"longer")
    call("step", 2, code=400, phase="hash", planId=key, indexes=[0])
    call("status", code=400, planId=key)
    key = call("open", **pull)["planId"]
    call("step", 1, phase="next", planId=key)
    call("step", 2, code=400, phase="hash", planId=key, indexes=[0, 0])
    print("PASS owner isolation, capacity, source mutation and duplicate indexes", flush=True)
    for error in ("../unsafe", "/absolute", "nested/../unsafe"):
        key = call("open", **spec)["planId"]
        call("step", 1, code=400, planId=key, phase="probe",
             entries=[dict(name=error, kind="REGULAR", size="1", target="")])

    def ticket(action="C", bad_digest=False):
        key = call("open", **spec)["planId"]
        entry = dict(name="item", kind="REGULAR", size="3", target="")
        probe = call("step", 1, phase="probe", planId=key, entries=[entry])
        digests = []
        raw = b""
        if action != "C":
            assert probe["indexes"] == [0]
            raw = hashlib.sha256(b"abc").digest()
            digests = [dict(index=0, bytesRead="3", sha256=raw.hex())]
        answer = call("step", 2, phase="compare", planId=key, digests=digests)
        assert answer["decisions"] == action
        fields = ["netdisk-archive-incremental-v1", "tar", "", "", UPDATE[1], "item", "REGULAR", "3", action]
        digest = sha("".join(str(len(s)) + ":" + s for s in fields).encode() + str(len(raw)).encode() + b":" + raw)
        if bad_digest:
            call("seal", 3, phase="seal", planId=key, planSha256="00" * 32, code=400)
            return
        ack = call("seal", 3, phase="seal", planId=key, planSha256=digest)
        return {k: ack[k] for k in ("planId", "ticket", "planSha256")}

    def push(key, payload, ok=False):
        with closing(f.connect()) as conn:
            conn.putrequest("POST", ENDPOINT)
            for name, value in {**auth, "Content-Type": "application/octet-stream",
                                "Transfer-Encoding": "chunked", "Trailer": "Content-Digest",
                                "Netdisk-Archive-Method": "tar", "Netdisk-Archive-Incremental": json.dumps(key)}.items():
                conn.putheader(name, value)
            conn.endheaders()
            if payload is None:
                assert conn.getresponse().status == 400
                return
            send(conn, payload)
            code, body = end(conn, hashlib.sha256(payload).digest())
            assert (code == 200) == ok, (code, body[:200])

    ticket(bad_digest=True)
    valid = archive(("item", b"abc"))
    for bad in (archive(("wrong", b"abc")), archive(("item", b"ab")), archive(("item", b"abc"), ("extra", b"x"))):
        push(ticket(), bad)
        assert not list(dest.iterdir())
    key = ticket()
    (dest / "item").write_bytes(b"competitor")
    push(key, valid)
    assert (dest / "item").read_bytes() == b"competitor"
    (dest / "item").unlink()
    key = ticket()
    push(dict(key, ticket="00" * 16), None)
    push(key, valid, True)
    push(key, None)
    key = ticket("S")
    (dest / "item").write_bytes(b"replacement")
    push(key, archive())
    assert (dest / "item").read_bytes() == b"replacement"
    (dest / "item").write_bytes(b"old")
    push(ticket("R"), archive(("item", b"bad")))
    assert (dest / "item").read_bytes() == b"old"
    key = ticket("R")
    (dest / "item").write_bytes(b"competitor")
    push(key, valid)
    assert (dest / "item").read_bytes() == b"competitor"

    print("PASS sequence, cross-protocol cancellation, malformed members, race, single-use ticket", flush=True)


def run(f, args):
    src = f.root / "增量"
    (src / "empty").mkdir(parents=True)
    (src / "same").write_bytes(os.urandom(1024 * 1024 + 377))
    (src / "changed").write_bytes(b"new")
    (src / "longer").write_bytes(b"12345")
    (src / "new").write_bytes(b"extra")
    (src / "zero").touch()
    protocols = ("http", "grpc") if args.grpc else ("http",)
    with closing(sqlite3.connect(f.root / "users.db")) as db:
        db.execute("INSERT INTO users VALUES(2, 'other', ?, 0)", (f.secret,))
        db.commit()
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
        if args.browser:
            source = f.root / "browser-source"
            files = contents(source)
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(["node", script, f.origin, peer.origin[8:], f.root, source, files[0], files[1],
                            f.root / "browser", "incremental"],
                           env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                           timeout=100, check=True)
        for p in protocols:
            native(f, src, p, receipts)
            if args.coverage:
                coverage(f, p)
        wire(f, args.grpc, args.expiry)
        for control in protocols:
            for data in protocols:
                items.extend(tasks(f, peer, roots, src, control, data))
    with process(cmd, f.root):
        f.login()
        for key, stats in receipts:
            assert cli(f, key, args.grpc)["incremental"] == stats
        for item in items:
            row, = f.invoke("status", "--task", item["taskId"], protocol=protocols[-1])
            for name in ("archiveReceipt", "archivePull", "verifiedHttpsUpload"):
                assert row.get(name) == item.get(name), row
        print("PASS receipt and task history after SQLite restart", flush=True)
    with process(f.base, f.root):
        f.login()
        for mode in protocols:
            target = fixture(f.output("memory-" + mode), src)
            row, = f.call("upload", "--archive", "--method", "tar", "--source", src,
                          "--incremental", *UPDATE, protocol=mode)
            verify(row, src, target)
            result = cli(f, row["receiptId"], args.grpc and mode == "http")
            assert result["incremental"] == row["incremental"]
        print("PASS in-memory receipt and protocol switch", flush=True)
    if args.previous:
        home = f.root / "old"
        home.mkdir()
        old = Client(home, args.previous.resolve(), f.cli, args.grpc)
        with process(old.base, home):
            dest = old.output("unsupported")
            for p in protocols:
                old.call("upload", "--archive", "--method", "tar", "--source", src,
                         "--incremental", *UPDATE, protocol=p, error=True)
                old.call("download", "--archive", "--extract", "--method", "tar", "--source", src,
                         "--incremental", *UPDATE, protocol=p, error=True)
            assert not list(dest.iterdir())
        print("PASS old peer refuses before body", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--coverage", action="store_true")
    parser.add_argument("--expiry", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="incremental-") as tmp:
        run(Client(Path(tmp), exe, exe, args.grpc), args)
