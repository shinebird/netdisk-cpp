"""Run the native gRPC tests with a temporary loopback certificate and file tree."""

import argparse
import os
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


def file_tree(root):
    (root / "download.bin").write_bytes(os.urandom(4 * 1024 * 1024 + 377))
    files = root / "files"
    files.mkdir()
    (files / "empty").mkdir()
    (files / "zero").touch()
    (files / "中文 +%20.txt").write_bytes(b"netdisk")
    for i in range(256):
        (files / f"item-{i}").touch()

    # Force the byte cap to be reached before the entry cap. Each component
    # stays below 255 UTF-8 bytes and the whole path below 4096 bytes.
    deep = root / "long"
    for _ in range(10):
        deep /= "文" * 70
    deep.mkdir(parents=True)
    (root / "deep.txt").write_text(str(deep), encoding="utf-8")
    for i in range(1200):
        (deep / str(i)).touch()


def run(executable, openssl):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        certificate(root, openssl)
        file_tree(root)
        subprocess.run([executable], cwd=root, check=True, timeout=60)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    run(args.executable.resolve(), args.openssl)
