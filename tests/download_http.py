"""Run against an isolated netdisk process: python tests/download_http.py <netdisk.exe> <bsdtar.exe>."""
import base64
import concurrent.futures
import hashlib
import http.client
import json
import os
from pathlib import Path
import secrets
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote, quote_plus, urlencode

from upload_http import verify_uploads


def run(executable, bsdtar, root):
    password = secrets.token_hex(24)
    database = root / "users.db"
    with sqlite3.connect(database) as db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'download-test',?,0)", (password,))
    db.close()
    listen_address = "::1"
    with socket.socket(socket.AF_INET6) as sock:
        sock.bind((listen_address, 0))
        port = sock.getsockname()[1]
    with socket.socket(socket.AF_INET6) as reserved:
        if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            reserved.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        reserved.bind((listen_address, 0))
        reserved.listen()
        failed = subprocess.run(
            [executable, "--listen-address", listen_address, "--http-port", str(reserved.getsockname()[1]),
             "--threads", "2", "--database-path", database, "--log-file-path", root / "bind-error.log"],
            cwd=root, capture_output=True, timeout=15)
        assert failed.returncode == 1, failed.returncode
        assert b"HTTP listener stopped" in (root / "bind-error.log").read_bytes()

    context = ssl._create_unverified_context()
    auth = {}

    def connection(timeout=20):
        return http.client.HTTPSConnection(listen_address, port, context=context, timeout=timeout)

    def request(target, headers=None, body=None, *, timeout=20):
        conn = connection(timeout)
        try:
            conn.request("GET" if body is None else "POST", target, body, {**auth, **(headers or {})})
            response = conn.getresponse()
            return response.status, response.headers, response.read()
        finally:
            conn.close()

    source = root / "files"
    source.mkdir()
    name = "测试 a+b %20.bin"
    path = source / name
    data = os.urandom(180000)
    path.write_bytes(data)
    (source / "empty").touch()

    def link(path, java=False, **options):
        text = (quote_plus if java else quote)(str(path), safe="")
        encoded = base64.b64encode(text.encode()).decode()
        return "/service/file/download?" + urlencode({"path": encoded, **options})

    log = root / "netdisk.log"
    server = subprocess.Popen([executable, "--listen-address", listen_address,
                               "--http-port", str(port), "--threads", "3",
                               "--database-path", database, "--log-file-path", log], cwd=root,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if server.poll() is not None:
                raise RuntimeError(f"Server exited {server.returncode}")
            try:
                status, _, _ = request("/user/login", timeout=1)
                assert status == 200, status
                break
            except (ConnectionRefusedError, ConnectionResetError, TimeoutError):
                time.sleep(0.1)
        else:
            raise RuntimeError("Server startup timed out")
        status, _, body = request("/login", {"Content-Type":"application/json"},
            json.dumps({"username":"download-test","password":password}))
        assert status == 200 and json.loads(body)["loginStatus"] == "success"
        auth.update(username="download-test", Token=json.loads(body)["Token"])
        verify_uploads(root, connection, auth)
        for endpoint in ("/login", "/service/file/listFiles", "/service/file/checkFileExists"):
            for invalid in ("{", "{}", "[]", '{"path":3,"username":17,"password":false}'):
                status, _, _ = request(endpoint, {"Content-Type": "application/json"}, invalid)
                assert status == 400, (endpoint, status)
        status, _, body = request("/login", {"Content-Type": "application/json"},
                                  json.dumps({"username": "download-test", "password": "wrong"}))
        assert status == 200 and json.loads(body)["loginStatus"] == "fail"
        assert request("/user/no-such-static-resource.css")[0] == 404
        for route, filename in (("/user/login", "login.html"), ("/user/files.js", "files.js")):
            expected = (Path(__file__).resolve().parents[1] / "data" / "user" / filename).read_bytes()
            status, headers, content = request(route)
            assert status == 200 and content == expected, route
            assert request(route, {"If-None-Match": headers["ETag"]})[0] == 304
        batch = root / "batch"
        (batch / "sub").mkdir(parents=True)
        (batch / "one.txt").write_text("first", encoding="utf8")
        (batch / "sub" / "two.txt").write_text("second", encoding="utf8")
        status, _, listing = request("/service/file/listFiles", {"Content-Type": "application/json"},
                                     json.dumps({"path": str(batch)}))
        assert status == 200 and {entry["fileName"] for entry in json.loads(listing)} == {"one.txt", "sub"}
        batch_options = dict(username="download-test", token=auth["Token"],
                             domain=base64.b64encode(b"localhost").decode(),
                             path=base64.b64encode(quote(str(batch), safe="").encode()).decode())
        status, _, links = request("/service/file/batchDownload?" + urlencode(batch_options))
        assert status == 200 and links.count(b"/service/file/download?") == 3, links
        status, _, commands = request("/service/file/batchDownload?" +
                                      urlencode(dict(batch_options, movePath="true")))
        assert status == 200 and commands.count(b"Move-Item ") == 2, commands
        assert commands.index(b"New-Item ") < commands.index(b"Move-Item "), commands
        status, _, body = request("/service/capabilities")
        assert status == 200
        profiles = json.loads(body)["download"]
        assert len(profiles) == 23
        assert b"detectDownloadOptions" in request("/user/downloadOptions.js")[2]
        for java in (True, False):
            status, headers, result = request(link(path,java,alias="下载.bin"))
            assert status == 200 and result == data and "filename*=UTF-8''" in headers["Content-Disposition"]
        for spec, expected, bounds in [("0-0",data[:1],(0,0)), ("10-19",data[10:20],(10,19)),
                                      ("-5",data[-5:],(len(data)-5,len(data)-1)),
                                      ("100-",data[100:],(100,len(data)-1))]:
            status, headers, result = request(link(path), {"Range":"bytes="+spec})
            assert status == 206 and result == expected
            assert headers["Content-Range"] == f"bytes {bounds[0]}-{bounds[1]}/{len(data)}"
        status, headers, _ = request(link(path), {"Range":f"bytes={len(data)}-"})
        assert status == 416 and headers["Content-Range"] == f"bytes */{len(data)}"
        assert request(link(source/"empty"))[2] == b""
        assert request(link(source/"missing"))[0] == 404
        assert request("/service/file/download?path=YQ==junk")[0] == 400
        assert request(link(path,useZip="true",codec="unknown"))[0] == 400
        for profile in profiles:
            params = {"useZip":"true","compressMethod":profile["method"],"level":profile["defaultLevel"]}
            if profile["codec"]:
                params["codec"] = profile["codec"]
            status, headers, archive = request(link(source,**params))
            assert status == 200 and headers["Transfer-Encoding"] == "chunked", profile
            sample = root / "test.archive"
            sample.write_bytes(archive)
            # ASCII member selection avoids bsdtar's console code-page conversion.
            output = subprocess.run([bsdtar,"-xOf",sample],capture_output=True,timeout=30,check=True)
            assert output.stdout == data, profile
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            archives = list(pool.map(lambda _: request(link(source))[2],range(4)))
        assert len({hashlib.sha256(a).digest() for a in archives}) == 1
        assert request(link(source), {"Range":"bytes=0-5"})[2] == archives[0][:6]
        path.write_bytes(data + b"x")
        assert request(link(source))[2] != archives[0]
        abort = connection()
        abort.request("GET",link(source,useZip="true",compressMethod="tar"),headers=auth)
        assert abort.getresponse().status == 200
        abort.close()
        assert request(link(path))[2] == data+b"x"
        print("PASS: auth, embedded frontend, both path encodings, Range, errors, 23 archives, cache and disconnect")
    finally:
        server.terminate()
        server.wait(timeout=10)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        run(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),Path(temporary))
