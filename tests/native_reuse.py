"""Check per-lane connection ownership and idle disconnects with verified local TLS."""

import argparse
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import socketserver
import ssl
import tempfile

from native_download import Downloads
from native_upload import Fixture
from outbound_network import Connect
from server import HOST, process
from transfer_socks5 import serving


class Batch(Fixture):
    def args(self, op, *args, protocol=None):
        api = Downloads if op == "download" else Fixture
        return api.args(self, op, *args, protocol=protocol)

    def batch(self, action, files, *args, protocol="http", error=False, check_files=True):
        sources = [item for path in files for item in ("--source", path)]
        results = self.call(action, *sources, *args, protocol=protocol, error=error)
        if not error:
            assert len(results) == len(files)
            if not check_files:
                return results
            for path in files:
                target = self.destination / path.name
                assert hashlib.sha256(target.read_bytes()).digest() == hashlib.sha256(path.read_bytes()).digest()
                target.unlink()
        return results


def counts(f, grpc):
    http = HOST, int(f.origin.rsplit(":", 1)[1])
    rpc = HOST, f.rpc
    proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
    proxy.allowed, proxy.targets, proxy.records = {http, rpc}, [], []
    files = [f.root / f"样本-{i}.bin" for i in range(6)]
    for i, path in enumerate(files):
        path.write_bytes(os.urandom(i * 65536 + (377 if i else 0)))

    with serving(proxy) as port:
        def check(action, protocol, mode, jobs, expected, state=None, *, limit=None):
            proxy.targets.clear()
            proxy.records.clear()
            rate = ("--limit-rate", limit) if limit else ()
            rows = f.batch(action, files, "--jobs", str(jobs), "--resume-mode", mode,
                           "--proxy-type", "http", "--proxy-host", HOST, "--proxy-port", str(port),
                           "--tls-hello-record-bytes", "128", *rate, protocol=protocol)
            if state:
                assert all(x["state"] == state for x in rows), rows
            # Login is a separate HTTPS connection, even for a gRPC transfer.
            expected_http = 1 + (expected if protocol == "http" else 0)
            assert proxy.targets.count(http) == expected_http, (action, protocol, mode, jobs, proxy.targets)
            assert proxy.targets.count(rpc) == expected + 1 - expected_http, proxy.targets
            assert len(proxy.records) == len(proxy.targets)
            assert all(len(r) > 1 and max(r) <= 128 for r in proxy.records)

        with process(f.enabled, f.root):
            f.login()
            for action in ("upload", "download"):
                for mode in ("off", "required"):
                    check(action, "http", mode, 1, 1)
                    check(action, "http", mode, 2, 2)
                    if grpc:
                        check(action, "grpc", mode, 1, 1)
                        check(action, "grpc", mode, 2, 2)
            check("upload", "http", "auto", 2, 2, "COMMITTED")
            check("download", "http", "auto", 2, 2)
            # Cross both direct TLS input capacities with a short tail on reused lanes.
            files[-1].write_bytes(os.urandom(2 * 516 * 1024 + 377))
            for mode in ("off", "required"):
                check("download", "http", mode, 4, 4)
                check("download", "http", mode, 4, 4, limit="8MiB/s")
            if grpc:
                check("upload", "grpc", "auto", 2, 2, "COMMITTED")
                check("download", "grpc", "auto", 2, 2)
        with process(f.base, f.root):
            f.login()
            check("upload", "http", "auto", 2, 2, "UPLOADED")
            check("download", "http", "auto", 2, 2)
            if grpc:
                check("upload", "grpc", "auto", 2, 2, "UPLOADED")
                check("download", "grpc", "auto", 2, 2)
    print("PASS login, lane counts, auto fallback, proxy, TLS records, empty files and hashes")


def disconnects(f):
    files = [f.root / f"probe-{i}" for i in range(3)]
    data = os.urandom(377)
    for path in files:
        path.write_bytes(data)
    version = hashlib.sha256(data).hexdigest()

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def reply(self, body, status=200, download=False):
            self.send_response(status)
            self.send_header("Content-Length", str(len(body)))
            if download:
                self.send_header("Netdisk-File-Version", version)
            if fault == "close" and (download or self.path == "/service/file/upload"):
                self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            payload = self.rfile.read(int(self.headers["Content-Length"]))
            if self.path == "/login":
                self.reply(b'{"loginStatus":"success","Token":"test-token"}')
                return
            assert self.path == "/service/file/upload" and payload == data
            writes.append(self.client_address)
            if fault == "lost" and len(writes) == 2:
                self.close_connection = True
                return
            self.reply(b"true")

        def do_GET(self):
            reads.append(self.client_address)
            if fault == "idle" and len(reads) == 2:
                # Simulate a persistent peer that vanishes before the first response byte.
                self.close_connection = True
                return
            if self.path == "/service/capabilities":
                self.reply(b"", 404)
            else:
                assert self.path.startswith("/service/file/download?")
                self.reply(data, download=True)

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    server = ThreadingHTTPServer((HOST, 0), Peer)
    server.socket = ctx.wrap_socket(server.socket, server_side=True)
    with serving(server) as port:
        f.origin = f"https://{HOST}:{port}"
        for action in ("upload", "download"):
            for fault in ("close", "idle"):
                reads, writes = [], []
                f.batch(action, files, "--resume-mode", "off", check_files=action == "download")
                if fault == "idle":
                    assert len(reads) == 4 and reads[0] == reads[1] != reads[2] == reads[3], reads
                else:
                    assert len(reads) == len(set(reads)) == 3, reads
                if action == "upload":
                    assert len(writes) == 3
        fault = "lost"
        reads, writes = [], []
        f.batch("upload", files, "--resume-mode", "off", error=True)
        assert len(reads) == len(writes) == 2 and writes[0] == writes[1]
    print("PASS Connection: close, stale GET, lost POST response and failure cutoff")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("server", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        exe = args.server.resolve()
        fixture = Batch(Path(work), exe, exe, args.grpc)
        counts(fixture, args.grpc)
        disconnects(fixture)
