"""Run with python tests/http_workers.py <netdisk-http-workers-test.exe>."""
import base64
from contextlib import ExitStack, closing
import http.client
import json
from pathlib import Path
import queue
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import quote, urlencode

from file_icon_http import icon_url


def encode_parameter(value):
    return base64.b64encode(quote(value, safe="").encode()).decode()


def verify(executable, root, pool):
    database = root / "users.db"
    folder = root / "files"
    folder.mkdir()
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'existing','test',0)")
    address = "::1"
    with socket.socket(socket.AF_INET6) as reservation:
        reservation.bind((address, 0))
        port = reservation.getsockname()[1]
    with subprocess.Popen([executable], cwd=root, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors="replace") as server, ExitStack() as clients:
        observed = queue.Queue()

        def collect():
            for line in server.stdout:
                observed.put(line.rstrip())
            observed.put(None)

        threading.Thread(target=collect, daemon=True).start()
        tls = ssl._create_unverified_context()
        headers = {}

        def send(path, body=None):
            conn = http.client.HTTPSConnection(address, port, context=tls, timeout=10)
            clients.callback(conn.close)
            conn.request("GET" if body is None else "POST", path,
                         body=json.dumps(body) if body is not None else None,
                         headers={"Content-Type": "application/json", **headers})
            return conn

        def read(conn, status=200):
            response = conn.getresponse()
            data = response.read()
            assert response.status == status, (response.status, data)
            return data

        def wait_for(expected):
            deadline = time.monotonic() + 10
            while True:
                line = observed.get(timeout=max(0, deadline - time.monotonic()))
                if line == expected:
                    return
                if line is None:
                    raise RuntimeError(f"Server exited while waiting for {expected}")

        def accepted(path):
            wait_for("Processing " + path.partition("?")[0])

        def release():
            server.stdin.write("release\n")
            server.stdin.flush()

        try:
            server.stdin.write(f"{port} {pool}\n")
            server.stdin.flush()
            deadline = time.monotonic() + 15
            while True:
                try:
                    with socket.create_connection((address, port), timeout=1):
                        break
                except (ConnectionRefusedError, TimeoutError):
                    if server.poll() is not None or time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)

            if pool == "file":
                credentials = {"username": "existing", "password": "test"}
                token = json.loads(read(send("/login", credentials)))["Token"]
                headers.update(username="existing", Token=token)
                pending_icon = icon_url(folder / "added-while-queued.txt")
                icon = send(pending_icon)
                accepted(pending_icon)
                listing = send("/service/file/listFiles", {"path": str(folder)})
                accepted("/service/file/listFiles")
                url = "/service/file/batchDownload?" + urlencode({
                    "username": "existing", "token": token, "domain": encode_parameter("localhost"),
                    "path": encode_parameter(str(folder))})
                links = send(url)
                accepted(url)
                commands = send(url + "&movePath=true")
                accepted(url)
                assert json.loads(read(send("/service/capabilities")))["batchDownloadArchive"]
                assert json.loads(read(send("/login", credentials)))["loginStatus"] == "success"
                # All three file responses must see the file created after the other requests finished.
                name = "added-while-queued.txt"
                (folder / name).touch()
                release()
                assert [entry["fileName"] for entry in json.loads(read(listing))] == [name]
                assert read(icon).startswith(b"\x89PNG\r\n\x1a\n")
                assert read(links).count(b"/service/file/download?") == 1
                assert name.encode() in read(commands)
            else:
                pending = send("/login", {"username": "later", "password": "test"})
                accepted("/login")
                if pool == "query":
                    wait_for("query pending")
                assert read(send("/user/login"))
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute("INSERT INTO users VALUES(2,'later','test',0)")
                release()
                assert json.loads(read(pending))["loginStatus"] == "success"
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute("DROP TABLE users")
                failed = send("/login", {"username": "later", "password": "test"})
                if pool == "query":
                    wait_for("query pending")
                    release()
                assert read(failed, 500)
                assert read(send("/user/login"))
        finally:
            server.terminate()
            server.wait(timeout=10)


if __name__ == "__main__":
    for selected in ("file", "login", "query"):
        with tempfile.TemporaryDirectory() as temp:
            verify(Path(sys.argv[1]).resolve(), Path(temp), selected)
        print(f"PASS: single network thread with {selected} workers held")
