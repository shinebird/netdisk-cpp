"""Local TLS tests for checkpointed, ordinary-file delta upload and download."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from native_upload import Fixture
from native_download import Downloads
from resumable_upload import begin, checksum, part, protocol
from server import HOST, process
from transfer_socks5 import SocksServer, serving

MIB = 1024 * 1024
BLOCK = 65536
CP = 8 * MIB


def check(row, target, data, literal, fallback=False):
    stats = row["delta"]
    assert row["state"] in ("DOWNLOADED", "COMMITTED"), row
    assert int(stats["version"]) == 1 and stats["fallback"] == fallback, row
    assert int(stats["literalBytes"]) == literal and int(stats["reusedBytes"]) + literal == len(data), row
    assert row["sha256"] == checksum(data) == checksum(target.read_bytes()), row
    assert not list(target.parent.glob("*.part")), row


def regular(f, op, mode):
    src = f.root / "更新.bin"
    dst = f.destination / src.name
    old = os.urandom(5 * MIB + 376) + b"z"
    src.write_bytes(b"x" + old)
    dst.write_bytes(old)
    cmd = (op, "--source", src, "--delta")
    f.call(*cmd, protocol=mode, error=True)
    f.call(*cmd, "--confirmed", "--resume-mode", "off", protocol=mode, error=True)
    assert dst.read_bytes() == old
    cases = [
        (old, old, 0),
        (old, b"x" + old, 1),
        (old, old[:77] + b"a" * 377 + old[77:], BLOCK + 377),
        (old, old[BLOCK:], 0),
        (old, old[BLOCK : 2 * BLOCK] + old[:BLOCK] + old[2 * BLOCK :], 0),
        (old, old[:-1] + b"a", 377),
        (old, old + b"x", 378),
        (old, os.urandom(len(old)), len(old)),
        (old, b"", 0),
        (b"old", b"short", 5),
        (None, b"new", 3),
    ]
    for i, (base, new, n) in enumerate(cases):
        if base is None:
            dst.unlink()
        else:
            dst.write_bytes(base)
        src.write_bytes(new)
        extra = ("--sha256", checksum(new)) if op == "download" else ()
        (row,) = f.call(*cmd, "--confirmed", *extra, protocol=mode)
        check(row, dst, new, n, i >= 7)
        if op == "upload":
            (saved,) = f.call("status", "--upload-id", row["uploadId"], protocol=mode)
            assert saved["delta"] == row["delta"]
    print("PASS shifts, edits, COPY only, replacement, short tail and fallback", op, mode)
    dst.write_bytes(old)
    src.write_bytes(b"x" + old)
    allowed = {(HOST, int(f.origin.rsplit(":", 1)[1]))}
    if mode == "grpc":
        allowed.add((HOST, f.rpc))
    proxy = SocksServer({a: a for a in allowed})
    with serving(proxy) as port:
        (row,) = f.call(
            *cmd,
            "--confirmed",
            "--proxy-type",
            "socks5",
            "--proxy-host",
            HOST,
            "--proxy-port",
            str(port),
            "--tls-hello-record-bytes",
            "128",
            protocol=mode
        )
    assert proxy.targets and set(proxy.targets) <= allowed
    check(row, dst, b"x" + old, 1)
    print("PASS SOCKS5, TLS record limit", op, mode)


def wire(f, grpc):
    call = f.service()
    old = os.urandom(4 * MIB)
    target = f.destination / "wire"
    target.write_bytes(old)
    request = dict(begin(f.destination, target.name, old), confirmed=True, delta=True)
    ref = call("begin", request)
    key = ref["uploadId"]
    call("begin", dict(request, delta=False), 409)
    part(call, ref, 0, b"x", 400)
    info = call("delta/signatures", dict(uploadId=key, firstBlock="0"))
    assert len(bytes.fromhex(info["signatures"])) == 64 * 36
    call("delta/signatures", dict(uploadId=key, firstBlock="1"), 400)
    headers = {
        "Upload-Id": key,
        "Upload-Offset": "0",
        "Upload-Part-Length": str(len(old)),
        "Upload-Part-SHA256": checksum(old),
        "Upload-Source-SHA256": checksum(old),
        "Upload-Delta-Mode": "copy",
    }
    for data in [
        struct.pack(">QQ", 1, len(old)),
        struct.pack(">QQ", 0, 0),
        struct.pack(">QQ", 0, len(old)) + b"x",
    ]:
        call("delta/write", data, 400, headers)
    raw = struct.pack(">QQ", 0, len(old))
    call("delta/write", raw, 422, {**headers, "Upload-Part-SHA256": "00" * 32})
    if grpc:
        import grpc as rpc

        client = protocol(f.root)
        with client(f.rpc, Path(f.env["SSL_CERT_FILE"]), f.login()["Token"]) as send:
            head = {
                "header": {
                    "upload_id": bytes.fromhex(key),
                    "offset": 0,
                    "source_sha256": hashlib.sha256(old).digest(),
                }
            }
            copy = {"copy": {"output_offset": 0, "basis_offset": 0, "length": len(old)}}
            digest = {
                "part_digest": {"offset": 0, "length": len(old), "sha256": hashlib.sha256(old).digest()}
            }
            for frames in ([head, copy], [head, copy, digest, copy], [head, digest]):
                send("WriteUploadDelta", frames, rpc.StatusCode.INVALID_ARGUMENT)
    assert call("status", dict(uploadId=key))["committedOffset"] == "0"
    assert target.read_bytes() == old
    call("delta/write", raw, 200, headers)
    args = dict(uploadId=key, sha256=checksum(old))
    first = call("commit", args)
    assert first == call("commit", args)
    assert int(first["delta"]["reusedBytes"]) == len(old)
    print("PASS malformed instructions, digest mismatch, isolated writer and idempotent receipt")


def interrupt(f, op, src, mode):
    cmd = f.args(op, "--source", src, "--confirmed", "--delta", protocol=mode)
    with subprocess.Popen(
        cmd,
        cwd=f.root,
        env=f.env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    ) as child:
        child.stdin.write(f.secret + "\n")
        child.stdin.close()
        for line in child.stderr:
            if not line.startswith("{"):
                continue
            step = json.loads(line)
            if step.get("confirmed", 0) >= CP:
                child.kill()
                child.wait(timeout=10)
                return step["task"]
        raise AssertionError(("No checkpoint", cmd, child.returncode))


def recovery(f, op, protocols):
    src = f.root / "restart.bin"
    dst = f.destination / src.name
    old = os.urandom(32 * MIB + 377)
    new = b"x" + old
    for mode in protocols:
        for other in protocols:
            src.write_bytes(new)
            dst.write_bytes(old)
            with process(f.enabled, f.root):
                f.login()
                task = interrupt(f, op, src, mode)
            assert dst.read_bytes() == old
            with process(f.enabled, f.root):
                f.login()
                (saved,) = f.call("status", "--task", task, protocol=other)
                d = saved["delta"]
                assert int(d["literalBytes"]) == 1 and int(d["reusedBytes"]) >= CP - 1, saved
                (row,) = f.call("resume", "--task", task, protocol=other)
                check(row, dst, new, 1)
                assert not f.call("list")
            print("PASS checkpoint and server restart", op, mode, other)
    for change in ("basis", "source", "stage"):
        src.write_bytes(new)
        dst.write_bytes(old)
        with process(f.enabled, f.root):
            f.login()
            task = interrupt(f, op, src, protocols[0])
        if change == "basis":
            dst.write_bytes(b"concurrent")
        elif change == "source":
            src.write_bytes(b"changed")
        else:
            (stage,) = f.destination.glob("*.part")
            with stage.open("r+b") as out:
                out.write(b"!")
        with process(f.enabled, f.root):
            f.login()
            f.call("resume", "--task", task, protocol=protocols[-1], error=True)
            f.call("abort", "--task", task, protocol=protocols[-1])
            assert dst.read_bytes() == (b"concurrent" if change == "basis" else old)
        print("PASS changed", op, change)


def run(args):
    exe = args.exe.resolve()
    modes = ["http", "grpc"] if args.grpc else ["http"]
    for op, cls in (("upload", Fixture), ("download", Downloads)):
        with tempfile.TemporaryDirectory(prefix="file-delta-") as tmp:
            f = cls(Path(tmp), exe, exe, args.grpc)
            with process(f.enabled, f.root):
                f.login()
                for mode in modes:
                    regular(f, op, mode)
                if op == "upload":
                    wire(f, args.grpc)
            if not args.quick:
                recovery(f, op, modes)
        if args.previous:
            with tempfile.TemporaryDirectory(prefix="delta-previous-") as tmp:
                f = cls(Path(tmp), args.previous.resolve(), exe, args.grpc)
                with process(f.enabled, f.root):
                    f.login()
                    src = f.root / "old-peer.bin"
                    src.write_bytes(b"x")
                    for mode in modes:
                        f.call(op, "--source", src, "--delta", protocol=mode, error=True)
                    assert not list(f.destination.iterdir()) and not f.call("list")
                print("PASS old peer", op)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--previous", type=Path)
    run(parser.parse_args())
