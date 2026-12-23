"""Verified loopback TLS through explicit client routes, with no system proxy changes."""

import argparse
from contextlib import ExitStack
import hashlib
import os
import select
import socket
import socketserver
import sqlite3
import subprocess
import tempfile
from pathlib import Path
from unittest.mock import patch

from native_files import Files
from native_download import Downloads
from native_upload import Fixture
from archive_receipt_recovery import Record, https_peer, grpc_peer, job, post, wait
from archive_incremental import Client, issue, tasks
from server import HOST, process
from transfer_socks5 import SocksServer, serving


class Connect(socketserver.StreamRequestHandler):
    rbufsize = 0

    def exact(self, size):
        data = bytearray()
        while len(data) < size:
            part = self.rfile.read(size - len(data))
            if not part:
                break
            data.extend(part)
        return bytes(data)

    def handle(self):
        self.connection.settimeout(10)
        line = self.rfile.readline(4096).split()
        assert line[0] == b"CONNECT"
        host, port = line[1].decode().rsplit(":", 1)
        while self.rfile.readline(4096) not in (b"\r\n", b""):
            pass
        addr = host, int(port)
        assert addr in self.server.allowed
        self.server.targets.append(addr)
        with socket.create_connection(addr, timeout=10) as peer:
            self.wfile.write(b"HTTP/1.1 200 OK\r\n\r\n")
            first = []
            total = 0
            while True:
                header = self.exact(5)
                if len(header) != 5:
                    return
                assert header[0] == 22
                n = int.from_bytes(header[3:5], "big")
                payload = self.exact(n)
                assert len(payload) == n
                if not first:
                    assert len(payload) >= 4 and payload[0] == 1
                    expected = int.from_bytes(payload[1:4], "big") + 4
                first.append(n)
                total += n
                peer.sendall(header + payload)
                if total >= expected:
                    break
            self.server.records.append(first)
            while True:
                ready = select.select([peer, self.connection], [], [], 10)[0]
                if not ready:
                    return
                for src in ready:
                    try:
                        data = src.recv(65536)
                        if not data:
                            return
                        (peer if src is self.connection else self.connection).sendall(data)
                    except OSError:
                        return


def check(f, grpc):
    http = HOST, int(f.origin.rsplit(":", 1)[1])
    allowed = {http, (HOST, f.rpc)} if grpc else {http}
    for kind in ("http", "socks5", "auth"):
        if kind == "http":
            proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
            proxy.allowed, proxy.targets, proxy.records = allowed, [], []
        else:
            proxy = SocksServer({x: x for x in allowed}, (b"user", b"example") if kind == "auth" else None)
        with serving(proxy) as port:
            flags = [
                "--proxy-type",
                "http" if kind == "http" else "socks5",
                "--proxy-host",
                HOST,
                "--proxy-port",
                str(port),
            ]
            if kind == "auth":
                flags.extend(["--proxy-username", "user"])
            for mode in (["http", "grpc"] if grpc else ["http"]):
                for size in ((0, 64, 128, 256, 512, 1024, 16384) if kind == "http" else (128,)):
                    proxy.targets.clear()
                    if kind == "http":
                        proxy.records.clear()
                    cmd = f.args(
                        "stat",
                        "--path",
                        f.destination,
                        *flags,
                        "--tls-hello-record-bytes",
                        str(size),
                        protocol=mode,
                    )
                    p = subprocess.run(
                        cmd,
                        cwd=f.root,
                        env=f.env,
                        input=f.secret + "\nexample\n",
                        text=True,
                        encoding="utf-8",
                        capture_output=True,
                        timeout=20,
                    )
                    assert p.returncode == 0, (p.returncode, p.stderr[-500:])
                    assert set(proxy.targets) == (allowed if mode == "grpc" else {http}), proxy.targets
                    if kind == "http":
                        assert len(proxy.records) == len(proxy.targets)
                        assert all(max(r) <= size if size else len(r) == 1 for r in proxy.records)
                    print("PASS", kind, mode, size, len(proxy.targets))


def payloads(f, grpc):
    modes = ["http", "grpc"] if grpc else ["http"]
    port = int(f.origin.rsplit(":", 1)[1])
    routes = {(HOST, port): (HOST, port)}
    if grpc:
        routes[HOST, f.rpc] = HOST, f.rpc
    proxy = SocksServer(routes)
    with serving(proxy) as address:
        args = [
            "--proxy-type",
            "socks5",
            "--proxy-host",
            HOST,
            "--proxy-port",
            str(address),
            "--tls-hello-record-bytes",
            "128",
        ]
        for mode in modes:
            src = f.root / (mode + ".bin")
            src.write_bytes(os.urandom(9 * 1024 * 1024 + 377))
            digest = hashlib.sha256(src.read_bytes()).digest()
            for op, client in [("upload", Fixture), ("download", Downloads)]:
                proxy.targets.clear()
                path = src if op == "upload" else f.destination / src.name
                cmd = client.args(f, op, "--source", path, "--resume-mode", "required", *args, protocol=mode)
                dest = f.destination
                if op == "download":
                    dest = f.root / ("received-" + mode)
                    dest.mkdir()
                    cmd[cmd.index("--destination") + 1] = dest
                p = subprocess.run(
                    cmd,
                    cwd=f.root,
                    env=f.env,
                    input=f.secret + "\n",
                    text=True,
                    encoding="utf-8",
                    capture_output=True,
                    timeout=60,
                )
                assert p.returncode == 0, (p.stderr[-450:], p.stdout[-450:])
                assert hashlib.sha256((dest / src.name).read_bytes()).digest() == digest
                assert set(proxy.targets) == (set(routes) if mode == "grpc" else {(HOST, port)})
                print("PASS", mode, op, "resume required, SHA-256")
    for mode in modes:
        f.run("stat", "--path", f.destination, *args, protocol=mode, expected=1)
        for limit in (1, 63, 16385):
            f.run(
                "stat",
                "--path",
                f.destination,
                "--tls-hello-record-bytes",
                str(limit),
                protocol=mode,
                expected=1,
            )
    print("PASS proxy offline and invalid lengths rejected")


def background(exe, root, grpc):
    f = Client(root, exe, exe, grpc)
    home = root / "peer"
    home.mkdir()
    peer = Client(home, exe, exe, grpc)
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots = root / "roots.pem"
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    src = root / "project"
    (src / "empty").mkdir(parents=True)
    for name, data in {
        "same": bytes(1024 * 256 + 377),
        "changed": b"new",
        "longer": b"12345",
        "new": b"extra",
        "zero": b"",
    }.items():
        (src / name).write_bytes(data)
    routes = {(HOST, int(x.origin.rsplit(":", 1)[1])) for x in (f, peer)}
    if grpc:
        routes.update([(HOST, f.rpc), (HOST, peer.rpc)])
    proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
    proxy.allowed, proxy.targets, proxy.records = routes, [], []
    with process(peer.base, home), process([*f.base, "--tls-ca-file", roots], root), serving(proxy) as port:
        f.login()
        invoke = f.invoke

        def routed(*args, **kwargs):
            proxy.targets.clear()
            proxy.records.clear()
            flags = []
            for pre in ("--", "--control-"):
                flags.extend(
                    [
                        pre + "proxy-type",
                        "http",
                        pre + "proxy-host",
                        HOST,
                        pre + "proxy-port",
                        str(port),
                        pre + "tls-hello-record-bytes",
                        "128",
                    ]
                )
            result = invoke(*args, *flags, **kwargs)
            expected = {(HOST, int(x.origin.rsplit(":", 1)[1])) for x in (f, peer)}
            if control == "grpc":
                expected.add((HOST, f.rpc))
            if mode == "grpc":
                expected.add((HOST, peer.rpc))
            assert expected == set(proxy.targets), (expected, proxy.targets)
            assert proxy.records and all(max(r) <= 128 for r in proxy.records)
            return result

        f.invoke = routed
        for control in (["http", "grpc"] if grpc else ["http"]):
            for mode in (["http", "grpc"] if grpc else ["http"]):
                list(tasks(f, peer, roots, src, control, mode))


def recovery(exe, root, grpc):
    f = Client(root, exe, exe, grpc)
    source = root / "short.bin"
    source.write_bytes(os.urandom(377))
    cert, key = Path(f.env["SSL_CERT_FILE"]), root / "grpc-test-key.pem"
    record = Record()
    with ExitStack() as stack:
        stack.enter_context(patch.dict(os.environ, f.env))
        port = stack.enter_context(https_peer(record, cert, key))
        routes = {(HOST, port)}
        if grpc:
            srv, rpc = grpc_peer(record, f, cert, key)
            stack.callback(lambda: srv.stop(0).wait(5))
            routes.add((HOST, rpc))
        proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
        proxy.allowed, proxy.targets, proxy.records = routes, [], []
        tunnel = stack.enter_context(serving(proxy))
        command = [*f.base, "--tls-ca-file", cert, "--task-history", "sqlite"]
        pending = []
        with process([*command, "--outbound-tls-hello-record-bytes", "128"], root):
            auth = f.login()
            for mode in (["http", "grpc"] if grpc else ["http"]):
                record.mode = "doubt"
                body = job(source, f.destination, port, "initial")
                if mode == "grpc":
                    del body["verifiedHttpsTarget"]
                    body["grpcTarget"] = dict(host=HOST, port=rpc)
                body["outbound"] = dict(proxy=dict(type="http", host=HOST, port=tunnel))
                proxy.targets.clear()
                post(f, auth, body)
                item = wait(f, auth, body["taskId"], "UNCERTAIN")
                assert item["proxyType"] == "http" and item["tlsHelloRecordBytes"] == 128
                assert len(proxy.targets) >= 2 and all(max(r) <= 128 for r in proxy.records)
                pending.append(item)
        with sqlite3.connect(root / "bin" / "uploads.db") as db:
            assert db.execute("SELECT proxy_type,hello_bytes FROM transfer_task_network").fetchall() == [
                ("http", 128)
            ] * len(pending)
        db.close()
        with process(command, root):
            auth = f.login()
            for item in pending:
                task = item["taskId"]
                host = f"{HOST}:{port}"
                common = ["verify", "--task", task, "--peer", "https://" + host, "--peer-username", "user"]
                record.mode = "ok"
                n = len(record.queries)
                f.invoke(*common, lines=("private-password",), code=1)
                post(
                    f,
                    auth,
                    dict(
                        taskId=task,
                        receiptId=item["receiptId"],
                        username="user",
                        host=host,
                        token="refreshed",
                    ),
                    400,
                    "verify",
                )
                assert len(record.queries) == n
                proxy.targets.clear()
                proxy.records.clear()
                (restored,) = f.invoke(
                    *common,
                    "--proxy-type",
                    "http",
                    "--proxy-host",
                    HOST,
                    "--proxy-port",
                    str(tunnel),
                    lines=("private-password",),
                    protocol="grpc" if grpc else "http",
                )
                assert restored["state"] == "SUCCEEDED" and restored["restored"]
                assert (
                    len(proxy.targets) == 2
                    and len(proxy.records) == 2
                    and all(max(r) <= 128 for r in proxy.records)
                )
                print("PASS required proxy and inherited TLS setting on restart", item["peerProtocol"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("app", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--tasks", action="store_true")
    parser.add_argument("--recovery", action="store_true")
    args = parser.parse_args()
    exe = args.app.resolve()
    if args.recovery:
        with tempfile.TemporaryDirectory() as tmp:
            recovery(exe, Path(tmp), args.grpc)
        raise SystemExit
    if args.tasks:
        with tempfile.TemporaryDirectory() as tmp:
            background(exe, Path(tmp), args.grpc)
        raise SystemExit
    with tempfile.TemporaryDirectory() as tmp:
        f = Files(Path(tmp), exe, exe, args.grpc)
        with process(f.enabled, f.root):
            f.login()
            check(f, args.grpc)
            payloads(f, args.grpc)
