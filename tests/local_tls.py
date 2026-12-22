"""Exercise explicit per-process trust without changing system or browser trust."""
import argparse
from contextlib import ExitStack
import io
import os
from pathlib import Path
import secrets
import socket
import ssl
import subprocess
import tarfile
import tempfile
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest.mock import patch

from native_transfer_tasks import Tasks
from server import HOST, process
from transfer_socks5 import serving


def issue(root, name, issuer=None):
    config = root / "openssl.cnf"
    config.write_text("[req]\ndistinguished_name=dn\n[dn]\n", encoding="ascii")
    cert, key = root / (name + ".pem"), root / (name + ".key")
    options = ["-x509", "-days", "1", "-subj", "/CN=" + name, "-newkey", "rsa:2048",
               "-nodes", "-keyout", key, "-out", cert, "-addext", "subjectKeyIdentifier=hash"]
    if name == "issuer":
        options.extend(["-addext", "basicConstraints=critical,CA:TRUE",
                        "-addext", "keyUsage=critical,keyCertSign,cRLSign"])
    else:
        options.extend(["-addext", "subjectAltName=IP:127.0.0.1",
                        "-addext", "basicConstraints=critical,CA:FALSE",
                        "-addext", "extendedKeyUsage=serverAuth"])
    if issuer:
        options.extend(["-CA", issuer[0], "-CAkey", issuer[1], "-addext", "authorityKeyIdentifier=keyid:always"])
    subprocess.run(["openssl", "req", "-config", config, *options], capture_output=True, check=True, timeout=20)
    return cert, key


def run(exe, root, grpc):
    a, b = root / "sender", root / "receiver"
    a.mkdir()
    b.mkdir()
    sender, receiver = (Tasks(home, exe, exe, grpc) for home in (a, b))
    first, second = (issue(root, name) for name in ("sender", "receiver"))
    issuer = issue(root, "issuer")
    signed = issue(root, "signed", issuer)
    roots = root / "本地信任.pem"
    roots.write_bytes(b"\xef\xbb\xbf" + first[0].read_bytes() + b"\r\n" + second[0].read_bytes())
    leaf = root / "样本.bin"
    content = secrets.token_bytes(1024 * 1024 + 377)
    leaf.write_bytes(content)
    env = dict(os.environ, SSL_CERT_FILE=str(issuer[0]), SSL_CERT_DIR=str(root),
               GRPC_DEFAULT_SSL_ROOTS_FILE_PATH=str(issuer[0]), no_proxy=HOST, NO_PROXY=HOST)

    def start(stack, fixture, identity, trust):
        args = list(fixture.enabled)
        args[args.index("--tls-cert-chain") + 1] = identity[0]
        args[args.index("--tls-private-key") + 1] = identity[1]
        child = stack.enter_context(process([*args, "--tls-ca-file", trust], fixture.root))
        ctx = ssl.create_default_context(cafile=str(identity[0] if identity != signed else issuer[0]))
        for _ in range(150):
            assert child.poll() is None, child.stderr.read()[-360:]
            try:
                with socket.create_connection((HOST, int(fixture.origin.rsplit(":", 1)[1])), timeout=5) as sock:
                    with ctx.wrap_socket(sock, server_hostname=HOST):
                        return
            except ConnectionRefusedError:
                time.sleep(.05)
        raise TimeoutError("TLS server startup")

    def cli(op, *args, protocol="http", trust=roots, origin=None, fail=False):
        cmd = [exe, op, "--server", origin or sender.origin, "--username", "user",
               "--password-stdin", "--protocol", protocol, *args]
        if protocol == "grpc":
            cmd.extend(["--grpc-port", str(sender.rpc)])
        if trust:
            cmd.extend(["--tls-ca-file", trust])
        result = subprocess.run(cmd, env=env, input=sender.secret + "\n", capture_output=True,
                                cwd=root, text=True, encoding="utf-8", timeout=40)
        assert result.returncode == int(fail), (op, result.returncode, result.stderr[-380:])
        return result

    for n, invalid in enumerate((b"", b"   ", first[1].read_bytes(), b"not PEM",
                                  b"-----BEGIN CERTIFICATE-----\nBAD\n-----END CERTIFICATE-----\n",
                                  first[0].read_bytes() + second[1].read_bytes())):
        path = root / f"invalid-{n}.pem"
        path.write_bytes(invalid)
        assert "--tls-ca-file" in cli("ls", trust=path, fail=True).stderr
    for extra in (["--tls-ca-file", root / "absent"], ["--tls-ca-file", roots, "--tls-verify-peer", "false"]):
        bad = subprocess.run([*sender.base, *extra], cwd=a, env=env, capture_output=True, timeout=10)
        assert bad.returncode == 1 and b"tls-ca-file" in bad.stderr, bad.stderr[-200:]
    print("PASS invalid PEM, embedded keys, missing file, verification conflict")

    with patch.dict(os.environ, env), ExitStack() as stack:
        start(stack, sender, first, second[0])
        start(stack, receiver, second, first[0])
        cli("ls", trust=None, fail=True)
        cli("ls", trust=second[0], fail=True)
        cli("ls", origin=sender.origin.replace(HOST, "localhost"), fail=True)
        cli("stat", "--path", leaf, trust=first[0])
        print("PASS explicit leaf trust, default distrust, unrelated leaf and host mismatch")
        for p in (["http", "grpc"] if grpc else ["http"]):
            cli("ls", "--path", a, protocol=p)
            cli("stat", "--path", leaf, protocol=p)
            for label, extra in (("plain", ["--resume-mode", "off"]), ("resumable", ["--resume-mode", "required"]),
                                 ("archive", ["--archive", "--method", "tar"])):
                target = b / (p + label)
                target.mkdir()
                cli("upload", "--source", leaf, "--destination", target, "--state-dir", sender.state,
                    *extra, protocol=p)
                assert (target / leaf.name).read_bytes() == content
                dest = a / (p + label)
                dest.mkdir()
                cli("download", "--source", target / leaf.name, "--destination", dest,
                    "--state-dir", receiver.state, *(extra + ["--extract"] if label == "archive" else extra),
                    protocol=p)
                assert (dest / leaf.name).read_bytes() == content
            for send, receive in ((sender, receiver), (receiver, sender)):
                send.env = env
                dest = receive.root / (p + "-relay")
                extra = ["--peer-protocol", "grpc", "--peer-grpc-port", str(receive.rpc)] if p == "grpc" else []
                item, = send.invoke("upload", "--peer", receive.origin, "--peer-username", "user",
                                    "--source", leaf, "--directory", dest, "--tls-ca-file", roots, *extra,
                                    "--wait", lines=(receive.secret,), protocol=p)
                assert item["state"] == "SUCCEEDED" and (dest / leaf.name).read_bytes() == content
            print("PASS multi-root ls/stat, ordinary, resumable, archive and reciprocal relay", p)

        # This CA is the only default root in the test environment. An explicit bundle must exclude it.
        payload = io.BytesIO()
        with tarfile.open(fileobj=payload, mode="w") as archive:
            archive.add(leaf, arcname=leaf.name)

        class Origin(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload.getvalue())))
                self.end_headers()
                self.wfile.write(payload.getvalue())

        server = ThreadingHTTPServer((HOST, 0), Origin)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*signed)
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        number = stack.enter_context(serving(server))
        for name, trust, code in (("wrong", roots, 1), ("private", issuer[0], 0)):
            dest = root / name
            dest.mkdir()
            result = subprocess.run([exe, "download", "--archive", "--extract", "--source",
                                     f"https://{HOST}:{number}/archive", "--destination", dest,
                                     "--tls-ca-file", trust, "--state-dir", sender.state],
                                    cwd=root, env=env, capture_output=True, timeout=30)
            assert result.returncode == code, result.stderr[-350:]
            if not code:
                assert (dest / leaf.name).read_bytes() == content
        print("PASS private CA, direct archive URL and explicit roots replace defaults")

    with patch.dict(os.environ, env), ExitStack() as stack:
        start(stack, sender, signed, roots)
        for p in (["http", "grpc"] if grpc else ["http"]):
            cli("stat", "--path", leaf, protocol=p, trust=issuer[0])
            cli("stat", "--path", leaf, protocol=p, trust=roots, fail=True)
        print("PASS private CA signs the HTTPS and enabled gRPC listeners")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="local-tls-") as folder:
        run(args.exe.resolve(), Path(folder), args.grpc)
