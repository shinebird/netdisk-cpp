"""Loopback HTTPS/gRPC archive receipt contract, ownership, publication and eviction."""
import argparse
import base64
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import secrets
import sqlite3
import subprocess
import tempfile
from unittest.mock import patch

from native_archive_upload import archive, begin, send, end, wait_for
from native_upload import Fixture
from resumable_upload import protocol
from server import process, request


def lookup(f, auth, key, expected=200):
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/file/upload/archive/receipt", json.dumps(dict(receiptId=key)),
                     {**auth, "Content-Type": "application/json"})
        response = conn.getresponse()
        data = response.read()
        assert response.status == expected, (response.status, expected, data[:200])
        if expected == 200:
            result = json.loads(data)
            assert result["receiptId"] == key
            assert all(k not in result for k in ["directory", "token", "username", "paths"])
            return result


def cli(f, key, grpc):
    cmd = [f.cli, "upload", "receipt", "--receipt-id", key, "--server", f.origin,
           "--username", "user", "--password-stdin"]
    if grpc:
        cmd += ["--protocol", "grpc", "--grpc-port", str(f.rpc)]
    result = subprocess.run(cmd, input=f.secret+"\n", text=True, cwd=f.root, env=f.env,
                            timeout=20, capture_output=True, encoding="utf8")
    assert result.returncode == 0, result.stderr[-300:]
    assert f.secret not in result.stdout + result.stderr
    return json.loads(result.stdout)


def run(f, args):
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    root = f.destination
    key = secrets.token_hex(16)
    payload = os.urandom(65536 + 377)
    body = archive(("note", payload))
    digest = hashlib.sha256(body).digest()

    def start(conn, receipt, dest=root, **extra):
        begin(conn, auth, dest, **{"Netdisk-Archive-Receipt-Id": receipt, **extra})

    def reject(receipt, status, **extra):
        with closing(f.connect()) as conn:
            start(conn, receipt, **extra)
            response = conn.getresponse()
            assert response.status == status, (response.status, response.read()[:200])

    with process(f.base, f.root):
        auth = f.login()
        code, caps = request(f.connect, auth["Token"])
        assert code == 200 and json.loads(caps)["archiveReceipts"] == dict(
            retentionSeconds=86400, persistent=args.sqlite, crossProtocol=args.grpc)
        admin = dict(username="admin", Token=json.loads(request(
            f.connect, username="admin", password=f.secret)[1])["Token"])
        lookup(f, {}, key, 401)
        lookup(f, auth, key, 404)
        for bad in ["", "not-hex", "0"*31, "x"*32, "0"*33]:
            lookup(f, auth, bad, 400)
            reject(bad, 400)
        with closing(f.connect()) as conn:
            start(conn, key, Expect="100-continue")
            send(conn, body)
            status = lookup(f, auth, key)
            assert status["state"] == "RECEIVING" and "sha256" not in status
            lookup(f, admin, key, 404)
            reject(key, 409)
            reject(key, 409, dest=root / "different")
            assert not (root / "note").exists()
            # Finish sending but discard the response after the receiver publishes.
            conn.send(b"0\r\nContent-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n\r\n")
            wait_for(lambda: (root / "note").is_file())
        final = lookup(f, f.login(), key)
        assert final["state"] == "COMMITTED" and final["sha256"] == digest.hex()
        assert final["extractedSize"] == str(len(payload)) and final["archiveSize"] == str(len(body))
        assert (root / "note").read_bytes() == payload
        reject(key, 409, **{"Netdisk-Archive-Confirmed": "true"})
        lookup(f, admin, key, 404)
        assert cli(f, key, args.grpc) == final

        abandoned = secrets.token_hex(16)
        with closing(f.connect()) as conn:
            start(conn, abandoned, Expect="100-continue")
            send(conn, body[:128])
        wait_for(lambda: lookup(f, auth, abandoned)["state"] == "FAILED")
        reject(abandoned, 409)
        bad = secrets.token_hex(16)
        with closing(f.connect()) as conn:
            start(conn, bad, **{"Netdisk-Archive-Confirmed": "true"})
            send(conn, body)
            assert end(conn, bytes(32))[0] == 422
        assert lookup(f, auth, bad)["state"] == "FAILED"
        print("PASS pre-EOF, lost response, digest, disconnect, owner, invalid and duplicate IDs")
        if args.grpc:
            import grpc
            rpc = protocol(f.root)
            with rpc(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
                method = "GetArchiveUploadReceipt"
                caps = call("GetCapabilities", {}).archive_receipts
                assert caps.cross_protocol and caps.retention_seconds == 86400 and caps.persistent == args.sqlite
                call(method, {}, grpc.StatusCode.INVALID_ARGUMENT)
                call(method, dict(receipt_id=bytes(16)), grpc.StatusCode.NOT_FOUND)
                assert call(method, dict(receipt_id=bytes.fromhex(key))).receipt.sha256 == digest
                header = dict(directory=str(root), method="tar", receipt_id=bytes.fromhex(key))
                call("UploadArchive", [dict(header=header)], grpc.StatusCode.ALREADY_EXISTS)
                header.update(confirmed=True)
                call("UploadArchive", [dict(header=header)], grpc.StatusCode.FAILED_PRECONDITION)
                new = secrets.token_bytes(16)
                header.update(receipt_id=new)
                reply = call("UploadArchive", [dict(header=header), dict(chunk=dict(data=body)),
                             dict(commit=dict(archive_size=len(body), sha256=digest))])
                assert reply.receipt_id == new and reply.sha256 == digest
                assert lookup(f, auth, new.hex()) == cli(f, new.hex(), False)
                assert call(method, dict(receipt_id=new)).receipt == reply
            print("PASS gRPC registration, duplicate protection and cross-protocol queries")
        source = f.root / "new.txt"
        source.write_bytes(payload)
        for mode in (["http", "grpc"] if args.grpc else ["http"]):
            row, = f.call("upload", "--archive", "--source", source, "--confirmed", protocol=mode)
            assert row["receiptRecovered"] is False
            assert row["sha256"] == lookup(f, auth, row["receiptId"])["sha256"]
            assert (root / source.name).read_bytes() == payload
        if os.name == "nt":
            partial = secrets.token_hex(16)
            held = root / "locked"
            held.write_bytes(b"existing")
            body2 = archive(("first", b"ok"), ("locked", payload))
            with held.open("rb"), closing(f.connect()) as conn:
                start(conn, partial, **{"Netdisk-Archive-Confirmed": "true"})
                send(conn, body2)
                assert end(conn, hashlib.sha256(body2).digest())[0] == 500
            record = lookup(f, auth, partial)
            assert record["state"] == "PARTIAL" and record["publishedFiles"] == "1"
            assert record["errorCode"] == "PARTIAL_PUBLICATION" and "sha256" not in record
            assert cli(f, partial, args.grpc) == record
            assert held.read_bytes() == b"existing" and (root / "first").read_bytes() == b"ok"
            print("PASS partial publication, receipt and preservation of the other file")
        if args.history:
            with closing(f.connect()) as pinned:
                start(pinned, secrets.token_hex(16), Expect="100-continue")
                for _ in range(101):
                    recent = secrets.token_hex(16)
                    with closing(f.connect()) as conn:
                        start(conn, recent, **{"Netdisk-Archive-Confirmed": "true"})
                        send(conn, body)
                        assert end(conn, bytes(32))[0] == 422
                lookup(f, auth, key, 404)
                assert lookup(f, auth, recent)["state"] == "FAILED"
                last = archive(("pinned", b"ok"))
                send(pinned, last)
                assert end(pinned, hashlib.sha256(last).digest())[0] == 200
            print("PASS per-owner eviction with an active upload")
    with process(f.base, f.root):
        auth = f.login()
        if args.sqlite:
            item = lookup(f, auth, row["receiptId"], 404 if args.history else 200)
            if args.history:
                assert lookup(f, auth, recent)["state"] == "FAILED"
            else:
                assert item["sha256"] == row["sha256"]
                assert lookup(f, auth, key) == final
                assert lookup(f, auth, abandoned)["state"] == "FAILED"
                if os.name == "nt":
                    assert lookup(f, auth, partial) == record
            print("PASS persisted receipts after restart")
        else:
            lookup(f, auth, row["receiptId"], 404)
            print("PASS process-local receipts and persistent output")
        assert (root / source.name).read_bytes() == payload


def interop(home, exe, previous, grpc):
    for i, (server, client) in enumerate(((previous, exe), (exe, previous))):
        root = home / str(i)
        root.mkdir()
        f = Fixture(root, server, client, grpc)
        with patch.dict(os.environ, f.env), process(f.base, f.root):
            f.login()
            for mode in (["http", "grpc"] if grpc else ["http"]):
                source = root / (mode + ".bin")
                source.write_bytes(os.urandom(65536 + 377))
                row, = f.call("upload", "--archive", "--source", source, protocol=mode)
                assert row["state"] == "COMMITTED" and "receiptId" not in row
                assert row["sha256"] and (f.destination / source.name).read_bytes() == source.read_bytes()
    print("PASS new sender with P20 and P20 sender with new receiver")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path, help="P20 netdisk executable")
    parser.add_argument("--sqlite", action="store_true")
    parser.add_argument("--history", action="store_true")
    args = parser.parse_args()
    binary = args.exe.resolve()
    with tempfile.TemporaryDirectory() as home:
        fixture = Fixture(Path(home), binary, binary, args.grpc)
        if args.sqlite:
            fixture.base += ["--archive-receipts", "sqlite"]
        with patch.dict(os.environ, fixture.env):
            run(fixture, args)
        if args.previous:
            interop(Path(home), binary, args.previous.resolve(), args.grpc)
