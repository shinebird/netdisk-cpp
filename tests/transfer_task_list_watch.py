"""Task list subscriptions against isolated local TLS servers and previous releases."""
import argparse
from contextlib import closing, contextmanager, ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import secrets
import signal
import sqlite3
import struct
import subprocess
import tarfile
import tempfile
import threading
import time
from unittest.mock import patch

from batch_upload_websocket import websocket
from native_transfer_tasks import Tasks
from server import HOST, process, request
from transfer_socks5 import serving

PATH = "/webSocket/transferTasks/websocket"
SUB = dict(action="subscribe", version=1)


def post(f, login, action, body, expected=200):
    with closing(f.connect()) as conn:
        path = action if action.startswith("/") else "/service/transfer/" + action
        conn.request("POST", path, json.dumps(body), {"Content-Type": "application/json", **login})
        res = conn.getresponse()
        data = res.read()
        assert res.status == expected, (action, res.status)
        return json.loads(data) if data else {}


def frame(ws):
    # Initial snapshots may span multiple Beast frames.
    data = bytearray()
    while True:
        flags, size = struct.unpack("BB", ws.reader.read(2))
        assert size < 128
        if size == 126:
            size, = struct.unpack(">H", ws.reader.read(2))
        elif size == 127:
            size, = struct.unpack(">Q", ws.reader.read(8))
        part = ws.reader.read(size)
        if flags & 15 == 9:
            ws.send(10, part)
            continue
        if flags & 15 == 8:
            raise AssertionError(("unexpected close", part[:2].hex()))
        assert flags & 15 == (0 if data else 1), flags
        data.extend(part)
        if flags & 128:
            return json.loads(data)


class View:
    def __init__(self, read):
        self.read = read
        self.items = {}
        self.sequence = 0
        self.update()

    def update(self):
        value = self.read()
        if value["type"] == "heartbeat":
            assert self.sequence
            return value
        self.sequence += 1
        assert value["sequence"] == str(self.sequence), value
        if self.sequence == 1:
            assert value["type"] == "snapshot" and value["version"] == 1
            self.items = {t["taskId"]: t for t in value["tasks"]}
            assert len(self.items) == len(value["tasks"])
        else:
            assert value["type"] == "delta"
            old = set(self.items)
            for key in value["removed"]:
                del self.items[key]
            for task in value["upsert"]:
                self.items[task["taskId"]] = task
            if old != set(self.items) or "order" in value:
                assert set(value["order"]) == set(self.items)
                self.items = {key: self.items[key] for key in value["order"]}
        return value

    def until(self, ident, state):
        end = time.monotonic() + 15
        while self.items.get(ident, {}).get("state") != state:
            assert time.monotonic() < end, (ident, state)
            self.update()
        return self.items[ident]


@contextmanager
def cli(f, protocol, policy="auto", interrupt=False, visibility=None, search=None):
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    args = f.command("list", "--watch", "--watch-mode", policy, protocol=protocol)
    if visibility:
        args.extend(["--visibility", visibility])
    if search is not None:
        args.extend(["--search", search])
    with subprocess.Popen(args, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, creationflags=flags, text=True, encoding="utf8") as child:
        limit = threading.Timer(50, child.kill)
        limit.start()
        try:
            child.stdin.write(f.secret + "\n")
            child.stdin.close()

            def read():
                line = child.stdout.readline()
                assert line, child.stderr.read()[-400:]
                assert f.secret not in line
                return json.loads(line)

            yield View(read)
            if interrupt:
                child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                assert child.wait(10) == 130
        finally:
            limit.cancel()
            if child.poll() is None:
                child.kill()


def test(f, args, old=False):
    arrived, release = threading.Event(), threading.Event()
    content = os.urandom(1024 * 1024 + 377)
    with io.BytesIO() as stream:
        with tarfile.open(fileobj=stream, mode="w") as tar:
            entry = tarfile.TarInfo("示例.bin")
            entry.size = len(content)
            tar.addfile(entry, io.BytesIO(content))
        body = stream.getvalue()

    class Peer(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body[:377])
                arrived.set()
                release.wait(80)
                self.wfile.write(body[377:])
            except OSError:
                pass

    with closing(sqlite3.connect(f.root / "users.db")) as db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
        if args.limits:
            db.executemany("INSERT INTO users VALUES(?,?,?,1)",
                           [(3 + i, f"viewer{i}", f.secret) for i in range(8)])
        db.commit()
    protocol = "grpc" if args.grpc else "http"
    with process([*f.base, "--task-history", args.history], f.root), serving(ThreadingHTTPServer((HOST, 0), Peer)) as port:
        user = f.login()
        url = f"http://{HOST}:{port}/slow"
        ident = secrets.token_hex(16)
        dest = f.root / "out"
        command = dict(taskId=ident, source=url, destination=str(dest))
        if old:
            f.invoke("list", "--watch", "--watch-mode", "wss", code=1, protocol=protocol)
            with cli(f, protocol, interrupt=args.signals) as view:
                assert not view.items
                post(f, user, "extract", command, 202)
                view.until(ident, "RUNNING")
                post(f, user, "stop", dict(taskId=ident))
                view.until(ident, "STOPPED")
            release.set()
            print("PASS previous server, strict WSS failure and automatic polling")
            return
        status, caps = request(f.connect, user["Token"])
        assert status == 200 and json.loads(caps)["taskListWebSocket"]["version"] == 1
        with websocket(f.connect, user, PATH, absolute=True) as invalid:
            invalid.command(dict(SUB, owner=2), False)
            assert invalid.receive(8)[:2] == struct.pack(">H", 1008)
        print("PASS capabilities and rejection of owner selection")

        def attach(stack, auth=user):
            ws = stack.enter_context(websocket(f.connect, auth, PATH, absolute=True))
            ws.sock.settimeout(16)
            ws.command(SUB, False)
            return ws

        with ExitStack() as stack:
            ws = attach(stack)
            view = View(lambda: frame(ws))
            assert not view.items
            if args.short_token:
                other = stack.enter_context(websocket(f.connect, user,
                                            "/webSocket/downloadAndExtract/websocket", absolute=True))
                assert other.message(False)["currentId"]
                assert ws.receive(8)[:2] == struct.pack(">H", 1001)
                other.sync()
                assert request(f.connect, user["Token"])[0] == 401
                print("PASS login expiry closes list but preserves existing single observation")
                return
            slow = attach(stack)
            delayed = View(lambda: frame(slow))
            assert not delayed.items
            with cli(f, protocol, "wss", args.signals) as live, cli(f, protocol, "poll") as polled:
                assert not live.items and not polled.items
                started = time.monotonic()
                post(f, user, "extract", command, 202)
                assert arrived.wait(10)
                view.until(ident, "RUNNING")
                live.until(ident, "RUNNING")
                print("PASS task discovery latency ms", round((time.monotonic()-started)*1000, 2))
                polled.until(ident, "RUNNING")
                status, result = request(f.connect, username="other", password=f.secret)
                assert status == 200
                other = attach(stack, dict(username="other", Token=json.loads(result)["Token"]))
                assert frame(other)["tasks"] == []
                second, = f.invoke("extract", "--source-stdin", "--directory", f.root / "second",
                                   lines=(url,), protocol=protocol)
                ref = second["taskId"]
                for observer in [view, live, polled]:
                    observer.until(ref, "RUNNING")
                    assert list(observer.items) == [ref, ident]
                f.invoke("stop", "--task", ref, protocol=protocol)
                for observer in [view, live, polled]:
                    observer.until(ref, "STOPPED")
                release.set()
                for observer in [view, live, polled]:
                    observer.until(ident, "SUCCEEDED")
                assert hashlib.sha256((dest / "示例.bin").read_bytes()).digest() == hashlib.sha256(content).digest()
                delayed.until(ident, "SUCCEEDED")
                delayed.until(ref, "STOPPED")
                expected = post(f, user, "list", {})["tasks"]
                assert list(delayed.items.values()) == expected
                resync = attach(stack)
                assert frame(resync)["tasks"] == expected
                assert frame(other) == {"type": "heartbeat"}
                print("PASS mixed control, order, two jobs, slow subscriber, owner isolation, reconnect, SHA-256")
            post(f, user, "/service/session/logout", {})
            assert ws.receive(8)[:2] == struct.pack(">H", 1001)
            print("PASS logout closes subscription")
        if args.browser:
            release.clear()
            try:
                script = Path(__file__).resolve().parents[1] / "frontend/tests/transfer-task-list-watch.mjs"
                subprocess.run(["node", script, f.origin, url, f.root / "browser"], check=True,
                               env={**f.env, "NETDISK_TEST_PASSWORD": f.secret}, timeout=80)
            finally:
                release.set()
        if args.trim:
            login = f.login()
            with ExitStack() as stack:
                history = attach(stack, login)
                observer = View(lambda: frame(history))
                first = next(iter(observer.items))
                samples = []
                for n in range(102):
                    job = dict(taskId=secrets.token_hex(16), source=str(f.root / "missing"),
                               destination=str(f.root / "unused"))
                    clock = time.monotonic()
                    post(f, login, "extract", job, 202)
                    observer.until(job["taskId"], "FAILED")
                    samples.append(1000 * (time.monotonic() - clock))
                assert first not in observer.items and len(observer.items) == 100
                assert list(observer.items.values()) == post(f, login, "list", {})["tasks"]
                print("PASS 102 fast tasks, quota eviction, observed terminal P95 ms", round(sorted(samples)[96], 2))
        if args.limits:
            with ExitStack() as stack:
                login = f.login()
                clients = []
                for n in range(16):
                    client = attach(stack, login)
                    assert frame(client)["type"] == "snapshot"
                    clients.append(client)
                assert attach(stack, login).receive(8)[:2] == struct.pack(">H", 1013)
                for client in clients:
                    client.send(8, struct.pack(">H", 1000))
                    client.receive(8)
                    client.sock.unwrap().close()
            with ExitStack() as stack:
                for _ in range(16):
                    assert frame(attach(stack, login))["type"] == "snapshot"
            print("PASS 16 concurrent subscriptions, per-owner bound and reuse after close")
            with ExitStack() as stack:
                for i in range(8):
                    name = f"viewer{i}"
                    status, result = request(f.connect, username=name, password=f.secret)
                    assert status == 200
                    auth = dict(username=name, Token=json.loads(result)["Token"])
                    for _ in range(16):
                        assert frame(attach(stack, auth))["tasks"] == []
                assert attach(stack, login).receive(8)[:2] == struct.pack(">H", 1013)
            print("PASS global limit of 128 subscriptions across eight accounts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--history", choices=["memory", "sqlite"], default="memory")
    parser.add_argument("--previous", type=Path)
    for flag in ["browser", "signals", "limits", "short-token", "trim"]:
        parser.add_argument("--" + flag, action="store_true")
    args = parser.parse_args()
    for server in [args.exe] + ([args.previous] if args.previous else []):
        with tempfile.TemporaryDirectory(prefix="list-watch-") as root:
            f = Tasks(Path(root), server.resolve(), args.exe.resolve(), args.grpc)
            with patch.dict(os.environ, f.env):
                test(f, args, server != args.exe)
