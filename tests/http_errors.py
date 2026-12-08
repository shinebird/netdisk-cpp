"""Exercise the test-only HTTP server: python tests/http_errors.py <netdisk-http-error-test.exe>."""
import http.client
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import time


def run(executable):
    address = "::1"
    with socket.socket(socket.AF_INET6) as probe:
        probe.bind((address, 0))
        port = probe.getsockname()[1]

    context = ssl._create_unverified_context()

    def connect():
        return http.client.HTTPSConnection(address, port, timeout=5, context=context)

    def exchange(method, path, version="1.1", body=b""):
        # Collect up to EOF to detect a second status line or a spurious body on HEAD.
        with socket.create_connection((address, port), timeout=5) as sock:
            with context.wrap_socket(sock, server_hostname="localhost") as tls:
                headers = (f"{method} {path} HTTP/{version}\r\nHost: localhost\r\n"
                           f"Content-Length: {len(body)}\r\n\r\n").encode("ascii")
                tls.sendall(headers + body)
                with tls.makefile("rb") as stream:
                    header, sep, payload = stream.read().partition(b"\r\n\r\n")
                    assert sep, (header, payload)
                    return header.split(b"\r\n"), payload

    with tempfile.TemporaryDirectory() as work, open(Path(work) / "server.log", "wb") as log:
        proc = subprocess.Popen([executable, str(port)], cwd=work, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 20
            while True:
                if proc.poll() is not None:
                    raise RuntimeError(f"HTTP test server exited with {proc.returncode}")
                try:
                    with socket.create_connection((address, port), timeout=1):
                        break
                except (ConnectionRefusedError, TimeoutError):
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)

            # One client rejects the test certificate. The next client must still be accepted.
            try:
                with socket.create_connection((address, port), timeout=3) as sock:
                    with ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).wrap_socket(sock, server_hostname="localhost"):
                        raise AssertionError("Expected certificate rejection")
            except ssl.SSLCertVerificationError:
                pass

            reason = b"Internal Server Error"
            for method, path, version in [
                ("GET", "/auth", "1.1"), ("POST", "/request", "1.1"),
                ("GET", "/parallel", "1.0"), ("GET", "/length", "1.1"),
                ("HEAD", "/parallel", "1.1"),
            ]:
                headers, body = exchange(method, path, version, b"input" if method == "POST" else b"")
                assert headers[0] == f"HTTP/{version} 500 Internal Server Error".encode(), headers
                assert f"content-length: {len(reason)}".encode() in [h.lower() for h in headers]
                if version == "1.1":
                    assert b"connection: close" in [h.lower() for h in headers]
                assert body == (b"" if method == "HEAD" else reason), (path, body)

            headers, body = exchange("GET", "/bad%")
            assert headers[0] == b"HTTP/1.1 400 Bad Request" and body == b"Bad Request"

            headers, body = exchange("GET", "/partial")
            assert headers[0] == b"HTTP/1.1 200 OK", headers
            assert b"transfer-encoding: chunked" in [h.lower() for h in headers]
            assert body == b"1\r\nx\r\n", body

            conn = connect()
            try:
                for path, expected in [("/binary", b"A\x00B"), ("/empty", b""), ("/plain", b"OK")]:
                    conn.request("GET", path)
                    response = conn.getresponse()
                    assert response.status == 200 and response.read() == expected
                conn.request("GET", "/parallel")
                response = conn.getresponse()
                assert response.status == 500 and response.read() == reason
            finally:
                conn.close()
            print("PASS: TLS recovery, auth/request/response exceptions, TBB, HEAD, HTTP/1.0, "
                  "partial transfer, response bounds and keep-alive")
        finally:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
