"""Native control of server-side tasks using independent TLS servers and isolated accounts."""
import argparse
from contextlib import closing, ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import secrets
import select
import signal
import socket
import socketserver
import sqlite3
import ssl
import subprocess
import tarfile
import tempfile
import threading
import time
from unittest.mock import patch

from native_upload import Fixture
from server import HOST, port, process
from transfer_socks5 import SocksServer, serving


class Tasks(Fixture):
    def command(self, op, *args, protocol="http", user="user", origin=None):
        cmd = [self.cli, "task", op, "--server", origin or self.origin, "--username", user,
               "--password-stdin", "--protocol", protocol]
        if protocol == "grpc":
            cmd.extend(["--grpc-port", str(self.rpc)])
        return [*cmd, *args]

    def invoke(self, *args, code=0, lines=(), secret=None, **kwargs):
        cmd = self.command(*args, **kwargs)
        values = [secret or self.secret, *lines]
        proc = subprocess.run(cmd, input="\n".join(values) + "\n", capture_output=True,
                              timeout=75, text=True, encoding="utf-8", cwd=self.root, env=self.env)
        for value in values:
            assert value not in proc.stdout + proc.stderr
        assert proc.returncode == code, (args[0], proc.returncode, proc.stderr[-850:], proc.stdout[-350:])
        return [json.loads(line) for line in proc.stdout.splitlines()]

    def interrupt(self, task_id, protocol):
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        with subprocess.Popen(self.command("watch", "--task", task_id, protocol=protocol),
                              cwd=self.root, env=self.env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=flags) as child:
            child.stdin.write((self.secret + "\n").encode())
            child.stdin.close()
            try:
                initial = True
                for line in child.stderr:
                    if line.startswith(b"{"):
                        report = json.loads(line)
                        assert report["taskId"] == task_id and report["state"] == "RUNNING"
                        if initial:
                            # Interrupt only after the first update following the status query.
                            initial = False
                            continue
                        child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                        assert child.wait(timeout=12) == 130
                        return
                raise AssertionError("No progress before interruption")
            finally:
                if child.poll() is None:
                    child.kill()


def check_mock(f, tls, archive):
    # Controller accepts once and drops the reply. It may have lost the record too.
    calls = []
    mode = "recover"
    login_token = secrets.token_hex(20)
    last = {}

    class Control(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def reply(self, body):
            data = json.dumps(body).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            assert self.path == "/service/capabilities"
            self.reply(dict(version=1, transferTasks=mode != "unsupported", backgroundExtraction=True,
                            taskNaming=dict(version=1, maxCodePoints=64, maxBytes=256, rename=True),
                            taskManagement=dict(version=1, maxItems=2, batchStop=True, historyVisibility=True)))

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.path == "/login":
                self.reply(dict(loginStatus="success", Token=login_token))
                return
            assert self.headers["Token"] == login_token
            calls.append(self.path)
            if mode in ("lost-name", "wrong-name"):
                assert self.path == "/service/transfer/rename" and body["expectedNameVersion"] == 3
                if mode == "wrong-name":
                    self.reply(dict(taskId=body["taskId"], instanceId=secrets.token_hex(16),
                                    displayName=body["displayName"], nameVersion=4,
                                    kind="DOWNLOAD_AND_EXTRACT", state="RUNNING", createdAtMs=1,
                                    progress=dict(currentFile="", currentFileBytes="0", processedFiles=0,
                                                  transferredBytes="0", processedBytes="0")))
                return
            if mode in ("lost-batch", "split", "wrong-batch"):
                if self.path == "/service/transfer/list":
                    self.reply(dict(tasks=[dict(**ref, kind="DOWNLOAD_AND_EXTRACT", state="RUNNING",
                                    createdAtMs=1, startedAtMs=2, progress=dict(currentFile="",
                                    currentFileBytes="0", processedFiles=0, transferredBytes="0",
                                    processedBytes="0")) for ref in refs]))
                    return
                assert self.path == "/service/transfer/manage" and body["action"] == "stop"
                sent.extend(body["tasks"])
                if mode != "lost-batch":
                    result = [dict(**ref, result="STOP_REQUESTED") for ref in body["tasks"]]
                    self.reply(dict(results=result[::-1] if mode == "wrong-batch" else result))
                return
            if self.path == "/service/transfer/extract":
                last.update(body)
                return
            if self.path == "/service/transfer/status":
                assert body == dict(taskId=last["taskId"])
                if mode == "missing":
                    self.send_error(404)
                    return
                state = "RUNNING"
            else:
                assert self.path == "/service/transfer/list"
                if mode == "expired":
                    self.send_error(401)
                    return
                self.reply(dict(tasks=[]))
                return
            self.reply(dict(taskId=last["taskId"] if mode == "recover" else secrets.token_hex(16),
                            kind="DOWNLOAD_AND_EXTRACT", state=state, createdAtMs=1, startedAtMs=2,
                            progress=dict(currentFile="", currentFileBytes="0", processedFiles=0,
                                          transferredBytes="0", processedBytes="0")))

    mock = ThreadingHTTPServer((HOST, 0), Control)
    mock.socket = tls.wrap_socket(mock.socket, server_side=True)
    with serving(mock) as n:
        origin = f"https://{HOST}:{n}"
        for mode, code in (("recover", 0), ("missing", 2), ("mismatch", 2), ("unsupported", 1)):
            calls.clear()
            results = f.invoke("extract", "--source", archive, "--directory", f.destination,
                               origin=origin, code=code)
            assert calls == ([] if mode == "unsupported" else [
                "/service/transfer/extract", "/service/transfer/status"]), calls
            if not code:
                assert results[0]["taskId"] == last["taskId"] and results[0]["state"] == "RUNNING"
        mode = "expired"
        f.invoke("list", origin=origin, code=1)
        assert calls == ["/service/transfer/list"]
        refs = [dict(taskId=secrets.token_hex(16), instanceId=secrets.token_hex(16)) for _ in range(5)]
        for mode in ("lost-batch", "wrong-batch", "split"):
            calls.clear()
            sent = []
            rows = f.invoke("manage", "--all", "--yes", "--action", "stop", origin=origin,
                            code=0 if mode == "split" else 2)
            count = 3 if mode == "split" else 1
            assert calls == ["/service/transfer/list"] + ["/service/transfer/manage"] * count
            assert sent == refs[:2 * count] and len(rows) == (5 if mode == "split" else 0)
        for mode in ("lost-name", "wrong-name"):
            calls.clear()
            f.invoke("rename", "--task", secrets.token_hex(16), "--instance", secrets.token_hex(16),
                     "--name", "test", "--name-version", "3", origin=origin, code=2)
            assert calls == ["/service/transfer/rename"]
        print("PASS rename is not replayed after lost or mismatched replies")
        print("PASS fixed selection, split requests and no replay after lost or mismatched batch replies")
    print("PASS lost start reply, one lookup, missing or mismatched ID, old server and expired login")


def run(f, args):
    root = f.root
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    cert, key = root / "grpc-test-cert.pem", root / "grpc-test-key.pem"
    tls.load_cert_chain(cert, key)
    source = root / "目录 + 示例"
    (source / "empty").mkdir(parents=True)
    (source / "zero").touch()
    leaf = source / "文 件.bin"
    leaf.write_bytes(os.urandom(1024 * 1024 + 377))
    sha = hashlib.sha256(leaf.read_bytes()).digest()
    archive = root / "input.tar"
    with tarfile.open(archive, "w") as out:
        out.add(source, arcname="tree")
    data = archive.read_bytes()
    check_mock(f, tls, archive)

    def verify(folder):
        assert (folder / "empty").is_dir() and (folder / "zero").read_bytes() == b""
        assert hashlib.sha256((folder / leaf.name).read_bytes()).digest() == sha

    release = threading.Event()
    arrived = threading.Event()
    uploads = []
    capability_status = 404
    probes = []
    upload_status = 200

    class Origin(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            if self.path == "/service/capabilities":
                probes.append(self.path)
                self.send_error(capability_status)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            try:
                self.wfile.write(data[:377])
                if self.path.startswith("/slow"):
                    arrived.set()
                    release.wait(180)
                self.wfile.write(data[377:])
            except OSError:
                pass

        def do_POST(self):
            if self.path == "/login":
                self.rfile.read(int(self.headers["Content-Length"]))
                body = b'{"loginStatus":"success","Token":"test-only"}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            assert self.path == "/service/file/batchUploadFiles" and self.headers["Token"] == "test-only"
            assert "remoteId" not in self.headers
            buf = bytearray()
            while n := int(self.rfile.readline().strip(), 16):
                buf.extend(self.rfile.read(n))
                assert self.rfile.read(2) == b"\r\n"
            assert self.rfile.readline() == b"\r\n"
            with tarfile.open(fileobj=io.BytesIO(buf)) as reader:
                assert hashlib.sha256(reader.extractfile(leaf.name).read()).digest() == sha
            uploads.append(len(buf))
            if len(uploads) != 2:  # Lose the second reply only.
                self.send_response(upload_status)
                self.send_header("Content-Length", "0")
                self.end_headers()

    class Tunnel(socketserver.StreamRequestHandler):
        def handle(self):
            assert self.rfile.readline().split()[:2] == [b"CONNECT", f"{HOST}:{https}".encode()]
            while self.rfile.readline() not in (b"", b"\r\n"):
                pass
            with socket.create_connection((HOST, https), timeout=8) as dest:
                self.wfile.write(b"HTTP/1.1 200 OK\r\n\r\n")
                self.server.count += 1
                try:
                    while True:
                        ready, _, _ = select.select([dest, self.connection], [], [], 10)
                        if not ready:
                            return
                        for stream in ready:
                            chunk = stream.recv(32768)
                            if not chunk:
                                return
                            (self.connection if stream is dest else dest).sendall(chunk)
                except OSError:
                    pass

    peer_root = root / "receiver"
    peer_root.mkdir()
    other = secrets.token_hex(14)
    with closing(sqlite3.connect(root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (other,))
    with closing(sqlite3.connect(peer_root / "users.db")) as db, db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'receiver',?,0)", (other,))
    reverse = "grpc" if args.grpc else "http"
    with ExitStack() as stack:
        raw = stack.enter_context(serving(ThreadingHTTPServer((HOST, 0), Origin)))
        server = ThreadingHTTPServer((HOST, 0), Origin)
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        https = stack.enter_context(serving(server))
        secure = f"https://{HOST}:{https}"
        slow = secure + "/slow?key=" + secrets.token_hex(20)
        stack.callback(release.set)
        stack.enter_context(process(f.base, root))
        f.login()
        target = port()
        peer = f"https://{HOST}:{target}"
        stack.enter_context(process([f.base[0], "--http-port", str(target), "--listen-address", HOST,
                                     "--database-path", "users.db", "--tls-cert-chain", cert,
                                     "--tls-private-key", key, "--threads", "2"], peer_root))
        f.invoke("list", origin=peer, user="receiver", secret=other)
        assert f.invoke("list") == []
        f.invoke("status", "--task", "ABC", code=1)
        f.invoke("list", secret=secrets.token_hex(16), code=1)
        if not args.grpc:
            f.invoke("list", protocol="grpc", code=1)
        for protocol in (["http", "grpc"] if args.grpc else ["http"]):
            alt = "http" if protocol == "grpc" else reverse
            dest = root / ("local-" + protocol)
            job, = f.invoke("extract", "--source", archive, "--directory", dest,
                            "--name", "示例", protocol=protocol)
            assert job["displayName"] == "示例" and job["nameVersion"] == 1
            assert job["state"] == "QUEUED"
            ref = ["--task", job["taskId"]]
            final, = f.invoke("watch", *ref, protocol=alt)
            assert final["state"] == "SUCCEEDED" and final["progress"]["processedFiles"] == 2
            assert f.invoke("status", *ref, protocol=protocol) == [final]
            assert f.invoke("list", protocol=alt)[0] == final
            assert f.invoke("stop", *ref, protocol=alt) == [final]
            for action in ["status", "stop"]:
                f.invoke(action, *ref, user="other", secret=other, protocol=alt, code=1)
            assert not f.invoke("list", user="other", secret=other, protocol=protocol)
            verify(dest / "tree")
            missing, = f.invoke("extract", "--source", root / "missing", "--directory", dest,
                                "--wait", protocol=protocol, code=1)
            assert missing["state"] == "FAILED" and missing["errorCode"] == "EXTRACTION_FAILED"
            print("PASS detached extraction, cross-protocol watch, terminal stop, ownership", protocol)

        def upload(destination, *extra, protocol="http", origin=peer, file=source, code=0,
                   lines=(other,), method="tar"):
            return f.invoke("upload", "--peer", origin, "--peer-username", "receiver",
                            "--directory", destination, "--source", file, "--method", method,
                            "--wait", *extra, protocol=protocol, lines=lines, code=code)

        upload(root / "invalid", "--level", "55", code=1)
        upload(root / "wrong", lines=(secrets.token_hex(16),), code=1)
        for method, protocol in (("zip", "http"), ("zstd", reverse)):
            dest = root / method
            job, = upload(dest, "--source", leaf, "--name", "归档", protocol=protocol, method=method)
            assert job["displayName"] == "归档" and job["nameVersion"] == 1
            assert job["state"] == "SUCCEEDED" and job["progress"]["processedFiles"] == 3
            verify(dest / source.name)
            assert (dest / leaf.name).read_bytes() == leaf.read_bytes()
            assert int(job["progress"]["processedBytes"]) == 2 * leaf.stat().st_size
        print("PASS two servers, two identities, peer rejection, ZIP, Zstd, multi-source and hashes")
        if args.profiles:
            with closing(f.connect()) as conn:
                conn.request("GET", "/service/capabilities", headers=f.login())
                profiles = json.load(conn.getresponse())["download"]
            assert len(profiles) == 23
            for i, p in enumerate(profiles):
                dest = root / f"profile-{i}"
                opts = ["--level", str(p["defaultLevel"])]
                if p["codec"]:
                    opts.extend(["--codec", p["codec"]])
                job, = upload(dest, *opts, file=leaf, method=p["method"],
                              protocol=reverse if i % 2 else "http")
                assert job["state"] == "SUCCEEDED", p
                assert hashlib.sha256((dest / leaf.name).read_bytes()).digest() == sha
            print("PASS", len(profiles), "advertised profiles and individual SHA-256 checks")

        socks_password = secrets.token_hex(14)
        remote = (HOST, target)
        socks = SocksServer({remote: remote}, (b"guest", socks_password.encode()))
        number = stack.enter_context(serving(socks))
        proxy = ["--proxy-type", "socks5", "--proxy-host", HOST, "--proxy-port", str(number),
                 "--proxy-username", "guest"]
        upload(root / "denied", *proxy, code=1, lines=(other, "invalid-credentials"))
        assert not socks.targets
        job, = upload(root / "socks", *proxy, lines=(other, socks_password), protocol=reverse)
        assert job["state"] == "SUCCEEDED"
        verify(root / "socks" / source.name)
        assert len(socks.targets) >= 5 and set(socks.targets) == {remote}
        print("PASS authenticated SOCKS5 login, capabilities, receipts and transfer")

        job, = upload(root / "legacy", origin=secure, file=leaf)
        assert job["state"] == "SUCCEEDED"
        job, = upload(root / "lost", origin=secure, file=leaf, protocol=reverse, code=2)
        assert job["state"] == "UNCERTAIN" and job["errorCode"] == "RECEIPT_UNKNOWN"
        assert len(uploads) == 2
        upload(root / "unsupported", origin=secure, file=leaf, method="7z", code=1)
        assert len(uploads) == 2
        print("PASS legacy tar, unsupported format and lost final reply without retransmission")

        # The Java receiver denies the unknown capability route even after login.
        capability_status = 401
        probes.clear()
        upload(root / "blocked", origin=secure, file=leaf, code=1)
        assert len(probes) == 1 and len(uploads) == 2
        probes.clear()
        java = ["--https-mode", "java"]
        upload(root / "bad-format", *java, origin=secure, file=leaf, method="7z", code=1)
        job, = upload(root / "java", *java, origin=secure, file=leaf)
        assert job["state"] == "SUCCEEDED" and "verifiedHttpsUpload" not in job
        socks.routes[HOST, https] = HOST, https
        start = len(socks.targets)
        job, = upload(root / "java-socks", *java, *proxy, origin=secure, file=leaf,
                      protocol=reverse, lines=(other, socks_password))
        assert job["state"] == "SUCCEEDED" and socks.targets[start:] == [(HOST, https)] * 2
        upload_status = 403
        job, = upload(root / "java-denied", *java, origin=secure, file=leaf, code=1)
        assert job["state"] == "FAILED" and job["errorCode"] == "PEER_REJECTED"
        assert not probes and len(uploads) == 5
        print("PASS Java direct and SOCKS5, no capability probe, legacy 401 and upload 403 preserved")

        tunnel = socketserver.ThreadingTCPServer((HOST, 0), Tunnel)
        tunnel.count = 0
        proxy_port = stack.enter_context(serving(tunnel))
        connect = ["--proxy-type", "http", "--proxy-host", HOST, "--proxy-port", str(proxy_port)]
        for url, extra, protocol in [(f"http://{HOST}:{raw}/raw", [], "http"),
                                     (secure + "/secure", connect, reverse)]:
            dest = root / url.rsplit("/", 1)[1]
            job, = f.invoke("extract", "--source-stdin", "--directory", dest, "--wait", *extra,
                            lines=(url + "?key=" + secrets.token_hex(20),), protocol=protocol)
            assert int(job["progress"]["transferredBytes"]) == len(data)
            verify(dest / "tree")
        assert tunnel.count == 1
        print("PASS HTTP and HTTPS direct archives, CONNECT, private URL via stdin")

        def stall(name, protocol="http", code=0):
            return f.invoke("extract", "--directory", root / name, "--source-stdin",
                            lines=(slow,), protocol=protocol, code=code)

        job, = stall("watch")
        ref = ["--task", job["taskId"]]
        assert arrived.wait(10)
        if args.signals:
            f.interrupt(job["taskId"], reverse)
            print("PASS interrupt only detaches the local watcher")
        assert f.invoke("status", *ref)[0]["state"] == "RUNNING"
        f.invoke("stop", *ref, protocol=reverse)
        assert f.invoke("watch", *ref, code=1)[0]["state"] == "STOPPED"
        print("PASS explicit stop terminates remote execution")

        if args.browser:
            first, = stall("from-cli", reverse)
            script = Path(__file__).resolve().parents[1] / "frontend/tests/native-transfer-tasks.mjs"
            proc = subprocess.run(["node", script, f.origin, first["taskId"], root / "from-page"],
                                  env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_TEST_URL": slow},
                                  stdout=subprocess.PIPE, check=True, timeout=90, text=True)
            second = proc.stdout.strip().splitlines()[-1]
            assert f.invoke("status", "--task", first["taskId"])[0]["state"] == "STOPPED"
            assert f.invoke("status", "--task", second, protocol=reverse)[0]["state"] == "RUNNING"
            f.invoke("stop", "--task", second, protocol=reverse)
            assert f.invoke("watch", "--task", second, code=1)[0]["state"] == "STOPPED"
            print("PASS Edge stops CLI task, CLI reads and stops browser task")

        ids = [stall(f"slow{i}", reverse)[0]["taskId"] for i in range(6)]
        stall("busy", reverse, code=1)
        states = {t["taskId"]: t["state"] for t in f.invoke("list") if t["taskId"] in ids}
        assert sorted(states.values()) == ["QUEUED"] * 4 + ["RUNNING"] * 2, states
        for task_id in reversed(ids):
            f.invoke("stop", "--task", task_id)
        result = [t for t in f.invoke("list", protocol=reverse) if t["taskId"] in ids]
        assert len(result) == 6 and all(t["state"] == "STOPPED" for t in result)
        print("PASS bounded queue, overload, release and cross-protocol cancellation")

    with process(f.base, root):
        f.login()
        assert not f.invoke("list", protocol=reverse)
        f.invoke("status", *ref, code=1)
    print("PASS server restart does not restore task records")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--profiles", action="store_true")
    parser.add_argument("--signals", action="store_true", help="test SIGINT or Windows Ctrl+Break")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="task-cli-") as folder:
        exe = args.exe.resolve()
        fixture = Tasks(Path(folder), exe, exe, args.grpc)
        with patch.dict(os.environ, fixture.env):
            run(fixture, args)
