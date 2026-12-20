"""Run the browser upload suite against the embedded site on a private TLS listener."""
import argparse
from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
from unittest.mock import patch

from server import HOST, process
from work_modes import setup


def run(root, exe, legacy):
    home = root / "app"
    home.mkdir()
    for file in [exe, *exe.parent.glob("*.dll")]:
        shutil.copy2(file, home)
    number, cert, key, _, login = setup(root)
    with closing(sqlite3.connect(root / "users.db")) as db:
        password = db.execute("SELECT password FROM users WHERE id=1").fetchone()[0]
    cmd = [home / exe.name, "--http-port", str(number), "--listen-address", HOST,
           "--database-path", "users.db", "--tls-cert-chain", cert, "--tls-private-key", key,
           "--threads", "3"]
    suite = "tool-pages.mjs" if legacy else "resumable-upload.mjs"
    if not legacy:
        cmd.extend(["--resumable-upload", "http"])
    js = Path(__file__).resolve().parents[1] / "frontend" / "tests" / suite
    # The batch transfer test makes an outbound TLS connection back to this server.
    with patch.dict(os.environ, SSL_CERT_FILE=str(cert), SSL_CERT_DIR=str(root)), process(cmd, root):
        login()
        subprocess.run(["node", js, f"https://{HOST}:{number}", "user"], check=True,
                       env={**os.environ, "NETDISK_TEST_PASSWORD": password}, timeout=240)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--legacy", action="store_true", help="run the existing suite with resume disabled")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="netdisk-browser-") as folder:
        run(Path(folder), args.exe.resolve(), args.legacy)
