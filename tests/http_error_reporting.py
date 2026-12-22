"""Check HTTP progress with a blocked exception sink on a single network thread."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from queue import Queue
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time


def run(executable):
    address = "::1"
    with socket.socket(socket.AF_INET6) as probe:
        probe.bind((address, 0))
        port = probe.getsockname()[1]
    context = ssl._create_unverified_context()

    def get(path):
        upgrade = (b"Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                   b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n")
        headers = upgrade if path == "/upgrade" else b"Connection: close\r\n"
        with socket.create_connection((address, port), timeout=5) as sock:
            with context.wrap_socket(sock, server_hostname="localhost") as tls:
                tls.sendall(f"GET {path} HTTP/1.1\r\nHost: localhost\r\n".encode() + headers + b"\r\n")
                with tls.makefile("rb") as stream:
                    header, sep, body = stream.read().partition(b"\r\n\r\n")
        code, expected = {
            "/auth": (500, b"Internal Server Error"),
            "/plain": (200, b"OK"),
            "/denied": (401, b"401 Unauthorized"),
            "/upgrade": (101, b""),
        }[path]
        assert sep and header.startswith(f"HTTP/1.1 {code} ".encode()), (path, header)
        assert body == expected, (path, body)

    with tempfile.TemporaryDirectory() as work:
        proc = subprocess.Popen([executable, str(port), "--slow-log"], cwd=work,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        events = Queue()

        def collect():
            for line in proc.stdout:
                events.put(line.strip())

        def expect(value, timeout=5):
            observed = events.get(timeout=timeout)
            assert observed == value, (value, observed)

        reader = threading.Thread(target=collect, daemon=True)
        reader.start()
        try:
            deadline = time.monotonic() + 20
            while True:
                try:
                    get("/plain")
                    break
                except ConnectionRefusedError:
                    if proc.poll() is not None or time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)

            get("/auth")
            # Only the test sink may have to wait for cold symbol loading.
            expect("blocked HTTP request: test authorization failure", timeout=60)
            get("/plain")
            get("/denied")
            with ThreadPoolExecutor(max_workers=4) as pool:
                list(pool.map(get, ["/auth"] * 160))
            get("/plain")
            assert events.empty()
            proc.stdin.write("release\n")
            proc.stdin.flush()
            expect("sink failed")
            expect("Dropped 32 exception reports")
            expect("recovered")
            get("/upgrade")
            get("/plain")
            proc.stdin.write("stop\n")
            proc.stdin.flush()
            assert proc.wait(timeout=10) == 0
            reader.join(timeout=2)
            assert not reader.is_alive() and events.empty()
            print("PASS single-thread HTTP, gated sink, 128 queued, 32 dropped, "
                  "log failure recovery, WSS upgrade and shutdown")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            reader.join(timeout=2)
            proc.stdin.close()
            proc.stdout.close()


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
