"""Exercise public work-mode configuration on loopback and test-only local commands."""
import http.client
import json
from pathlib import Path
import secrets
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time

from server import HOST, certificate, port, process, released, request


def command(child, text):
    child.stdin.write(text + "\n")
    child.stdin.flush()
    line = child.stdout.readline().strip()
    assert line, (text, child.poll())
    return line


def setup(root):
    cert, key = certificate(root, "openssl")
    context = ssl.create_default_context(cafile=str(cert))
    password = secrets.token_hex(16)
    with sqlite3.connect(root / "users.db") as db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'user',?,0)", (password,))
    db.close()
    number = port()

    def connect():
        return http.client.HTTPSConnection(HOST, number, context=context, timeout=5)

    def login():
        for _ in range(100):
            try:
                status, data = request(connect, password=password)
                assert status == 200
                return {"username": "user", "Token": json.loads(data)["Token"]}
            except ConnectionRefusedError:
                time.sleep(.05)
        raise TimeoutError("login")

    return number, cert, key, connect, login


def run(root, app, lifecycle):
    number, cert, key, connect, login = setup(root)
    base = [app, "--http-port", str(number), "--listen-address", HOST, "--database-path",
            "users.db", "--tls-cert-chain", cert, "--tls-private-key", key, "--threads", "1"]
    result = subprocess.run([*base, "--work-mode", "invalid"], cwd=root, capture_output=True,
                            timeout=10)
    assert result.returncode == 1 and b"--work-mode" in result.stderr
    released(number)
    # The server uses SQLite OPEN_READWRITE and expects an existing database.
    with sqlite3.connect(root / "peer.db") as peer_db:
        peer_db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
    peer_db.close()
    folder = root / "listing"
    folder.mkdir()
    (folder / "one").touch()

    def check(auth):
        conn = connect()
        try:
            conn.request("POST", "/service/file/listFiles", json.dumps({"path": str(folder)}),
                         {**auth, "Content-Type": "application/json"})
            response = conn.getresponse()
            assert response.status == 200, response.status
            assert [f["fileName"] for f in json.load(response)] == ["one"]
        finally:
            conn.close()

    for mode in ["auto", "compact", "dedicated", "shared"]:
        with process([*base, "--work-mode", mode], root):
            check(login())
    print("PASS four CLI modes, invalid value, login and file listing")
    for threads in [1, 3]:
        with process([lifecycle], root) as child:
            assert command(child, f"{number} 0 {threads}") == "ready"
            peer = port()
            assert command(child, f"peer {peer}") == "independent"
            released(peer)
            auth = login()
            assert command(child, "stats").split()[:3] == ["auto", "2", "2"]
            for index, mode in enumerate(["shared", "dedicated", "compact", "auto"], 1):
                assert command(child, "mode " + mode) == "applied"
                assert command(child, "mode " + mode) == "unchanged"
                check(auth)
                target = "1" if mode in ("compact", "shared") else "2"
                for _ in range(100):
                    stats = command(child, "stats").split()
                    if stats[2] == target:
                        break
                    time.sleep(.01)
                assert stats == [mode, target, target, "1", "0", "0", str(index)], stats
            child.stdin.write("stop\n")
            child.stdin.flush()
            assert child.wait(timeout=6) == 0
        released(number)
    print("PASS independent servers, idle handoff, same mode, guarded sharing, worker counts and restart")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory), *(Path(arg).resolve() for arg in sys.argv[1:]))
