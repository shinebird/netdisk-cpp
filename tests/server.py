"""Local TLS integration of the production CLI, shared login and Server::requestStop."""
import argparse
import base64
from contextlib import closing, contextmanager
import http.client
import json
from pathlib import Path
import secrets
import socket
import sqlite3
import ssl
import struct
import subprocess
import tempfile
import time

from batch_upload_websocket import websocket
from grpc_capabilities import certificate, file_tree
from grpc_download import compare_downloads

HOST = "127.0.0.1"


def port():
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def released(number):
    with socket.socket() as sock:
        sock.settimeout(1)
        assert sock.connect_ex((HOST, number)) != 0, "listener was not closed"


@contextmanager
def process(command, root):
    child = subprocess.Popen(command, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
    try:
        yield child
    finally:
        if child.poll() is None:
            child.kill()
        child.wait(timeout=5)
        if child.returncode not in (0, -9, 1):
            print("Child exit", child.returncode, child.stderr.read()[-400:])


def request(connect, token=None, username="user", password=None):
    conn = connect()
    try:
        if password is not None:
            conn.request("POST", "/login", json.dumps(dict(username=username, password=password)),
                         {"Content-Type": "application/json"})
        else:
            headers = {} if token is None else {"username": username, "Token": token}
            conn.request("GET", "/service/capabilities", headers=headers)
        response = conn.getresponse()
        return response.status, response.read()
    finally:
        conn.close()


def run(args, root):
    cert, key = certificate(root, args.openssl)
    file_tree(root)
    context = ssl.create_default_context(cafile=str(cert))
    password = secrets.token_hex(24)
    with sqlite3.connect(root / "users.db") as db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.executemany("INSERT INTO users VALUES(?,?,?,?)",
                       [(1, "user", password, 0), (2, "admin", password, 1)])
    db.close()
    https, rpc = port(), port()
    while rpc == https:
        rpc = port()
    base = ["--http-port", str(https), "--listen-address", HOST, "--database-path", "users.db"]
    tls = ["--tls-cert-chain", cert, "--tls-private-key", key]
    grpc = ["--grpc-port", str(rpc)]

    def connect():
        return http.client.HTTPSConnection(HOST, https, context=context, timeout=4)

    def login(name="user"):
        status, body = request(connect, username=name, password=password)
        assert status == 200
        return json.loads(body)["Token"]

    def file_reference(token):
        def query(method, path):
            with closing(connect()) as conn:
                conn.request("POST", "/service/file/" + method, json.dumps({"path": str(path)}),
                             {"Content-Type": "application/json", "username": "user", "Token": token})
                reply = conn.getresponse()
                assert reply.status == 200
                return json.loads(reply.read())

        files = root / "files"
        entries = {item["absolutePath"]: item for item in query("listFiles", files)}
        assert len(entries) == 259
        for name, regular in [("empty", False), ("zero", True), ("中文 +%20.txt", True)]:
            path = files / name
            item = entries[path.as_posix()]
            item["regular"] = query("checkFileExists", path)
            assert item["regular"] is regular
            assert item["fileSizeAvailable"] is regular
        (root / "files.json").write_text(json.dumps(entries), encoding="utf-8")

    def claims(token):
        data = token.split(".")[1]
        return json.loads(base64.urlsafe_b64decode(data + "=" * (-len(data) % 4)))

    def reject(binary, extra, expected):
        result = subprocess.run([binary, *base, *extra], cwd=root, timeout=12, capture_output=True)
        assert result.returncode == 1, (extra, result.returncode)
        assert expected in result.stderr, (extra, result.stderr[-160:])
        released(https)

    for invalid, reason in (
        (["--grpc-allow-upload"], b"Invalid command line"),
        (["--resumable-upload", "grpc"], b"require --grpc-port"),
        (["--resumable-upload", "both"], b"require --grpc-port"),
        (grpc, b"requires explicit TLS"), (["--work-mode", "adaptive"], b"--work-mode"), (["--threads", "0"], b"--threads"),
        (["--shutdown-timeout", "0"], b"--shutdown-timeout"), (tls[:2], b"must be paired"),
        ([*tls, "--grpc-port", str(https)], b"separate ports"),
        ([*tls, "--grpc-port", "-1"], b"Invalid listening port"),
        ([*tls, *grpc, "--grpc-listen-address", "invalid"], b"Invalid --grpc-listen-address"),
        (["--tls-cert-chain", cert, "--tls-private-key", cert], b"Server stopped"),
    ):
        reject(args.app, invalid, reason)
    if args.off:
        reject(args.off, tls + grpc, b"NETDISK_ENABLE_GRPC=ON")
    with socket.socket() as busy:
        if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            busy.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        busy.bind((HOST, rpc))
        busy.listen()
        reject(args.app, tls + grpc, b"Unable to start gRPC TLS listener")
    print("PASS invalid options, TLS validation and second-listener rollback")

    def ready(child):
        for _ in range(120):
            if child.poll() is not None:
                raise RuntimeError(child.returncode, child.stderr.read()[-400:], child.stdout.read()[-400:])
            try:
                assert request(connect)[0] == 401
                return
            except (ConnectionError, TimeoutError):
                time.sleep(.05)
        raise TimeoutError("HTTPS was not ready")

    def verify(*actions):
        result = subprocess.run([args.client, str(rpc)], cwd=root,
                                input="".join(f"{action} {token}\n" for action, token in actions),
                                capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stderr[-300:]
        assert result.stdout.splitlines() == ["ok"] * len(actions)

    with process([args.app, *base, *tls, "--threads", "1"], root) as child:
        ready(child)
        released(rpc)
        old = login()
        assert request(connect, old)[0] == 200
    with process([args.app, *base, *tls, *grpc, "--threads", "2"], root) as child:
        ready(child)
        tokens = [login() for _ in range(10)]
        assert len(set(tokens)) == 10
        fields = claims(tokens[0])
        assert fields["sub"] == "user" and fields["exp"] - fields["iat"] == 7200
        assert password not in str(fields)
        assert request(connect, tokens[0], "admin")[0] == 401
        assert request(connect, old)[0] == 401
        verify(("reject", old), ("check", tokens[0]))
        latest = login()
        assert request(connect, tokens[1])[0] == 401
        assert request(connect, tokens[0])[0] == 200
        admin = login("admin")
        verify(("reject", tokens[1]), ("check", latest), ("check", admin))
        file_reference(latest)
        verify(("files", latest), ("files", admin))
        assert not (root / "incoming").exists()
        print("PASS HTTPS/gRPC file metadata, ordinary and admin roles, three batches")
    print("PASS explicit listener, HTTPS login, Bearer, parallel RPCs, roles, restart and cross-protocol LRU")

    incoming = root / "incoming"
    target = incoming / "上传 +%20.bin"
    interrupted = incoming / "interrupted"
    with process([args.app, *base, *tls, *grpc, "--threads", "1"], root) as child:
        ready(child)
        latest, admin = login(), login("admin")
        for token in (latest, admin):
            verify(("upload", token))
            assert target.read_bytes() == (root / "download.bin").read_bytes()
            if token == latest:
                target.rename(incoming / "user.bin")
        compare_downloads(root, connect, latest, admin, verify, uploaded=(incoming / "user.bin", target))
        interrupted.write_bytes(b"old")
        with process([args.client, str(rpc)], root) as upload:
            upload.stdin.write(f"stall-upload {latest}\n")
            upload.stdin.flush()
            assert upload.stdout.readline().strip() == "writing"
            upload.kill()
            upload.wait(timeout=4)
        deadline = time.monotonic() + 5
        while list(incoming.glob("*.upload")) and time.monotonic() < deadline:
            time.sleep(.02)
        assert interrupted.read_bytes() == b"old" and not list(incoming.glob("*.upload"))
        target.unlink()
        verify(("upload", latest))
        assert target.read_bytes() == (root / "download.bin").read_bytes()
    print("PASS default gRPC upload, both roles, abrupt disconnect before half-close, cleanup and recovery")

    for threads, command in [(1, "stop"), (3, "signal")]:
        with process([args.lifecycle], root) as child:
            child.stdin.write(f"{https} {rpc} {threads}\n")
            child.stdin.flush()
            assert child.stdout.readline().strip() == "ready"
            token = login()
            verify(("reject", latest))
            with (process([args.client, str(rpc)], root) as stream,
                  process([args.client, str(rpc)], root) as upload,
                  process([args.client, str(rpc)], root) as download,
                  process([args.client, str(rpc)], root) as archive,
                  socket.create_connection((HOST, https), 3), closing(connect()) as idle,
                  closing(connect()) as stalled, closing(connect()) as active):
                upload.stdin.write(f"stall-upload {token}\n")
                upload.stdin.flush()
                assert upload.stdout.readline().strip() == "writing"
                stream.stdin.write(f"stall {token}\n")
                stream.stdin.flush()
                assert stream.stdout.readline().strip() == "reading"
                download.stdin.write(f"stall-download {token}\n")
                download.stdin.flush()
                assert download.stdout.readline().strip() == "reading"
                archive.stdin.write(f"stall-archive {token}\n")
                archive.stdin.flush()
                assert archive.stdout.readline().strip() == "reading"
                child.stdin.write("mode compact\n")
                child.stdin.flush()
                assert child.stdout.readline().strip() == "busy"
                idle.request("GET", "/service/capabilities", headers={"username": "user", "Token": token})
                assert idle.getresponse().read()
                stalled.connect()
                stalled.sock.sendall(b"POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 512\r\n\r\n{")
                payload = json.dumps({"username": "user", "password": password}).encode()
                active.putrequest("POST", "/login")
                active.putheader("Content-Length", str(len(payload)))
                active.endheaders(payload[:-1])
                with websocket(connect, {"username": "user", "Token": token}, "/websocket") as ws:
                    assert ws.message(False)["currentId"] > 0
                    start = time.monotonic()
                    child.stdin.write(command + "\n")
                    child.stdin.flush()
                    assert ws.receive(8)[:2] == struct.pack(">H", 1001)
                    ws.send(8, struct.pack(">H", 1001))
                    # The close frame proves draining has started. An accepted request can still finish.
                    active.send(payload[-1:])
                    reply = active.getresponse()
                    assert reply.status == 200 and json.loads(reply.read())["loginStatus"] == "success"
                    assert child.wait(timeout=6) == 0
                    assert time.monotonic() - start < 5
                    output, errors = upload.communicate("resume\n", timeout=6)
                    assert upload.returncode == 0 and output.strip() == "ok", errors[-300:]
                    assert interrupted.read_bytes() == b"old" and not list(incoming.glob("*.upload"))
                    output, errors = stream.communicate("resume\n", timeout=6)
                    assert stream.returncode == 0 and output.strip() == "ok", errors[-300:]
                    output, errors = download.communicate("resume\n", timeout=6)
                    assert download.returncode == 0 and output.strip() == "ok", errors[-300:]
                    output, errors = archive.communicate("resume\n", timeout=6)
                    assert archive.returncode == 0 and output.strip() == "ok", errors[-300:]
            released(https)
            released(rpc)
        print("PASS shutdown", threads, command, "idle TLS, active reply, stalled body, gRPC list, download, archive and upload, WSS close 1001, listener release")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("app", "client", "lifecycle"):
        parser.add_argument(name, type=lambda path: Path(path).resolve())
    parser.add_argument("--off", type=lambda path: Path(path).resolve())
    parser.add_argument("--openssl", default="openssl")
    with tempfile.TemporaryDirectory() as work:
        run(parser.parse_args(), Path(work))
