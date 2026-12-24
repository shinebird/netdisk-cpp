"""Administrator-only runtime status over loopback HTTPS, gRPC and WSS."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, ExitStack
import json
import os
from pathlib import Path
import signal
import socket
import socketserver
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time

from native_upload import Fixture
from outbound_network import Connect
from resumable_upload import protocol
from server import HOST, process, request
from transfer_socks5 import SocksServer, serving
from transfer_task_list_watch import PATH, frame, post, websocket

COMMAND = dict(action="subscribeServerStatus", version=1)
POOLS = {"general", "login", "archive", "extraction", "upload"}
LIMITS = ["--max-sending-transfers", "3", "--max-receiving-transfers", "2",
          "--max-user-transfers", "1", "--max-send-rate", "1MiB/s",
          "--max-user-receive-rate", "256K"]


def admin(f):
    code, body = request(f.connect, username="admin", password=f.secret)
    assert code == 200
    return dict(username="admin", Token=json.loads(body)["Token"])


def check(s, instance=None):
    assert set(s) == {"version", "instance", "sequence", "uptimeMs", "work", "transfer"}
    assert s["version"] == 1 and len(s["instance"]) == 32 and int(s["instance"], 16) > 0
    assert instance is None or s["instance"] == instance
    assert s["uptimeMs"].isdigit() and s["sequence"].isdigit() and int(s["sequence"]) > 0
    w, t = s["work"], s["transfer"]
    assert set(w) == POOLS | {"mode", "cpuBusy", "cooldownSeconds", "modeChanges", "targetChanges",
                              "sharedTasks", "transfers", "reason", "provisionFailures"}
    assert w["cpuBusy"] is None or 0 <= w["cpuBusy"] <= 10000
    assert w["mode"] in ("compact", "shared", "auto", "dedicated")
    assert w["reason"] in ("startup", "manual", "high-load", "low-load")
    for name in POOLS:
        p = w[name]
        assert set(p) == {"threads", "target", "running", "queued", "waiting", "peakRunning",
                          "peakQueued", "peakWaiting", "dispatched", "submitted", "completed",
                          "cancelled", "failed", "rejected", "totalWaitNs", "averageWaitNs", "maxWaitNs"}
        assert int(p["averageWaitNs"]) <= int(p["maxWaitNs"])
        assert int(p["averageWaitNs"]) == int(p["totalWaitNs"]) // max(1, int(p["dispatched"]))
    assert set(t) == {"sending", "receiving", "maxSending", "maxReceiving", "maxUserTransfers",
                      "maxSendRate", "maxReceiveRate", "maxUserSendRate", "maxUserReceiveRate",
                      "rejectedSend", "rejectedReceive", "rejectedUser"}
    assert (t["maxSending"], t["maxReceiving"], t["maxUserTransfers"]) == (3, 2, 1)
    assert (t["maxSendRate"], t["maxUserReceiveRate"]) == ("1048576", "262144")
    return s


def query(conn, headers, code=200):
    conn.request("GET", "/service/server/status", headers=headers)
    reply = conn.getresponse()
    data = reply.read()
    assert reply.status == code, (reply.status, code, data[:120])
    if code == 200:
        assert "no-store" in reply.getheader("Cache-Control")
        return check(json.loads(data))
    assert b"cpuBusy" not in data


def get(f, auth):
    with closing(f.connect()) as conn:
        return query(conn, auth)


def api(f, auth, user, grpc_enabled):
    for headers, expected in ((auth, True), (user, False)):
        code, raw = request(f.connect, headers["Token"], headers["username"])
        assert code == 200 and json.loads(raw)["serverStatus"] is expected
    with closing(f.connect()) as conn:
        first = query(conn, auth)
        query(conn, user, 403)
        query(conn, {}, 401)
        query(conn, dict(auth, username="user"), 401)
    if grpc_enabled:
        import grpc
        client = protocol(f.root)
        for headers, expected in ((auth, True), (user, False)):
            with client(f.rpc, Path(f.env["SSL_CERT_FILE"]), headers["Token"]) as rpc:
                assert rpc("GetCapabilities", {}).server_status == expected
                if expected:
                    current = rpc("GetServerStatus", {})
                    assert current.instance == first["instance"] and current.sequence > int(first["sequence"])
                    assert current.version == 1 and current.work.mode == first["work"]["mode"]
                    assert current.transfer.max_send_rate == 1048576
                else:
                    rpc("GetServerStatus", {}, grpc.StatusCode.PERMISSION_DENIED)
        with client(f.rpc, Path(f.env["SSL_CERT_FILE"]), "invalid") as rpc:
            rpc("GetServerStatus", {}, grpc.StatusCode.UNAUTHENTICATED)
    print("PASS role, capabilities, authentication, cache and status schema")
    return first["instance"]


def watch(f, user, instance):
    owner = admin(f)
    for login, data in ((user, COMMAND), (owner, dict(COMMAND, owner=1)), (owner, dict(COMMAND, version=2))):
        with websocket(f.connect, login, PATH, absolute=True) as ws:
            ws.command(data, False)
            assert ws.receive(8)[:2] == struct.pack(">H", 1008)

    def sample(ws):
        data = frame(ws)
        assert data["type"] == "serverStatus" and data["version"] == 1
        assert data["sequence"] == data["status"]["sequence"]
        return check(data["status"], instance)

    with websocket(f.connect, owner, PATH, absolute=True) as first:
        first.command(COMMAND, False)
        initial = sample(first)
        with websocket(f.connect, owner, PATH, absolute=True) as second:
            second.command(COMMAND, False)
            assert sample(second) == initial
            later = sample(first)
            assert int(later["sequence"]) > int(initial["sequence"])
            assert int(later["uptimeMs"]) - int(initial["uptimeMs"]) >= 2000
            assert sample(second) == later
        # Keep three peers open while the first subscriber remains active.
        with ExitStack() as stack:
            for _ in range(3):
                peer = stack.enter_context(websocket(f.connect, owner, PATH, absolute=True))
                peer.command(COMMAND, False)
                sample(peer)
            with websocket(f.connect, owner, PATH, absolute=True) as excess:
                excess.command(COMMAND, False)
                assert excess.receive(8)[:2] == struct.pack(">H", 1013)
            assert get(f, owner)["instance"] == instance
        post(f, owner, "/service/session/logout", {})
        assert first.receive(8)[:2] == struct.pack(">H", 1001)
    with closing(f.connect()) as conn:
        query(conn, owner, 401)
    print("PASS shared full snapshots, invalid subscriptions, logout and revocation")


def command(f, mode, *args, count=1, user="admin", human=False):
    cmd = [f.cli, "status", "--server", f.origin, "--username", user, "--password-stdin",
           "--tls-ca-file", f.env["SSL_CERT_FILE"], "--protocol", mode, *args]
    if mode == "grpc":
        cmd.extend(["--grpc-port", str(f.rpc)])
    if not human:
        cmd.append("--json")
    r = subprocess.run(cmd, input=f.secret + "\n", cwd=f.root, text=True, encoding="utf-8",
                       errors="replace", capture_output=True, timeout=35)
    assert f.secret not in r.stdout + r.stderr and "Token" not in r.stdout
    if not count:
        assert r.returncode and not r.stdout and r.stderr, (r.returncode, r.stderr)
        return
    assert not r.returncode, (r.returncode, r.stderr)
    if human:
        assert "Sending" in r.stdout and "CPU" in r.stdout
        return
    rows = [check(json.loads(line)) for line in r.stdout.splitlines()]
    assert len(rows) == count and len({s["instance"] for s in rows}) == 1
    seq = [int(s["sequence"]) for s in rows]
    assert seq == sorted(set(seq))
    return rows[0]


def clients(f, modes, instance):
    command(f, "http", human=True)
    for args in [("--count", "1"), ("--watch", "--count", "0"), ("--watch", "--watch-mode", "bad")]:
        command(f, "http", *args, count=0)
    endpoint = HOST, int(f.origin.rsplit(":", 1)[1])
    allowed = {endpoint, (HOST, f.rpc)}
    for mode in modes:
        assert command(f, mode)["instance"] == instance
        command(f, mode, user="user", count=0)
        command(f, mode, "--watch", "--watch-mode", "poll", "--count", "2", count=2)
        for kind in ("http", "socks5"):
            if kind == "http":
                proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
                proxy.allowed, proxy.targets, proxy.records = allowed, [], []
            else:
                proxy = SocksServer({x: x for x in allowed})
            with serving(proxy) as port:
                command(f, mode, "--watch", "--count", "2", "--proxy-type", kind, "--proxy-host", HOST,
                        "--proxy-port", str(port), "--tls-hello-record-bytes", "128", count=2)
                assert proxy.targets.count(endpoint) >= (3 if mode == "http" else 2), proxy.targets
                assert set(proxy.targets) == (allowed if mode == "grpc" else {endpoint})
                if kind == "http":
                    assert len(proxy.records) >= 3 and all(max(r) <= 128 for r in proxy.records)
    print("PASS native text, JSON, polling, WSS via CONNECT/SOCKS5 and segmented ClientHello")


def active(f, owner, modes):
    for mode in modes:
        src = f.root / ("private-" + mode + ".dat")
        src.write_bytes(os.urandom(768 * 1024 + 377))
        with ThreadPoolExecutor(1) as pool:
            before = get(f, owner)["transfer"]
            job = pool.submit(f.call, "upload", "--source", src, "--resume-mode", "off", protocol=mode)
            deadline = time.monotonic() + 12
            while not get(f, owner)["transfer"]["receiving"]:
                assert not job.done() and time.monotonic() < deadline
                time.sleep(.05)
            f.call("upload", "--source", src, "--resume-mode", "off", protocol=modes[-1], error=True)
            assert job.result()
            assert src.read_bytes() == (f.destination / src.name).read_bytes()
            after = get(f, owner)["transfer"]
            assert after["receiving"] == 0
            assert int(after["rejectedUser"]) == int(before["rejectedUser"]) + 1
    print("PASS live body counts, rejection increments and resource release")


def reconnect(f, signals):
    class Monitor(Connect):
        def handle(self):
            self.server.connections.append(self.connection)
            super().handle()

    proxy = socketserver.ThreadingTCPServer((HOST, 0), Monitor)
    proxy.connections, proxy.targets, proxy.records = [], [], []
    proxy.allowed = {(HOST, int(f.origin.rsplit(":", 1)[1]))}
    with serving(proxy) as port:
        cmd = [f.cli, "status", "--server", f.origin, "--username", "admin", "--password-stdin",
               "--json", "--watch", "--proxy-type", "http", "--proxy-host", HOST, "--proxy-port", str(port)]
        if not signals:
            cmd.extend(["--count", "2"])
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, env=f.env, cwd=f.root, creationflags=flags) as child:
            limit = threading.Timer(30, child.kill)
            limit.start()
            try:
                child.stdin.write(f.secret + "\n")
                child.stdin.close()
                first = check(json.loads(child.stdout.readline()))
                assert len(proxy.connections) == 3
                proxy.connections[-1].shutdown(socket.SHUT_RDWR)
                last = check(json.loads(child.stdout.readline()), first["instance"])
                assert int(last["sequence"]) > int(first["sequence"]) and len(proxy.connections) == 4
                if signals:
                    child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                assert child.wait(timeout=10) == (130 if signals else 0), child.stderr.read()
            finally:
                limit.cancel()
                if child.poll() is None:
                    child.kill()
    print("PASS WSS reconnect without duplicate sample", "and interrupt" if signals else "")


def stop_live(f, lifecycle):
    with process([lifecycle.resolve()], f.root) as child:
        child.stdin.write(f"{f.origin.rsplit(':', 1)[1]} 0 1\n")
        child.stdin.flush()
        assert child.stdout.readline().strip() == "ready"
        login = admin(f)
        with websocket(f.connect, login, PATH, absolute=True) as ws:
            ws.command(COMMAND, False)
            assert frame(ws)["status"]["work"]["mode"] == "auto"
            child.stdin.write("mode compact\n")
            child.stdin.flush()
            assert child.stdout.readline().strip() == "applied"
            w = frame(ws)["status"]["work"]
            assert w["mode"] == "compact" and w["modeChanges"] == "1" and w["reason"] == "manual"
            child.stdin.write("stop\n")
            child.stdin.flush()
            assert child.wait(timeout=8) == 0
    print("PASS live mode change and bounded shutdown with subscriber")


def run(args, root):
    exe = args.exe.resolve()
    f = Fixture(root, exe, exe, args.grpc)
    with closing(sqlite3.connect(root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    modes = ["http", "grpc"] if args.grpc else ["http"]
    with process([*f.base, *LIMITS], root):
        user = f.login()
        auth = admin(f)
        if args.browser:
            script = Path(__file__).resolve().parents[1] / "frontend/tests/server-status.mjs"
            subprocess.run(["node", script, f.origin], timeout=120, check=True,
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret})
            return
        instance = api(f, auth, user, args.grpc)
        watch(f, user, instance)
        clients(f, modes, instance)
        active(f, auth, modes)
        reconnect(f, args.signals)
    seen = {instance}
    for mode in ("shared", "compact", "dedicated"):
        with process([*f.base, *LIMITS, "--work-mode", mode], root):
            f.login()
            login = admin(f)
            first = get(f, login)
            assert first["instance"] not in seen and first["work"]["mode"] == mode
            seen.add(first["instance"])
            assert first["work"]["cpuBusy"] is None and first["transfer"]["rejectedUser"] == "0"
            time.sleep(1.2)
            current = get(f, login)["work"]
            if sys.platform.startswith(("linux", "win")):
                assert current["cpuBusy"] is not None
            assert current["reason"] == "startup"
    print("PASS manual sampling, independent instances and reset on restart")
    if args.lifecycle:
        stop_live(f, args.lifecycle)
    if args.previous:
        folder = root / "older"
        folder.mkdir()
        old = Fixture(folder, args.previous.resolve(), exe, args.grpc)
        with closing(sqlite3.connect(folder / "users.db")) as db, db:
            db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (old.secret,))
        with process(old.base, folder):
            old.login()
            for mode in modes:
                command(old, mode, count=0)
        print("PASS unsupported previous server")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--signals", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--previous", type=Path)
    with tempfile.TemporaryDirectory() as directory:
        run(parser.parse_args(), Path(directory))
