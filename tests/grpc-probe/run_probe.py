"""Run the phase-0 matrix with a temporary certificate and loopback-only peers."""
import argparse
import base64
import os
from pathlib import Path
from queue import Queue
import secrets
import select
import shutil
import socket
import socketserver
import subprocess
import sys
import tempfile
from threading import Thread

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from transfer_socks5 import SocksServer, serving


def read_exact(stream, count):
    data = stream.read(count)
    if len(data) != count:
        raise EOFError("Truncated SOCKS5 reply")
    return data


class Connect(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(10)
        host, port = self.server.target
        line = self.rfile.readline(2048).split()
        headers = {}
        while raw := self.rfile.readline(2048).strip():
            key, _, value = raw.partition(b":")
            headers[key.lower()] = value.strip()
        if (line[:2] != [b"CONNECT", f"{host}:{port}".encode()]
                or headers.get(b"proxy-authorization") != self.server.authorization):
            self.wfile.write(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n")
            return
        with socket.create_connection(("127.0.0.1", self.server.next_port), timeout=10) as peer:
            if self.server.socks:
                with peer.makefile("rb") as reply:
                    peer.sendall(b"\x05\x01\x02")
                    assert read_exact(reply, 2) == b"\x05\x02"
                    peer.sendall(b"\x01\x05probe\x05local")
                    assert read_exact(reply, 2) == b"\x01\x00"
                    domain = host.encode()
                    peer.sendall(b"\x05\x01\x00\x03" + bytes([len(domain)]) + domain + port.to_bytes(2, "big"))
                    assert read_exact(reply, 4) == b"\x05\x00\x00\x03"
                    read_exact(reply, read_exact(reply, 1)[0] + 2)
            self.server.accepted += 1
            self.wfile.write(b"HTTP/1.1 200 Connection Established\r\n\r\n")
            while True:
                ready, _, _ = select.select([self.connection, peer], [], [], 15)
                if not ready:
                    return
                for stream in ready:
                    data = stream.recv(65536)
                    if not data:
                        return
                    (peer if stream is self.connection else self.connection).sendall(data)


def start_line(proc):
    lines = Queue()
    Thread(target=lambda: lines.put(proc.stdout.readline().strip()), daemon=True).start()
    return lines.get(timeout=25)


def run(exe, openssl, root):
    key, cert = root / "key.pem", root / "cert.pem"
    subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                    "-subj", "/CN=localhost", "-addext",
                    "subjectAltName=DNS:localhost,DNS:probe.invalid,IP:127.0.0.1",
                    "-keyout", key, "-out", cert], check=True, capture_output=True, timeout=30)
    env = {k: v for k, v in os.environ.items() if k.lower() not in
           {"no_proxy", "no_grpc_proxy", "grpc_proxy", "https_proxy", "http_proxy"}}
    with subprocess.Popen([exe, "server", cert, key], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True, env=env) as server:
        try:
            port = int(start_line(server))
            direct = [exe, "client", f"127.0.0.1:{port}", cert]
            for mode in ("normal", "cancel"):
                subprocess.run([*direct, mode], env=env, check=True, timeout=30)
            target = "probe.invalid", port
            socks = SocksServer({target: ("127.0.0.1", port)}, (b"probe", b"local"))
            with serving(socks) as socks_port:
                for via_socks in (False, True):
                    proxy = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Connect)
                    proxy.daemon_threads = True
                    password = secrets.token_hex(16)
                    proxy.authorization = b"Basic " + base64.b64encode(f"probe:{password}".encode())
                    proxy.target, proxy.socks = target, via_socks
                    proxy.next_port = socks_port if via_socks else port
                    proxy.accepted = 0
                    with serving(proxy) as proxy_port:
                        uri = f"http://probe:{password}@127.0.0.1:{proxy_port}"
                        result = subprocess.run([exe, "client", f"probe.invalid:{port}", cert,
                                                 "normal", uri], env=env, timeout=30)
                        if result.returncode or not proxy.accepted:
                            raise RuntimeError(f"CONNECT probe failed (SOCKS5={via_socks})")
                assert socks.targets and set(socks.targets) == {target}
            with subprocess.Popen([*direct, "shutdown"], stdout=subprocess.PIPE, text=True, env=env) as client:
                try:
                    assert start_line(client) == "in-flight"
                    server.stdin.write("stop\n")
                    server.stdin.flush()
                    assert server.wait(timeout=8) == 0
                    assert client.wait(timeout=8) == 0
                finally:
                    if client.poll() is None:
                        client.kill()
        finally:
            if server.poll() is None:
                server.kill()
    print("PASS: TLS unary and bidi, client cancellation, CONNECT, SOCKS5 relay and in-flight shutdown")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default=shutil.which("openssl") or "openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        run(args.executable.resolve(), args.openssl, Path(tmp))
