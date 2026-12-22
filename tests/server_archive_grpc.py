"""Independent task control and server-to-server gRPC archive transfer over loopback TLS."""
import argparse
from contextlib import closing, ExitStack
import hashlib
import json
import os
from pathlib import Path
import queue
import secrets
import sqlite3
import subprocess
import tempfile
import threading
import time
from types import SimpleNamespace
from unittest.mock import patch

from grpc_capabilities import certificate
from native_archive_upload import grpc_peer
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, port, process, request
from work_modes import command


def post(f, auth, body, status=202, op="upload"):
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/transfer/" + op, json.dumps(body),
                     {"Content-Type": "application/json", **auth})
        reply = conn.getresponse()
        data = reply.read()
        assert reply.status == status, (op, status, reply.status)
        if status < 300:
            assert auth["Token"].encode() not in data
            return json.loads(data)


def browser(f, peer, rpc, source, destination, secret):
    script = Path(__file__).parents[1] / "frontend/tests/server-archive-grpc.mjs"
    result = subprocess.run(["node", script.resolve(), f.origin, peer, str(rpc), source, destination],
                            env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_PEER_PASSWORD": secret},
                            check=True, stdout=subprocess.PIPE, text=True, timeout=80)
    print("PASS browser peer options, proxy guard, confirmation, recovery and task details" if rpc
          else "PASS disabled gRPC peer on HTTPS-only server")
    return result.stdout.strip().splitlines()[-1] if rpc else None


def fault_tests(f, args, client, body, auth, leaf):
    pending = queue.Queue()
    mode, received = ["ok"], []
    mock = SimpleNamespace(root=f.root, env=f.env)

    def pause(context):
        event = threading.Event()
        context.add_callback(event.set)
        pending.put(event)
        assert event.wait(40)

    server = grpc_peer(mock, mode, received, pause)

    def send(source=leaf, status=202):
        item = dict(body, taskId=secrets.token_hex(16), paths=[str(source)],
                    grpcTarget=dict(host=HOST, port=mock.rpc))
        return post(f, auth, item, status)

    try:
        # Present the right IP with an unrelated signing key.
        with tempfile.TemporaryDirectory(dir=f.root) as folder:
            root = Path(folder)
            cert, _ = certificate(root, "openssl")
            (root / "transfer.pb").write_bytes((f.root / "transfer.pb").read_bytes())
            stranger = SimpleNamespace(root=root, env=dict(SSL_CERT_FILE=str(cert)))
            wrong = grpc_peer(stranger, mode, received)
            try:
                item = post(f, auth, dict(body, taskId=secrets.token_hex(16),
                                          grpcTarget=dict(host=HOST, port=stranger.rpc)))
                failed, = f.invoke("watch", "--task", item["taskId"], code=1)
                assert failed["state"] == "FAILED" and not received
                print("PASS TLS refuses an untrusted receiving server")
            finally:
                wrong.stop(0).wait(8)
        bad = post(f, auth, dict(body, taskId=secrets.token_hex(16), method="zstd", level=4,
                                 grpcTarget=dict(host=HOST, port=mock.rpc)))
        refused, = f.invoke("watch", "--task", bad["taskId"], code=1)
        assert refused["errorCode"] == "PEER_REJECTED" and not received
        for name, state, error, code in [
                ("old", "FAILED", "PEER_REJECTED", 1), ("ok", "SUCCEEDED", None, 0),
                ("lost", "UNCERTAIN", "RECEIPT_UNKNOWN", 2), ("digest", "UNCERTAIN", "RECEIPT_UNKNOWN", 2),
                ("count", "UNCERTAIN", "RECEIPT_UNKNOWN", 2), ("partial", "FAILED", "PARTIAL_PUBLICATION", 1)]:
            mode[0] = name
            before = len(received)
            job = send()
            item, = f.invoke("watch", "--task", job["taskId"], protocol="grpc", code=code)
            assert item["state"] == state and item.get("errorCode") == error, item
            assert len(received) == before + (name != "old")
            if name == "ok":
                assert item["archiveReceipt"]["sha256"] == received[-1].hex()
            else:
                assert "archiveReceipt" not in item
            if name == "partial":
                assert item["publishedFiles"] == "1"
            assert post(f, auth, dict(taskId=job["taskId"]), 200, "status") == item
        print("PASS capability check, no automatic replay, actual wire SHA-256, ambiguous and partial receipts")
        mode[0] = "committing"
        task = send()["taskId"]
        cancelled = pending.get(timeout=12)
        f.invoke("stop", "--task", task)
        assert f.invoke("watch", "--task", task, code=2)[0]["state"] == "UNCERTAIN"
        assert cancelled.wait(8)

        mode[0] = "slow"
        big = f.root / "large.bin"
        big.write_bytes(os.urandom(16 * 1024 * 1024 + 377))
        ids = [send(big)["taskId"] for _ in range(6)]
        stopped = [pending.get(timeout=15) for _ in range(2)]
        send(big, 429)
        items = [j for j in f.invoke("list") if j["taskId"] in ids]
        assert sorted(t["state"] for t in items) == ["QUEUED"] * 4 + ["RUNNING"] * 2
        assert all("archiveReceipt" not in t and "receivedFiles" not in t["progress"] for t in items)
        with client(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
            for job in sorted(items, key=lambda t: t["state"]):
                call("StopTransferTask", dict(task_id=bytes.fromhex(job["taskId"])))
        assert all(event.wait(8) for event in stopped)
        for task in ids:
            assert f.invoke("watch", "--task", task, code=1)[0]["state"] == "STOPPED"
        mode[0] = "ok"
        assert f.invoke("watch", "--task", send()["taskId"])[0]["state"] == "SUCCEEDED"
        print("PASS two slow streams, queue bound, cross-protocol stop, post-commit cancellation and reuse")

        if args.lifecycle:
            with process([args.lifecycle.resolve()], f.root) as child:
                # Use the lifecycle harness on a separate HTTPS endpoint.
                from http.client import HTTPSConnection
                import ssl
                number = port()
                assert command(child, f"{number} {port()} 1") == "ready"
                tls = ssl.create_default_context(cafile=f.env["SSL_CERT_FILE"])
                other = SimpleNamespace(connect=lambda: HTTPSConnection(HOST, number, context=tls, timeout=6))
                status, raw = request(other.connect, password=f.secret)
                assert status == 200
                mode[0] = "slow"
                post(other, dict(username="user", Token=json.loads(raw)["Token"]),
                     dict(body, paths=[str(big)], grpcTarget=dict(host=HOST, port=mock.rpc)))
                cancelled = pending.get(timeout=12)
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=12) == 0 and cancelled.wait(5)
                print("PASS active sender shutdown")
    finally:
        server.stop(0).wait(8)


def run(f, args):
    root = f.root
    leaf = root / "文件.bin"
    leaf.write_bytes(os.urandom(377))
    peer_root = root / "receiver"
    peer_root.mkdir()
    other = secrets.token_hex(18)
    with closing(sqlite3.connect(peer_root / "users.db")) as db, db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'receiver',?,0)", (other,))
    with ExitStack() as stack:
        stack.enter_context(process(f.base, root))
        auth = f.login()
        status, data = request(f.connect, auth["Token"])
        caps = json.loads(data)
        assert status == 200 and caps["backgroundGrpcUpload"] == args.grpc
        rpc = port()
        target = dict(host=HOST, port=rpc, confirmed=False)
        body = dict(taskId=secrets.token_hex(16), username="receiver", token=auth["Token"],
                    destination=str(root / "remote"), paths=[str(leaf)], method="tar", level=0,
                    grpcTarget=target)
        for invalid in (dict(host=HOST), dict(proxy=dict(type="http", host=HOST, port=42)),
                        dict(grpcTarget=dict(target, extra=True)), dict(grpcTarget=dict(target, host="user@localhost")),
                        dict(grpcTarget=dict(target, host=HOST + ":443")), dict(grpcTarget=dict(target, port=0)),
                        dict(grpcTarget=dict(target, port=65536)), dict(paths=["relative"]),
                        dict(grpcTarget=dict(target, confirmed=1))):
            post(f, auth, dict(body, **invalid), 400)
        post(f, {}, body, 401)
        if not args.grpc:
            post(f, auth, body, 400)
            if args.browser:
                browser(f, "", "", leaf, root, other)
            assert not f.invoke("list")
            print("PASS HTTPS-only sender refuses gRPC targets without enqueue")
            return

        import grpc
        client = protocol(root)
        cert = Path(f.env["SSL_CERT_FILE"])
        key = root / "grpc-test-key.pem"
        with client(f.rpc, cert, auth["Token"]) as call:
            assert call("GetCapabilities", {}).background_grpc_upload
            req = dict(task_id=bytes.fromhex(body["taskId"]), paths=[str(leaf)], destination=str(root),
                       username="user", token=auth["Token"], grpc_target=target, method="tar", level=0)
            for invalid in (dict(host=HOST), dict(proxy={}), dict(grpc_target=dict(target, port=70000))):
                call("StartBatchUpload", dict(req, **invalid), grpc.StatusCode.INVALID_ARGUMENT)
        assert not f.invoke("list")
        if args.legacy_sender:
            with tempfile.TemporaryDirectory(dir=root) as folder:
                old = Tasks(Path(folder), args.legacy_sender.resolve(), args.exe.resolve(), True)
                with process(old.base, old.root):
                    login = old.login()
                    post(old, login, body, 400)
                    with client(old.rpc, Path(old.env["SSL_CERT_FILE"]), login["Token"]) as call:
                        assert not call("GetCapabilities", {}).background_grpc_upload
                        call("StartBatchUpload", req, grpc.StatusCode.INVALID_ARGUMENT)
                    assert not old.invoke("list")
                    for control in ("http", "grpc"):
                        result = old.invoke("upload", "--peer", old.origin, "--peer-username", "user",
                                            "--directory", root / "legacy", "--source", leaf,
                                            "--peer-protocol", "grpc", "--peer-grpc-port", str(old.rpc),
                                            protocol=control, lines=(old.secret,), code=1)
                        assert not result
                    assert not old.invoke("list")
                    print("PASS older sender cannot turn a gRPC target into HTTPS")
        peer_host = f"{HOST}:{port()}"
        peer = "https://" + peer_host
        stack.enter_context(process([f.base[0], "--http-port", peer_host.split(":")[1],
                                     "--listen-address", HOST, "--database-path", "users.db",
                                     "--tls-cert-chain", cert, "--tls-private-key", key,
                                     "--grpc-port", str(rpc), "--threads", "2"], peer_root))
        f.invoke("list", origin=peer, user="receiver", secret=other)
        source = root / "中文目录"
        (source / "empty").mkdir(parents=True)
        (source / "zero").touch()
        payload = source / "large.bin"
        payload.write_bytes(os.urandom(1024 * 1024 + 377))
        digest = hashlib.sha256(payload.read_bytes()).digest()

        def upload(dest, *extra, control="http", method="tar", data="grpc", file=leaf, code=0):
            opts = ["--peer-grpc-port", str(rpc)] if data == "grpc" else []
            return f.invoke("upload", "--peer", peer, "--peer-username", "receiver",
                            "--directory", dest, "--source", file, "--method", method,
                            "--peer-protocol", data, *opts, "--wait", *extra, protocol=control,
                            lines=(other,), code=code)

        for data in ("http", "grpc"):
            for control in ("http", "grpc"):
                dest = root / (data + "-" + control)
                job, = upload(dest, "--source", source, control=control, data=data)
                assert job["state"] == "SUCCEEDED" and job["peerProtocol"] == data, job
                assert (dest / leaf.name).read_bytes() == leaf.read_bytes()
                tree = dest / source.name
                assert (tree / "zero").read_bytes() == b"" and (tree / "empty").is_dir()
                assert hashlib.sha256((tree / payload.name).read_bytes()).digest() == digest
                if data == "grpc":
                    r = job["archiveReceipt"]
                    assert r["fileCount"] == "3" and r["directoryCount"] == "2"
                    assert int(r["extractedSize"]) == payload.stat().st_size + 377
                    assert len(bytes.fromhex(r["sha256"])) == 32 and job["confirmed"] is False
                else:
                    assert "archiveReceipt" not in job and "confirmed" not in job
                reverse = "http" if control == "grpc" else "grpc"
                assert f.invoke("status", "--task", job["taskId"], protocol=reverse) == [job]
        print("PASS independent control/data matrix, UTF-8, directories, empty files and 377-byte tails")

        conflict = root / "conflict"
        conflict.mkdir()
        (conflict / leaf.name).write_bytes(b"original")
        failed, = upload(conflict, code=1)
        assert failed["errorCode"] == "PEER_REJECTED" and failed["state"] == "FAILED", failed
        assert (conflict / leaf.name).read_bytes() == b"original"
        assert upload(conflict, "--confirmed")[0]["confirmed"]
        assert (conflict / leaf.name).read_bytes() == leaf.read_bytes()
        for extra in (["--confirmed"], ["--peer-grpc-port", str(rpc)]):
            assert not upload(conflict, *extra, data="http", code=1)
        assert not upload(conflict, "--proxy-type", "http", "--proxy-host", HOST,
                          "--proxy-port", "80", code=1)
        assert not upload(conflict, data="invalid", code=1)
        auth = f.login()
        body["token"] = auth["Token"]
        for bad in (dict(token="expired"), dict(grpcTarget=dict(host=HOST, port=port())),
                    dict(grpcTarget=dict(host="localhost", port=rpc), token="expired")):
            task = post(f, auth, dict(body, taskId=secrets.token_hex(16), **bad))
            failed, = f.invoke("watch", "--task", task["taskId"], code=1)
            assert failed["state"] == "FAILED" and "archiveReceipt" not in failed
        assert not (root / "remote" / leaf.name).exists()
        same = post(f, auth, dict(body, grpcTarget=dict(host=HOST, port=f.rpc)))
        assert f.invoke("watch", "--task", same["taskId"])[0]["state"] == "SUCCEEDED"
        assert (root / "remote" / leaf.name).read_bytes() == leaf.read_bytes()
        print("PASS explicit overwrite, invalid flags, rejected credentials, unavailable port, self-transfer")
        if args.browser:
            task = browser(f, peer_host, rpc, leaf, conflict, other)
            assert f.invoke("status", "--task", task, protocol="grpc")[0]["confirmed"]
        fault_tests(f, args, client, body, auth, leaf)
        if args.profiles:
            for i, p in enumerate(caps["download"]):
                opts = ["--level", str(p["defaultLevel"])]
                if p["codec"]:
                    opts.extend(["--codec", p["codec"]])
                dest = root / f"profile-{i}"
                item, = upload(dest, *opts, method=p["method"], control="grpc" if i % 2 else "http")
                assert item["state"] == "SUCCEEDED" and (dest / leaf.name).read_bytes() == leaf.read_bytes()
            print("PASS", len(caps["download"]), "archive profiles")
        # Outgoing gRPC does not require an incoming listener, even with a non-gRPC control binary.
        with tempfile.TemporaryDirectory(dir=root) as folder, ExitStack() as scope:
            out = Tasks(Path(folder), args.exe.resolve(), (args.http_cli or args.exe).resolve(), False)
            # Both servers use the same loopback identity. Two test roots have identical subject names.
            out.base[out.base.index("--tls-cert-chain") + 1] = cert
            out.base[out.base.index("--tls-private-key") + 1] = key
            out.env = f.env.copy()
            with patch.dict(os.environ, dict(grpc_proxy=f"http://{HOST}:{port()}", no_proxy="", NO_PROXY="")):
                scope.enter_context(process(out.base, out.root))
            for _ in range(100):
                with closing(f.connect()) as conn:
                    conn.port = int(out.origin.rsplit(":", 1)[1])
                    try:
                        conn.connect()
                        break
                    except ConnectionRefusedError:
                        time.sleep(.05)
            dest = root / "outgoing"
            item, = out.invoke("upload", "--peer", peer, "--peer-username", "receiver",
                               "--directory", dest, "--source", leaf, "--peer-protocol", "grpc",
                               "--peer-grpc-port", str(rpc), "--wait", lines=(other,))
            assert item["state"] == "SUCCEEDED" and (dest / leaf.name).read_bytes() == leaf.read_bytes()
            print("PASS HTTPS control without an inbound gRPC listener, ambient proxy ignored")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--http-cli", type=Path)
    parser.add_argument("--legacy-sender", type=Path)
    parser.add_argument("--profiles", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="server-upload-") as folder:
        exe = args.exe.resolve()
        fixture = Tasks(Path(folder), exe, exe, args.grpc)
        with patch.dict(os.environ, fixture.env):
            run(fixture, args)
