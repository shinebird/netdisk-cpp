"""Run with python tests/client_tls.py <netdisk-client-tls-test.exe> <openssl.exe>."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile


def verify(client, openssl, root):
    cert = root / "self-signed.pem"
    key = root / "key.pem"
    # Use an isolated OpenSSL configuration and trust store for each run.
    config = root / "openssl.cnf"
    config.write_text("[req]\ndistinguished_name=dn\n[dn]\n", encoding="ascii")
    env = {**os.environ, "OPENSSL_CONF": str(config), "SSL_CERT_DIR": str(root)}
    subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                    "-subj", "/CN=netdisk.test", "-addext", "subjectAltName=DNS:netdisk.test,IP:::1",
                    "-keyout", key, "-out", cert], env=env, check=True, capture_output=True)
    server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server.load_cert_chain(cert, key)
    names = []
    server.set_servername_callback(lambda sock, name, ctx: names.append(name))
    with socket.socket(socket.AF_INET6) as listener, ThreadPoolExecutor(1) as pool:
        listener.bind(("::1", 0))
        listener.listen()
        listener.settimeout(10)
        port = str(listener.getsockname()[1])

        def serve():
            sock, _ = listener.accept()
            with sock:
                sock.settimeout(10)
                try:
                    with server.wrap_socket(sock, server_side=True) as tls:
                        tls.sendall(b"Y")
                except ssl.SSLError:
                    # The verifying client reports the reason for rejecting this peer.
                    pass

        for mode, trusted, host, expected, sni in (
            ("true", True, "netdisk.test", 0, "netdisk.test"),
            ("true", True, "::1", 0, None),
            ("true", False, "netdisk.test", 2, "netdisk.test"),
            ("true", True, "different.test", 2, "different.test"),
            ("true", True, "127.0.0.1", 2, None),
            ("false", False, "different.test", 0, "different.test"),
        ):
            names.clear()
            handshake = pool.submit(serve)
            run = subprocess.run([client, port, host, mode], timeout=12, capture_output=True,
                                 env={**env, "SSL_CERT_FILE": str(cert if trusted else root / "missing.pem")})
            handshake.result(timeout=12)
            assert (run.returncode, names) == (expected, [sni]), (mode, trusted, host, run.stderr, names)
            print(f"PASS: verify={mode} trusted={trusted} host={host} exit={expected}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        verify(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(directory))
