"""Verify delta estimates against P44 over loopback TLS, without creating upload state."""
import argparse
import json
from contextlib import closing
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile

from file_delta import MIB, check
from native_upload import Fixture
from native_download import Downloads
from resumable_upload import protocol
from server import process


def wire(f, grpc):
    call = f.service()
    original = os.urandom(4 * MIB)
    target = f.destination / "basis"
    target.write_bytes(original)
    endpoint = "delta/preflight"
    page = endpoint + "/signatures"
    request = dict(directory=str(f.destination), fileName=target.name, fileSize=str(len(original)), confirmed=True)
    call(endpoint, dict(request, fileName="../basis"), 400)
    ref = call(endpoint, request)
    call(endpoint, request, 409)
    key = ref["preflightId"]
    call("status", dict(uploadId=key), 404)
    query = dict(preflightId=key, firstBlock="0", action="page")
    call(page, dict(query, firstBlock="1"), 400)
    info = call(page, query)
    assert len(bytes.fromhex(info["signatures"])) == 64 * 36
    target.write_bytes(b"changed")
    call(page, dict(query, action="finish"), 409)
    call(page, dict(query, action="status"), 404)
    assert target.read_bytes() == b"changed"
    target.write_bytes(original)
    key = call(endpoint, request)["preflightId"]
    if grpc:
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), f.login()["Token"]) as send:
            reply = send("GetPreflightUploadSignatures", dict(preflight_id=bytes.fromhex(key), action="page"))
            assert reply.signatures == bytes.fromhex(info["signatures"])
    call(page, dict(query, preflightId=key, action="cancel"))
    call(page, dict(query, preflightId=key, action="status"), 404)
    assert target.read_bytes() == original and not list(f.destination.glob("*.part"))
    print("PASS isolated probe ID, page sequencing, changed basis and cancellation")


def missing(f, op, mode):
    src = f.root / "first"
    src.write_bytes(b"abc")
    other = f.root / "second"
    other.write_bytes(b"new!")
    saved = f.destination
    f.destination = saved / "新建" / "nested"
    try:
        (report,) = f.call(op, "--source", src, "--source", other, "--delta", "--preflight", protocol=mode)
        assert report["delta"]["fullTransferBytes"] == "7" and not f.destination.exists(), report
        assert not f.state.exists()
    finally:
        f.destination = saved
    print("PASS missing parent and multi-file estimate", op, mode)


def records(f):
    db = f.root / "bin" / "uploads.db"
    if not db.exists():
        return {}
    with closing(sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)) as conn:
        return {name: conn.execute(f'SELECT count(*) FROM "{name}"').fetchone()[0]
                for name, in conn.execute("SELECT name FROM sqlite_master WHERE type='table'")}


def regular(f, op, mode):
    src = f.root / "预检.bin"
    dst = f.destination / src.name
    old = os.urandom(5 * MIB + 376) + b"z"
    cmd = (op, "--source", src, "--delta")
    src.write_bytes(b"x" + old)
    dst.write_bytes(old)
    f.call(*cmd, "--preflight", protocol=mode, error=True)
    assert dst.read_bytes() == old
    for base, data, n in [(old, b"x" + old, 1), (old, old, 0), (old, old[:-1] + b"x", 377),
                          (old, os.urandom(len(old)), None), (b"short", b"x", None),
                          (None, b"new", None), (None, b"", None)]:
        src.write_bytes(data)
        if base is None:
            dst.unlink(missing_ok=True)
        else:
            dst.write_bytes(base)
        before = set(f.destination.iterdir())
        tasks = set(f.state.rglob("*"))
        (r,) = f.call(*cmd, "--confirmed", "--preflight", protocol=mode)
        d, s = r["delta"], r["storage"]
        sent = len(data) if n is None else n
        assert int(d["estimatedPayloadBytes"]) == sent, r
        assert int(d["estimatedSavingBytes"]) == len(data) - sent, r
        assert int(d["fallbackFiles"]) == int(n is None), r
        assert int(s["plannedWriteBytes"]) == int(s["minimumFreeBytes"]) == len(data), r
        assert int(d["preflightExchangeBytes"]) > 0, r
        assert before == set(f.destination.iterdir()) and tasks == set(f.state.rglob("*"))
        assert (dst.read_bytes() if dst.exists() else None) == base
        (actual,) = f.call(*cmd, "--confirmed", protocol=mode)
        check(actual, dst, data, sent, n is None)
    print("PASS read-only, estimates and actual receipts", op, mode)


def legacy(f, op, modes):
    src = f.root / "old.bin"
    src.write_bytes(b"old")
    for mode in modes:
        cmd = f.args(op, "--source", src, "--delta", "--preflight", protocol=mode)
        p = subprocess.run(cmd, input=f.secret + "\n", cwd=f.root, env=f.env, text=True,
                           encoding="utf-8", capture_output=True, timeout=40)
        assert p.returncode == 2, (p.returncode, p.stderr, p.stdout)
        result = json.loads(p.stdout)
        assert result["status"] == "INCOMPLETE" and "delta" not in result, result
        assert not list(f.destination.iterdir()) and not f.state.exists()
    print("PASS old peer rejects preflight without starting a transfer", op)


def run(args):
    exe = args.exe.resolve()
    modes = ["http", "grpc"] if args.grpc else ["http"]
    for op, cls in (("upload", Fixture), ("download", Downloads)):
        with tempfile.TemporaryDirectory(prefix="estimate-") as tmp:
            f = cls(Path(tmp), exe, exe, args.grpc)
            with process(f.enabled, f.root):
                f.login()
            # The server holds an exclusive SQLite connection for its lifetime.
            before = records(f)
            with process(f.enabled, f.root):
                f.login()
                missing(f, op, modes[0])
                if op == "upload":
                    wire(f, args.grpc)
            assert records(f) == before
            with process(f.enabled, f.root):
                f.login()
                for mode in modes:
                    regular(f, op, mode)
        if args.previous:
            with tempfile.TemporaryDirectory(prefix="estimate-old-") as tmp:
                f = cls(Path(tmp), args.previous.resolve(), exe, args.grpc)
                with process(f.enabled, f.root):
                    f.login()
                    legacy(f, op, modes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path)
    run(parser.parse_args())
