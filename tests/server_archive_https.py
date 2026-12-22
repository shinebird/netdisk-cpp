"""Verified HTTPS push using independent local TLS servers, isolated accounts and test files."""
import argparse
import base64
from contextlib import closing, ExitStack
import hashlib
from http.client import HTTPSConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from queue import Queue
import secrets
import select
import socket
import socketserver
import sqlite3
import ssl
import subprocess
import tempfile
from threading import Event
import time
from types import SimpleNamespace
from unittest.mock import patch

from local_tls import issue
from native_archive_download import sha
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, port, process, request
from server_archive_grpc import post
from server_archive_pull import wait
from transfer_socks5 import serving
from work_modes import command


def login(connect, secret):
    for _ in range(100):
        try:
            status, raw = request(connect, password=secret)
            assert status == 200
            return json.loads(raw)["Token"]
        except ConnectionRefusedError:
            time.sleep(.05)
    raise TimeoutError("test server startup")


def job(path, destination, number, token, **options):
    return dict(taskId=secrets.token_hex(16), username="user", token=token, paths=[str(path)],
                destination=str(destination), method="tar", level=0,
                verifiedHttpsTarget=dict(host=HOST, port=number), **options)


def faults(f, args, leaf, cert, key):
    pending = Queue()
    received = []
    mode = "ok"

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def reply(self, status=200, **fields):
            raw = json.dumps(fields).encode()
            self.send_response(status)
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self):
            assert self.path == "/service/capabilities"
            self.reply(version=1, uploadArchive=mode != "old", batchUploadArchive=True,
                       download=[dict(method="tar", codec="", minLevel=0, maxLevel=0)])

        def handle_expect_100(self):
            if mode == "early":
                self.reply(state="COMMITTED")
                return False
            return super().handle_expect_100()

        def hold(self):
            self.connection.settimeout(30)
            done = Event()
            pending.put(done)
            try:
                while self.rfile.read(65536):
                    pass
                done.set()
            except (ConnectionError, ssl.SSLError):
                done.set()

        def do_POST(self):
            assert self.path == "/service/file/upload/archive"
            assert self.headers["Expect"] == "100-continue"
            if mode == "slow":
                # Keep the receive window full until the stop checks finish.
                pending.put(None)
                release.wait(25)
                return
            data = bytearray()
            while size := int(self.rfile.readline(), 16):
                data.extend(self.rfile.read(size))
                assert self.rfile.read(2) == b"\r\n"
            digest = hashlib.sha256(data).digest()
            assert self.rfile.readline() == b"Content-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n"
            assert self.rfile.readline() == b"\r\n"
            received.append(digest.hex())
            if mode == "lost":
                self.close_connection = True
            elif mode == "committing":
                self.hold()
            elif mode == "partial":
                self.reply(500, state="PARTIAL", published="1")
            elif mode == "invalid":
                self.reply(500, state="PARTIAL", published="2")
            elif mode == "refused":
                self.reply(409, error="Conflict")
            elif mode == "internal":
                self.reply(500, error="Unknown outcome")
            else:
                self.reply(state="COMMITTED", archiveSize=str(len(data)), extractedSize="377",
                           fileCount="2" if mode == "count" else "1", directoryCount="0",
                           sha256="00" * 32 if mode == "digest" else digest.hex())

    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    server = ThreadingHTTPServer((HOST, 0), Peer)
    server.socket = tls.wrap_socket(server.socket, server_side=True)
    release = Event()
    with ExitStack() as stack:
        number = stack.enter_context(serving(server))
        stack.callback(release.set)
        auth = f.login()
        other = "grpc" if args.grpc else "http"

        def make(source=leaf):
            return job(source, f.destination, number, "fixture")

        for mode, state, error in [
                ("old", "FAILED", "PEER_REJECTED"), ("early", "FAILED", "UPLOAD_FAILED"),
                ("lost", "UNCERTAIN", "RECEIPT_UNKNOWN"), ("digest", "UNCERTAIN", "RECEIPT_UNKNOWN"),
                ("count", "UNCERTAIN", "RECEIPT_UNKNOWN"), ("internal", "UNCERTAIN", "RECEIPT_UNKNOWN"),
                ("invalid", "UNCERTAIN", "RECEIPT_UNKNOWN"), ("partial", "FAILED", "PARTIAL_PUBLICATION"),
                ("refused", "FAILED", "PEER_REJECTED"), ("ok", "SUCCEEDED", None)]:
            start = len(received)
            body = make()
            post(f, auth, body)
            item = wait(f, auth, body["taskId"], state)
            assert item.get("errorCode") == error, item
            assert len(received) == start + (mode not in ("old", "early"))
            info = item["verifiedHttpsUpload"]
            assert "archiveReceipt" not in item and "publishedFiles" not in item
            if mode == "ok":
                assert info["receipt"]["sha256"] == received[-1]
            else:
                assert "receipt" not in info
            if mode == "partial":
                assert info["publishedFiles"] == "1"
            assert f.invoke("status", "--task", item["taskId"], protocol=other) == [item]
            auth = f.login()
        print("PASS wire SHA-256, early/negative/partial replies, lost and inconsistent receipts, no replay")

        mode = "committing"
        task = post(f, auth, make())["taskId"]
        closed = pending.get(timeout=12)
        item = post(f, auth, dict(taskId=task), 200, "status")
        assert item["progress"]["totalFiles"] == 1 and "receivedFiles" not in item["progress"]
        f.invoke("stop", "--task", task, protocol=other)
        assert closed.wait(8)
        assert f.invoke("watch", "--task", task, code=2)[0]["state"] == "UNCERTAIN"

        mode = "slow"
        big = f.root / "slow.bin"
        big.write_bytes(os.urandom(16 * 1024 * 1024 + 377))
        tasks = [post(f, auth, make(big))["taskId"] for _ in range(6)]
        for _ in range(2):
            pending.get(timeout=15)
        post(f, auth, make(big), 429)
        rows = [r for r in f.invoke("list") if r["taskId"] in tasks]
        assert sorted(r["state"] for r in rows) == ["QUEUED"] * 4 + ["RUNNING"] * 2
        for row in sorted(rows, key=lambda r: r["state"]):
            f.invoke("stop", "--task", row["taskId"], protocol=other)
        auth = f.login()
        for task in tasks:
            wait(f, auth, task, "STOPPED")
        release.set()
        mode = "ok"
        wait(f, auth, post(f, auth, make())["taskId"])
        print("PASS two active, four queued, overload, cross-protocol cancellation, reuse and uncertain stop")

        if args.lifecycle:
            mode = "slow"
            release.clear()
            with process([args.lifecycle.resolve()], f.root) as child:
                sender = port()
                assert command(child, f"{sender} {port() if args.grpc else 0} 1") == "ready"
                ctx = ssl.create_default_context(cafile=str(cert))
                api = SimpleNamespace(connect=lambda: HTTPSConnection(HOST, sender, context=ctx, timeout=6))
                status, raw = request(api.connect, password=f.secret)
                assert status == 200
                post(api, dict(username="user", Token=json.loads(raw)["Token"]), make(big))
                pending.get(timeout=12)
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=15) == 0
            print("PASS active sender shutdown")


def expiry(f, short, leaf, cert, key):
    home = f.root / "short"
    home.mkdir()
    target = Tasks(home, short, short, False)
    target.base[target.base.index("--tls-cert-chain") + 1] = cert
    target.base[target.base.index("--tls-private-key") + 1] = key
    paused = Queue()
    release = Event()
    data = home / "payload.bin"
    data.write_bytes(os.urandom(12 * 1024 * 1024 + 377))
    number = int(target.origin.rsplit(":", 1)[1])

    class Delay(socketserver.BaseRequestHandler):
        def handle(self):
            count = 0
            try:
                with socket.create_connection((HOST, number), timeout=15) as remote:
                    while True:
                        readable, _, _ = select.select([remote, self.request], [], [], 20)
                        if not readable:
                            return
                        for stream in readable:
                            buf = stream.recv(65536)
                            if not buf:
                                return
                            if stream is self.request:
                                count += len(buf)
                                if count > 1024 * 1024 and not release.is_set():
                                    paused.put(True)
                                    release.wait(15)
                                remote.sendall(buf)
                            else:
                                self.request.sendall(buf)
            except OSError:
                pass

    with ExitStack() as stack:
        auth = f.login()
        stack.enter_context(process(target.base, home))
        relay = socketserver.ThreadingTCPServer((HOST, 0), Delay)
        relay.daemon_threads = True
        via = stack.enter_context(serving(relay))
        stack.callback(release.set)
        ctx = ssl.create_default_context(cafile=str(cert))
        token = login(lambda: HTTPSConnection(HOST, number, context=ctx, timeout=6), target.secret)
        claims = json.loads(base64.urlsafe_b64decode(token.split(".")[1] + "=="))
        assert 3 <= claims["exp"] - claims["iat"] <= 10
        running = [post(f, auth, job(data, home / str(i), via, token))["taskId"] for i in range(2)]
        for _ in running:
            paused.get(timeout=9)
        queued = post(f, auth, job(leaf, home / "queued", via, token))
        assert queued["state"] == "QUEUED" and claims["exp"] > time.time()
        time.sleep(claims["exp"] - time.time() + .6)
        release.set()
        for i, task in enumerate(running):
            wait(f, auth, task)
            assert sha(home / str(i) / data.name) == sha(data)
        assert wait(f, auth, queued["taskId"], "FAILED")["errorCode"] == "PEER_REJECTED"
        assert not (home / "queued" / leaf.name).exists()
        print("PASS authenticated uploads crossed token expiry and queued upload was rejected")


def run(f, args):
    root = f.root
    cert, key = Path(f.env["SSL_CERT_FILE"]), root / "grpc-test-key.pem"
    leaf = root / "文件.bin"
    leaf.write_bytes(os.urandom(377))
    tree = root / "资料"
    (tree / "空目录").mkdir(parents=True)
    (tree / "empty").touch()
    data = tree / "payload.bin"
    data.write_bytes(os.urandom(1024 * 1024 + 377))
    with closing(sqlite3.connect(root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    home = root / "receiver"
    home.mkdir()
    target = Tasks(home, args.exe.resolve(), f.cli, False)
    roots = root / "roots.pem"
    peer_cert, peer_key = issue(home, "receiver")
    target.base[target.base.index("--tls-cert-chain") + 1] = peer_cert
    target.base[target.base.index("--tls-private-key") + 1] = peer_key
    roots.write_bytes(cert.read_bytes() + peer_cert.read_bytes())
    number = int(target.origin.rsplit(":", 1)[1])
    receiver_tls = ssl.create_default_context(cafile=str(peer_cert))

    def receiver_login():
        return login(lambda: HTTPSConnection(HOST, number, context=receiver_tls, timeout=6), target.secret)

    controls = ["http", "grpc"] if args.grpc else ["http"]
    with ExitStack() as stack:
        stack.enter_context(process(target.base, home))
        stack.enter_context(process([*f.base, "--tls-ca-file", roots], root))
        auth = f.login()
        status, raw = request(f.connect, auth["Token"])
        caps = json.loads(raw)
        assert status == 200 and caps["backgroundVerifiedHttpsUpload"]
        body = job(leaf, f.destination, number, receiver_login())
        peer = body["verifiedHttpsTarget"]
        post(f, {}, body, 401)
        for change in (dict(host="x@localhost"), dict(host=HOST + ":443"), dict(port=0),
                       dict(port=65536), dict(extra=True), dict(confirmed=1)):
            post(f, auth, dict(body, verifiedHttpsTarget=dict(peer, **change)), 400)
        for change in (dict(proxy=dict(type="http", host=HOST, port=42)), dict(host=HOST),
                       dict(grpcTarget=peer), dict(javaCompatible=True), dict(destination="relative"), dict(paths=[]),
                       dict(paths=["relative"]), dict(token="x\ny"), dict(level=1)):
            post(f, auth, dict(body, **change), 400)
        java = dict(body, javaCompatible=True)
        del java["verifiedHttpsTarget"]
        post(f, auth, dict(java, grpcTarget=peer), 400)
        java["host"] = f"{HOST}:{number}"
        post(f, auth, dict(java, javaCompatible="true"), 400)
        post(f, auth, dict(java, method="zip", codec="bzip2", level=4), 400)
        if args.grpc:
            import grpc
            client = protocol(root)
            query = dict(task_id=bytes.fromhex(body["taskId"]), destination=str(f.destination),
                         paths=[str(leaf)], username="user", token=body["token"], method="tar", level=0,
                         verified_https_target=peer)
            with client(f.rpc, cert, auth["Token"]) as call:
                assert call("GetCapabilities", {}).background_verified_https_upload
                for invalid in (dict(host=HOST), dict(proxy={}), dict(grpc_target=peer),
                                dict(java_compatible=True), dict(verified_https_target=dict(peer, port=65536))):
                    call("StartBatchUpload", dict(query, **invalid), grpc.StatusCode.INVALID_ARGUMENT)
                java_query = dict(query, java_compatible=True)
                del java_query["verified_https_target"]
                call("StartBatchUpload", dict(java_query, grpc_target=peer), grpc.StatusCode.INVALID_ARGUMENT)
                call("StartBatchUpload", dict(java_query, host=java["host"], method="zip", codec="bzip2", level=4),
                     grpc.StatusCode.INVALID_ARGUMENT)
        assert not f.invoke("list")
        print("PASS sender capabilities, authentication, exclusive target, path, token, port and proxy checks")

        def send(dest, *extra, control="http", code=0, user="user", origin=target.origin,
                 mode="verified", secret=target.secret):
            flag = ["--https-mode", mode] if mode else []
            return f.invoke("upload", "--peer", origin, "--peer-username", "user", "--method", "tar",
                            "--tls-ca-file", roots, "--source", leaf, "--directory", dest, "--wait",
                            *flag, *extra, protocol=control, lines=(secret,), user=user, code=code)

        for control in controls:
            dest = root / control
            item, = send(dest, "--source", tree, control=control)
            info = item["verifiedHttpsUpload"]
            receipt = info["receipt"]
            assert item["state"] == "SUCCEEDED" and item["peerProtocol"] == "http"
            assert not info["confirmed"] and "archiveReceipt" not in item and "confirmed" not in item
            assert receipt["fileCount"] == "3" and receipt["directoryCount"] == "2"
            assert int(receipt["extractedSize"]) == data.stat().st_size + 377
            assert len(bytes.fromhex(receipt["sha256"])) == 32
            assert sha(dest / leaf.name) == sha(leaf)
            output = dest / tree.name
            assert (output / "空目录").is_dir() and not (output / "empty").stat().st_size
            assert sha(output / data.name) == sha(data)
            reverse = "grpc" if args.grpc and control == "http" else "http"
            assert f.invoke("status", "--task", item["taskId"], protocol=reverse) == [item]
            assert not f.invoke("status", "--task", item["taskId"], user="admin", code=1)
        print("PASS HTTPS upload with independent controls, two roots, nested paths, empty entries and short tails")

        dest = root / "conflict"
        dest.mkdir()
        original = dest / leaf.name
        original.write_bytes(b"old")
        assert send(dest, code=1)[0]["errorCode"] == "PEER_REJECTED" and original.read_bytes() == b"old"
        assert send(dest, "--confirmed", user="admin")[0]["verifiedHttpsUpload"]["confirmed"]
        assert sha(original) == sha(leaf)
        if os.name == "nt":
            second = root / "second"
            second.write_bytes(b"second")
            locked = dest / second.name
            locked.write_bytes(b"kept")
            original.write_bytes(b"old")
            with locked.open("rb"):
                failed, = send(dest, "--confirmed", "--source", second, code=1, control=controls[-1])
            assert failed["errorCode"] == "PARTIAL_PUBLICATION", failed
            assert failed["verifiedHttpsUpload"]["publishedFiles"] == "1"
            assert sha(original) == sha(leaf) and locked.read_bytes() == b"kept"
            assert not list(dest.glob("*.part"))
            print("PASS real partial publication, prior destination and staging cleanup")
        for mode, flags in [("invalid", []), ("legacy", ["--confirmed"]), ("java", ["--confirmed"]),
                            ("java", ["--peer-protocol", "grpc", "--peer-grpc-port", "443"]),
                            ("verified", ["--peer-grpc-port", "443"]),
                            ("verified", ["--proxy-type", "http", "--proxy-port", "80", "--proxy-host", HOST]),
                            ("verified", ["--peer-protocol", "grpc", "--peer-grpc-port", "443"])]:
            assert not send(dest, *flags, mode=mode, code=1)
        for i, mode in enumerate(["legacy", None]):
            dest = root / f"compat-{i}"
            item, = send(dest, mode=mode)
            assert "verifiedHttpsUpload" not in item and sha(dest / leaf.name) == sha(leaf)
        for control in controls:
            dest = root / f"java-{control}"
            item, = send(dest, mode="java", control=control)
            assert item["state"] == "SUCCEEDED" and sha(dest / leaf.name) == sha(leaf)
            assert "verifiedHttpsUpload" not in item and "archiveReceipt" not in item
        assert not send(dest, mode="java", secret=secrets.token_hex(16), code=1)
        print("PASS overwrite, admin, invalid CLI options, default, legacy and explicit Java upload")

        auth = f.login()
        token = receiver_login()
        race = [job(leaf, root / "race", number, token) for _ in range(2)]
        for item in race:
            post(f, auth, item)
        post(f, auth, race[0], 409)
        for _ in range(200):
            states = [post(f, auth, dict(taskId=item["taskId"]), 200, "status") for item in race]
            if all(r["state"] in ("SUCCEEDED", "FAILED") for r in states):
                break
            time.sleep(.05)
        winner = next(r for r in states if r["state"] == "SUCCEEDED")
        loser = next(r for r in states if r != winner)
        assert wait(f, auth, loser["taskId"], "FAILED")["errorCode"] == "PEER_REJECTED"
        assert sha(root / "race" / leaf.name) == sha(leaf)
        stranger = root / "stranger"
        stranger.mkdir()
        wrong_cert, wrong_key = issue(stranger, "untrusted")
        with process([f.base[0], "--listen-address", HOST, "--http-port", str(untrusted := port()),
                      "--database-path", "users.db", "--tls-cert-chain", wrong_cert,
                      "--tls-private-key", wrong_key], home):
            ctx = ssl.create_default_context(cafile=str(wrong_cert))
            other_token = login(lambda: HTTPSConnection(HOST, untrusted, context=ctx, timeout=6), target.secret)
            bad = job(leaf, root / "bad", untrusted, other_token)
            wait(f, auth, post(f, auth, bad)["taskId"], "FAILED")
        invalid = job(leaf, root / "refused", number, "expired")
        assert wait(f, auth, post(f, auth, invalid)["taskId"], "FAILED")["errorCode"] == "PEER_REJECTED"
        bad = job(leaf, root / "bad", number, token)
        bad["verifiedHttpsTarget"]["host"] = "localhost"
        wait(f, auth, post(f, auth, bad)["taskId"], "FAILED")
        assert not (root / "bad").exists()
        if args.profiles:
            for i, profile in enumerate(caps["download"]):
                dest = root / f"profile-{i}"
                payload = job(leaf, dest, number, token)
                payload.update(method=profile["method"], codec=profile["codec"], level=profile["defaultLevel"])
                wait(f, auth, post(f, auth, payload)["taskId"])
                assert sha(dest / leaf.name) == sha(leaf)
            print("PASS", len(caps["download"]), "advertised compression profiles")
        assert all(s not in json.dumps(f.invoke("list")) for s in [token, target.secret, auth["Token"]])
        print("PASS conflict race, duplicate ID, credentials, hostname mismatch and history")

        if args.legacy:
            old_home = root / "old"
            old_home.mkdir()
            old = Tasks(old_home, args.legacy.resolve(), f.cli, args.grpc)
            with process([*old.base, "--tls-ca-file", peer_cert], old_home):
                old_auth = old.login()
                post(old, old_auth, body, 400)
                if args.grpc:
                    with client(old.rpc, Path(old.env["SSL_CERT_FILE"]), old_auth["Token"]) as call:
                        assert not call("GetCapabilities", {}).background_verified_https_upload
                        call("StartBatchUpload", query, grpc.StatusCode.INVALID_ARGUMENT)
                for control in controls:
                    assert not old.invoke("upload", "--peer", target.origin, "--peer-username", "user",
                                          "--source", leaf, "--directory", old.destination,
                                          "--https-mode", "verified", code=1, lines=(target.secret,), protocol=control)
                assert not old.invoke("list")
                before = f.cli
                try:
                    f.cli = args.legacy.resolve()
                    for control in controls:
                        items = f.invoke("list", protocol=control)
                        assert items and all("verifiedHttpsUpload" not in item for item in items)
                    old.cli = f.cli
                    both = old_home / "both.pem"
                    both.write_bytes(peer_cert.read_bytes() + Path(old.env["SSL_CERT_FILE"]).read_bytes())
                    old.invoke("upload", "--peer", target.origin, "--peer-username", "user",
                               "--source", leaf, "--directory", old.destination, "--tls-ca-file", both,
                               "--wait", lines=(target.secret,))
                    assert sha(old.destination / leaf.name) == sha(leaf)
                finally:
                    f.cli = before
            # Give this instance the same TLS identity as the current sender.
            with process([args.legacy.resolve(), "--listen-address", HOST, "--http-port", str(n := port()),
                          "--database-path", "users.db", "--tls-cert-chain", cert, "--tls-private-key", key], home):
                origin = f"https://{HOST}:{n}"
                ctx = ssl.create_default_context(cafile=str(cert))
                login(lambda: HTTPSConnection(HOST, n, context=ctx, timeout=6), target.secret)
                send(home / "from-new", origin=origin)
                assert sha(home / "from-new" / leaf.name) == sha(leaf)
            print("PASS P19 history, legacy sender, verified receiver, unsupported sender cannot downgrade")

        if args.browser:
            script = Path(__file__).parents[1] / "frontend/tests/server-archive-https.mjs"
            subprocess.run(["node", script.resolve(), f.origin, f"{HOST}:{number}", leaf, root / "conflict"],
                           check=True, timeout=90, env={**f.env, "NETDISK_TEST_PASSWORD": f.secret,
                                                        "NETDISK_PEER_PASSWORD": target.secret})
            assert sha(root / "conflict" / leaf.name) == sha(leaf)
            assert sha(root / "conflict-java" / leaf.name) == sha(leaf)
        faults(f, args, leaf, cert, key)
        if args.short_receiver:
            expiry(f, args.short_receiver.resolve(), leaf, cert, key)
        with process([*f.base[:1], "--listen-address", HOST, "--http-port", str(n := port()),
                      "--database-path", "users.db", "--tls-cert-chain", cert, "--tls-private-key", key,
                      "--tls-verify-peer", "false"], root):
            ctx = ssl.create_default_context(cafile=str(cert))
            other = SimpleNamespace(connect=lambda: HTTPSConnection(HOST, n, context=ctx, timeout=8))
            other_auth = dict(username="user", Token=login(other.connect, f.secret))
            assert not json.loads(request(other.connect, other_auth["Token"])[1])["backgroundVerifiedHttpsUpload"]
            post(other, other_auth, body, 400)
            print("PASS disabled TLS verification disables verified push")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--profiles", action="store_true")
    parser.add_argument("--legacy", type=Path, help="P19 executable")
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--short-receiver", type=Path, help="Isolated receiver with a 3-10 second JWT")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="verified-https-") as folder:
        exe = args.exe.resolve()
        fixture = Tasks(Path(folder), exe, exe, args.grpc)
        with patch.dict(os.environ, fixture.env):
            run(fixture, args)
