"""Exercise native task watch against a controlled loopback TLS/WebSocket endpoint."""
import argparse
import base64
from contextlib import closing, contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import ssl
import struct
import subprocess
import tempfile
import threading
from unittest.mock import patch

from native_transfer_tasks import Tasks
from server import HOST, process
from transfer_socks5 import serving


def run(f):
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(f.root / "grpc-test-cert.pem", f.root / "grpc-test-key.pem")
    token = secrets.token_hex(24)
    ident = secrets.token_hex(16)
    mode = ""
    calls, errors = [], []
    closed = threading.Event()

    def snapshot(state="RUNNING", total=0):
        row = dict(taskId=ident, kind="DOWNLOAD_AND_EXTRACT", state=state, createdAtMs=123,
                   startedAtMs=124, progress=dict(currentFile="测试.txt", currentFileBytes="0",
                   transferredBytes=str(total), processedBytes="0", processedFiles=0))
        if state == "QUEUED":
            del row["startedAtMs"]
        elif state != "RUNNING":
            row["finishedAtMs"] = 130
        return row

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def reply(self, body, status=200):
            raw = json.dumps(body).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(raw)

        def check(self):
            assert self.headers["Token"] == token and self.headers["username"] == "user"

        def do_POST(self):
            nonlocal ident
            data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.path == "/login":
                self.reply(dict(loginStatus="success", Token=token))
                return
            self.check()
            if self.path == "/service/transfer/list":
                assert mode == "list-gap" and data == {}
                calls.append("list")
                self.reply(dict(tasks=[]))
                return
            if self.path == "/service/transfer/extract":
                calls.append("start")
                ident = data["taskId"]
                self.reply(snapshot("QUEUED"), 202)
                return
            assert self.path == "/service/transfer/status" and data == dict(taskId=ident)
            calls.append("status")
            n = calls.count("status")
            if mode == "revoked" and n > 1:
                self.reply({}, 401)
                return
            if mode == "busy" and n == 2:
                self.reply({}, 503)
                return
            final = (mode in ("poll", "blocked", "lost-final", "busy", "silent") and n >= 2 or
                     mode == "repeat" and n >= 6 or mode == "finished")
            self.reply(snapshot("SUCCEEDED", 9) if final else snapshot(total=3 if "subscribe" in calls else 0))

        def receive(self, opcode):
            head, length = struct.unpack("BB", self.rfile.read(2))
            assert head == 128 + opcode and 128 <= length < 254
            mask = self.rfile.read(4)
            data = self.rfile.read(length - 128)
            return bytes(b ^ mask[i % 4] for i, b in enumerate(data))

        def send(self, data, opcode=1):
            if not isinstance(data, bytes):
                data = json.dumps(data).encode()
            size = len(data)
            prefix = bytes([size]) if size < 126 else b"\x7e" + struct.pack(">H", size)
            self.wfile.write(bytes([128 + opcode]) + prefix + data)

        def do_GET(self):
            self.check()
            if self.path == "/service/capabilities":
                self.reply(dict(version=1, transferTasks=True, backgroundExtraction=True,
                                taskListWebSocket=dict(version=1, sampleIntervalMs=500)))
                return
            path = "transferTasks" if mode == "list-gap" else "downloadAndExtract"
            assert self.path == f"/webSocket/{path}/websocket"
            calls.append("upgrade")
            if mode in ("blocked", "denied"):
                self.reply({}, 404 if mode == "blocked" else 403)
                return
            self.connection.settimeout(6)
            self.close_connection = True
            assert self.headers["Upgrade"].lower() == "websocket"
            key = self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
            self.send_response(101)
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            self.send_header("Sec-WebSocket-Accept", base64.b64encode(hashlib.sha1(key.encode()).digest()).decode())
            self.end_headers()
            if mode == "list-gap":
                assert json.loads(self.receive(1)) == dict(action="subscribe", version=1)
                calls.append("subscribe")
                self.send(dict(type="snapshot", version=1, sequence="1", tasks=[]))
                if calls.count("subscribe") == 1:
                    self.send(dict(type="delta", sequence="3", upsert=[], removed=[]))
                else:
                    self.send(dict(type="delta", sequence="2", upsert=[], removed=[ident]))
                return
            self.send(dict(currentId=7))
            assert json.loads(self.receive(1)) == dict(taskId=ident)
            calls.append("subscribe")
            if mode == "silent":
                self.connection.settimeout(15)
                assert not self.rfile.read(1)
                return
            if mode in ("repeat", "busy"):
                return
            if mode == "wrong-id":
                self.send(dict(snapshot(), taskId=secrets.token_hex(16)))
                return
            if mode == "malformed":
                self.send(b"{")
                return
            if mode == "other-task":
                self.send(dict(snapshot(), createdAtMs=150))
                return
            if mode == "missing":
                self.send(dict(taskId=ident, errorCode="NOT_FOUND"))
                return
            self.send(snapshot(total=3))
            if mode in ("revoked", "lost-final") or mode == "lost" and calls.count("subscribe") == 1:
                return
            if mode == "regress":
                self.send(snapshot(total=1))
                return
            self.send(snapshot("SUCCEEDED", 9))
            frame = self.receive(8)
            assert frame[:2] == struct.pack(">H", 1000)
            self.send(frame, 8)
            closed.set()

    class Server(ThreadingHTTPServer):
        def handle_error(self, request, address):
            import traceback
            errors.append(traceback.format_exc())

    peer = Server((HOST, 0), Peer)
    peer.socket = tls.wrap_socket(peer.socket, server_side=True)
    with serving(peer) as number:
        origin = f"https://{HOST}:{number}"

        def invoke(scenario, policy=None, start=False, code=0):
            nonlocal mode
            calls.clear()
            closed.clear()
            mode = scenario
            action = "extract" if start else "watch"
            args = ["--source", f.root / "test.tar", "--directory", f.destination, "--wait"] if start else [
                "--task", ident]
            if policy:
                args.extend(["--watch-mode", policy])
            result = subprocess.run(f.command(action, *args, origin=origin), cwd=f.root, env=f.env,
                                    text=True, encoding="utf8", capture_output=True, timeout=30,
                                    input=f.secret + "\n")
            assert f.secret not in result.stderr + result.stdout and token not in result.stderr + result.stdout
            assert result.returncode == code, (mode, result.returncode, calls, result.stderr[-500:])
            assert not errors, errors
            if code:
                assert not result.stdout and ident in result.stderr, result.stderr
                return
            row = json.loads(result.stdout)
            assert row["state"] == "SUCCEEDED" and row["taskId"] == ident
            lines = [json.loads(s) for s in result.stderr.splitlines() if s.startswith("{")]
            reports = [s for s in lines if "bytesPerSecond" in s]
            assert reports[0]["bytesPerSecond"] == 0 and reports[-1]["state"] == "SUCCEEDED"
            assert all(s["taskId"] == ident for s in reports)
            if mode == "lost":
                assert reports[2]["bytesPerSecond"] == 0
            if mode in ("normal", "lost"):
                assert closed.wait(3), errors

        mode = "list-gap"
        result = subprocess.run(f.command("list", "--watch", "--watch-mode", "wss", origin=origin),
                                cwd=f.root, env=f.env, text=True, encoding="utf8", capture_output=True,
                                timeout=20, input=f.secret + "\n")
        assert not errors, errors
        assert result.returncode == 1 and calls == ["upgrade", "subscribe", "list", "upgrade", "subscribe"], calls
        assert [json.loads(row) for row in result.stdout.splitlines()] == [
            dict(type="snapshot", version=1, sequence="1", tasks=[])] * 3
        assert f.secret not in result.stderr and token not in result.stderr
        print("PASS sequence gap, control resync, fresh snapshot and rejection of invalid removal")

        invoke("normal")
        assert calls == ["status", "upgrade", "subscribe"], calls
        invoke("normal", "wss", start=True)
        assert calls == ["start", "upgrade", "subscribe"], calls
        invoke("finished")
        assert calls == ["status"]
        invoke("poll", "poll")
        assert calls == ["status"] * 2
        print("PASS one WSS subscription, normal close, terminal shortcut and forced polling")
        invoke("blocked")
        assert calls == ["status", "upgrade", "status"]
        invoke("blocked", "wss", code=1)
        assert calls == ["status", "upgrade"]
        invoke("denied", code=1)
        assert calls == ["status", "upgrade"]
        print("PASS blocked upgrade, forced WSS and no downgrade on access denial")
        for scenario in ("malformed", "wrong-id", "other-task", "missing", "regress"):
            invoke(scenario, code=1)
            assert calls == ["status", "upgrade", "subscribe"], calls
        print("PASS malformed JSON, changed ID, reused ID, missing task and decreasing progress")
        invoke("lost", start=True)
        assert calls == ["start", "upgrade", "subscribe", "status", "upgrade", "subscribe"], calls
        invoke("lost-final")
        assert calls == ["status", "upgrade", "subscribe", "status"], calls
        invoke("revoked", code=1)
        assert calls == ["status", "upgrade", "subscribe", "status"], calls
        print("PASS one start, WSS reconnection, recovery of a lost terminal frame and revoked login")
        invoke("repeat")
        assert calls.count("upgrade") == calls.count("subscribe") == 4 and calls.count("status") == 6, calls
        invoke("repeat", "wss", code=1)
        assert calls.count("upgrade") == 4 and calls.count("status") == 5, calls
        print("PASS bounded retries then polling, strict WSS does not poll")
        invoke("busy")
        assert calls == ["status", "upgrade", "subscribe", "status", "status"], calls
        invoke("silent", "wss")
        assert calls == ["status", "upgrade", "subscribe", "status"], calls
        print("PASS temporary control error and silent WSS peer, terminal state recovered")
        for args in (["watch", "--task", ident, "--watch-mode", "bad"],
                     ["extract", "--source", "test", "--directory", f.destination, "--watch-mode", "auto"]):
            result = subprocess.run(f.command(*args, origin=origin), text=True, capture_output=True,
                                    cwd=f.root, env=f.env, input="", timeout=5)
            assert result.returncode == 1 and "watch-mode" in result.stderr
        print("PASS invalid options rejected before login")


@contextmanager
def observing(f, task_id, protocol, previous):
    cmd = f.command("watch", "--task", task_id, protocol=protocol)
    if not previous:
        cmd.extend(["--watch-mode", "wss", "--tls-ca-file", f.root / "grpc-test-cert.pem"])
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf8") as child:
        limit = threading.Timer(25, child.kill)
        limit.start()
        try:
            child.stdin.write(f.secret + "\n")
            child.stdin.close()
            count = 0
            for line in child.stderr:
                if line.startswith("{"):
                    report = json.loads(line)
                    assert report["taskId"] == task_id and report["state"] == "RUNNING"
                    count += 1
                    if count == 2:
                        break
            assert count == 2, (protocol, count, child.poll())
            yield child
        finally:
            limit.cancel()
            if child.poll() is None:
                child.kill()


def live(f, protocol, previous=False, revoke=False):
    arrived, release = threading.Event(), threading.Event()

    class Origin(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", "65536")
            self.end_headers()
            self.wfile.write(bytes(377))
            arrived.set()
            release.wait(60)

    with process(f.base, f.root), serving(ThreadingHTTPServer((HOST, 0), Origin)) as port:
        try:
            f.login()
            task, = f.invoke("extract", "--directory", f.destination, "--source-stdin",
                             lines=(f"http://{HOST}:{port}/slow",))
            task_id = task["taskId"]
            assert arrived.wait(10)
            if revoke:
                with observing(f, task_id, protocol, previous) as child:
                    with closing(f.connect()) as conn:
                        headers = {**f.login(), "Content-Type": "application/json", "Origin": f.origin}
                        conn.request("POST", "/service/session/logout",
                                     json.dumps(dict(scope="ALL", password=f.secret)), headers)
                        response = conn.getresponse()
                        assert response.status == 200 and json.loads(response.read())["revokedSessions"] >= 2
                    assert child.wait(12) == 1 and not child.stdout.read()
                    message = child.stderr.read()
                    assert task_id in message and f.secret not in message
                assert f.invoke("status", "--task", task_id)[0]["state"] == "RUNNING"
                print("PASS logout interrupts active watch and preserves execution", protocol)
            with observing(f, task_id, protocol, previous) as child:
                f.invoke("stop", "--task", task_id)
                assert child.wait(12) == 1
                result = json.loads(child.stdout.read())
                assert result["taskId"] == task_id and result["state"] == "STOPPED"
                assert f.secret not in child.stderr.read()
            print("PASS stop while observing", protocol, "previous CLI" if previous else "WSS")
        finally:
            release.set()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path, help="previous netdisk executable for two-way checks")
    args = parser.parse_args()
    exe = args.exe.resolve()
    protocol = "grpc" if args.grpc else "http"
    with tempfile.TemporaryDirectory(prefix="watch-") as root:
        fixture = Tasks(Path(root), exe, exe, args.grpc)
        with patch.dict(os.environ, fixture.env):
            live(fixture, protocol, revoke=True)
            run(fixture)
    if args.previous:
        old = args.previous.resolve()
        for server, cli in [(old, exe), (exe, old)]:
            with tempfile.TemporaryDirectory(prefix="watch-version-") as root:
                fixture = Tasks(Path(root), server, cli, args.grpc)
                with patch.dict(os.environ, fixture.env):
                    live(fixture, protocol, previous=cli == old)
        print("PASS previous server with new CLI and previous CLI with new server")
