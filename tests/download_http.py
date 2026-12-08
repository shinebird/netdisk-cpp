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
