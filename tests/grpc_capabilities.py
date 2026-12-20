"""Run the native gRPC capabilities test with a temporary loopback certificate."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def certificate(root, openssl):
    cert, key = root / "grpc-test-cert.pem", root / "grpc-test-key.pem"
    config = root / "openssl.cnf"
    config.write_text("[req]\ndistinguished_name=dn\n[dn]\n", encoding="ascii")
    subprocess.run([openssl, "req", "-config", config, "-x509", "-newkey", "rsa:2048",
                    "-nodes", "-days", "1", "-subj", "/CN=localhost", "-addext",
                    "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert],
                   check=True, timeout=30, stderr=subprocess.PIPE)
    return cert, key


def run(executable, openssl):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        certificate(root, openssl)
        subprocess.run([executable], cwd=root, check=True, timeout=30)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    run(args.executable.resolve(), args.openssl)
