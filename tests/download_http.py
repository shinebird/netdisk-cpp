"""Run against an isolated server: python tests/download_http.py <netdisk.exe> <bsdtar.exe> [threads]."""
import base64
import concurrent.futures
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time
import zipfile
from urllib.parse import quote, quote_plus, unquote, urlencode

from download_extract_http import verify_archive_source, verify_download_extract
from batch_send_http import encoded, verify_batch_send
from file_icon_http import verify_icons
from upload_http import verify_uploads
from batch_upload_websocket import verify_receipts
from batch_upload_http import ENDPOINT, headers as batch_upload_headers, verify_batch_uploads


def batch_link(paths, *, legacy=False, **params):
    payload = json.dumps([str(p) if isinstance(p, Path) else p for p in paths],
                         ensure_ascii=False, separators=(",", ":"))
    encoded = base64.b64encode(quote(payload, safe="~!*'()").encode()).decode()
    query = "path=" + encoded if legacy else urlencode({"path": encoded})
    return "/service/file/batchDownload/zip?" + query + "&" + urlencode(params)


def verify_batch_archives(root, request, connection, auth, profiles, bsdtar):
    docs = root / "docs"
    (docs / "nested").mkdir(parents=True)
    (docs / "empty-dir").mkdir()
    leaf = docs / "nested" / "汉字 a+b %20.bin"
    leaf.write_bytes(os.urandom(9257))
    note = root / "readme~~~.txt"
    note.write_bytes(b"readme")
    expected = {note.name: note.read_bytes(), "docs/nested/" + leaf.name: leaf.read_bytes()}
    selected = [docs, note, note, root / "missing"]
    received = root / "received ~~~ +文件"
    received.mkdir()
    (received / "unrelated").write_bytes(b"keep")
    for profile in profiles:
        target = batch_link(selected, compressMethod=profile["method"], codec=profile["codec"],
                            level=profile["defaultLevel"], alias="归档 +")
        status, headers, body = request(target)
        assert status == 200 and headers["Transfer-Encoding"] == "chunked", profile
        filename = headers["Content-Disposition"].partition("filename*=UTF-8''")[2]
        assert unquote(filename).startswith("归档 +."), headers
        if profile["method"] == "zip":
            with zipfile.ZipFile(io.BytesIO(body)) as archive:
                assert archive.namelist().count(note.name) == 1
                assert archive.getinfo("docs/nested/" + leaf.name).flag_bits & 0x800, profile
        archive = root / "batch.archive"
        archive.write_bytes(body)
        (received / note.name).write_bytes(b"replace me")
        if (received / "docs/nested" / leaf.name).exists():
            (received / "docs/nested" / leaf.name).unlink()
        status, _, reply = request(ENDPOINT, batch_upload_headers(received, profile["method"]), body)
        assert (status, reply) == (200, b""), (profile, status, reply)
        assert all((received / name).read_bytes() == data for name, data in expected.items()), profile
        assert (received / "docs/empty-dir").is_dir() and (received / "unrelated").read_bytes() == b"keep"
        with tempfile.TemporaryDirectory(dir=root) as folder:
            destination = Path(folder)
            subprocess.run([bsdtar, "-xf", archive, "-C", destination],
                           check=True, capture_output=True, timeout=30)
            tree = {p.relative_to(destination).as_posix(): p for p in destination.rglob("*")}
            assert set(tree) == set(expected) | {"docs", "docs/nested", "docs/empty-dir"}, (profile, tree)
            assert all(tree[name].read_bytes() == data for name, data in expected.items()), profile
    target = batch_link([note], legacy=True, username=auth["username"], token=auth["Token"])
    assert "+" in target.partition("&")[0], target.partition("&")[0]
    status, headers, body = request(target, {"username": "", "Token": ""})
    assert status == 200 and "files.zip" in headers["Content-Disposition"]
    with zipfile.ZipFile(io.BytesIO(body)) as archive:
        assert archive.namelist() == [note.name] and archive.read(note.name) == note.read_bytes()
    for paths in ([], [root / "missing"]):
        status, _, body = request(batch_link(paths))
        with zipfile.ZipFile(io.BytesIO(body)) as archive:
            assert status == 200 and archive.namelist() == []
    status, _, body = request(batch_link([note], compressMethod="bzip2", level=0))
    assert status == 200 and body.startswith(b"BZh1")
    status, _, body = request(batch_link([docs]))
    with zipfile.ZipFile(io.BytesIO(body)) as archive:
        assert status == 200 and set(archive.namelist()) == {"docs/", "docs/nested/", "docs/empty-dir/",
                                                             "docs/nested/" + leaf.name}, archive.namelist()
    other = root / "other" / note.name
    other.parent.mkdir()
    other.touch()
    assert request(batch_link([note, other]))[0] == 409
    if os.name == "nt":
        assert request(batch_link([note, other.with_name(other.name.upper())]))[0] == 409
        status, _, body = request(batch_link([note, note.with_name(note.name.upper())]))
        with zipfile.ZipFile(io.BytesIO(body)) as archive:
            assert status == 200 and archive.namelist() == [note.name]
    prefix = "/service/file/batchDownload/zip"
    for target in (prefix, prefix + "?path=YQ==junk", prefix + "?path=e30=",
                   batch_link([""]), batch_link(["a\x00b"]), batch_link([3]),
                   batch_link([docs], codec="unknown"), batch_link([docs], level="100")):
        assert request(target)[0] == 400, target
    assert request(batch_link([note]), {"username": "", "Token": ""})[0] in (401, 403)
    large = root / "abort.bin"
    large.write_bytes(os.urandom(8 * 1024 * 1024))
    abort = connection()
    abort.request("GET", batch_link([large, note], compressMethod="tar"), headers=auth)
    with abort.getresponse() as response:
        assert response.status == 200 and response.read(512)
    abort.close()
    assert request(batch_link([note]))[0] == 200


def list_files(request, path):
    status, _, body = request("/service/file/listFiles", {"Content-Type": "application/json"},
                              json.dumps({"path": str(path)}))
    assert status == 200, (path, status)
    listing = json.loads(body)
    for item in listing:
        assert type(item["fileSize"]) is int and type(item["fileSizeAvailable"]) is bool, item
    return listing


def verify_windows_drive_listing(request):
    if os.name != "nt":
        return
    from ctypes import windll
    drives = windll.kernel32.GetLogicalDrives()
    assert drives
    roots = {Path(item["absolutePath"]): item for item in list_files(request, "root")}
    for letter in ("D", "Z"):
        if drives & (1 << (ord(letter) - ord("A"))):
            path = Path(letter + ":\\")
            item = roots[path]
            try:
                total = shutil.disk_usage(path).total
            except OSError:
                assert item["fileSizeAvailable"] is False and item["fileSize"] == 0, item
            else:
                assert item["fileSizeAvailable"] is True and item["fileSize"] == total, item
            print(f"PASS: {path} fileSize={item['fileSize']} fileSizeAvailable={item['fileSizeAvailable']}")
    drive = Path("D:\\")
    if not drive.is_dir():
        return
    with os.scandir(drive) as entries:
        pagefile_size = next((entry.stat(follow_symlinks=False).st_size for entry in entries
                              if entry.name.casefold() == "pagefile.sys"), None)
    listing = list_files(request, drive)
    if pagefile_size is not None:
        matches = [item for item in listing if item["fileName"].casefold() == "pagefile.sys"]
        assert len(matches) == 1, "Missing or duplicate D drive pagefile"
        entry = matches[0]
        assert entry["fileSizeAvailable"] is True, entry
        assert entry["fileSize"] == pagefile_size, (entry["fileSize"], pagefile_size)
        assert Path(entry["absolutePath"]) == drive / "pagefile.sys" and entry["isDirectory"] is False
        print(f"PASS: D drive listing includes pagefile.sys (reported fileSize={entry['fileSize']})")


def verify_bidirectional(root, request, auth, port, link, profiles):
    source = root / "two-way.bin"
    source.write_bytes(os.urandom(2 * 1024 * 1024 + 377))
    digest = hashlib.sha256(source.read_bytes()).digest()
    profile = next(p for p in profiles if p["method"] == "tar")
    remote = f"https://[::1]:{port}" + link(source, useZip="true", compressMethod="tar")
    remote += "&" + urlencode({"username": auth["username"], "token": auth["Token"]})

    def transfer(index):
        target = root / f"two-way-{index}"
        if index % 2:
            url = "/service/util/batchUploadFiles"
            args = dict(host=encoded(f"[::1]:{port}"), username=encoded(auth["username"]),
                        token=encoded(auth["Token"]), sourcePath=encoded(json.dumps([str(source)])),
                        targetPath=encoded(target), method="tar", codec=profile["codec"],
                        level=profile["defaultLevel"])
        else:
            url = "/service/util/downloadAndExtract"
            args = dict(URL=encoded(remote), outPath=encoded(target))
        args["sessionID"] = 60000 + index
        status, _, reply = request(url, body=json.dumps(args), timeout=30)
        assert status == 200 and json.loads(reply)["status"] == "succeed", (index, reply)
        assert hashlib.sha256((target / source.name).read_bytes()).digest() == digest

    with concurrent.futures.ThreadPoolExecutor(12) as pool:
        list(pool.map(transfer, range(12)))
    print("PASS six concurrent self-uploads with six self-downloads and SHA-256 verification")


def run(executable, bsdtar, root, threads=3):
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
                               "--http-port", str(port), "--threads", str(threads), "--tls-verify-peer", "false",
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
        verify_windows_drive_listing(request)
        files = {item["fileName"]: item for item in list_files(request, source)}
        for filename, size in ((name, len(data)), ("empty", 0)):
            item = files[filename]
            assert item["fileSizeAvailable"] is True and item["fileSize"] == size, item
        verify_icons(root, request, auth)
        verify_receipts(root, request, connection, auth)
        verify_uploads(root, connection, auth)
        verify_download_extract(root, request, connection, auth, f"https://[{listen_address}]:{port}",
                                link(source, useZip="true", compressMethod="7z"), data)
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
        listing = {item["fileName"]: item for item in list_files(request, batch)}
        assert set(listing) == {"one.txt", "sub"}
        assert listing["sub"]["fileSizeAvailable"] is False and listing["sub"]["fileSize"] == 0
        batch_options = dict(username="download-test", token=auth["Token"],
                             domain=base64.b64encode(b"localhost").decode(),
                             path=base64.b64encode(quote(str(batch), safe="").encode()).decode())
        status, _, links = request("/service/file/batchDownload?" + urlencode(batch_options))
        assert status == 200 and links.count(b"/service/file/download?") == 2
        assert b"alias=1.txt" in links and b"alias=2.txt" in links
        assert links.splitlines()[-1].endswith(b"movePath=true")
        status, _, commands = request("/service/file/batchDownload?" +
                                      urlencode(dict(batch_options, movePath="true")))
        assert status == 200 and commands.count(b"Move-Item ") == 2, commands
        assert b"'1.txt' -Destination 'one.txt'" in commands
        assert b"'2.txt' -Destination 'sub/two.txt'" in commands
        assert commands.index(b"New-Item ") < commands.index(b"Move-Item "), commands
        status, _, body = request("/service/capabilities")
        assert status == 200
        capabilities = json.loads(body)
        assert capabilities["batchDownloadArchive"] is True
        profiles = capabilities["download"]
        assert len(profiles) == 23
        verify_bidirectional(root, request, auth, port, link, profiles)
        verify_batch_send(executable, root, database, request, connection, auth, password, port, profiles)
        verify_batch_archives(root, request, connection, auth, profiles, bsdtar)
        verify_batch_uploads(root, request, connection, auth)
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
            verify_archive_source(request, sample, root / "local-extract", name, data)
            remote = f"https://[{listen_address}]:{port}" + link(source, **params) + "&" + urlencode(
                {"username": auth["username"], "token": auth["Token"]})
            verify_archive_source(request, remote, root / "remote-extract", name, data)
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
        print("PASS: auth, embedded frontend, path encodings, Range, errors, 23 single and batch archives, cache and disconnect")
    finally:
        server.terminate()
        server.wait(timeout=10)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        # This harness terminates the CLI processes, which cannot then release cache
        # directories via destructors. Contain all child-process caches in the fixture.
        os.environ.update(TMP=temporary, TEMP=temporary, TMPDIR=temporary)
        run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(temporary),
            threads=int(sys.argv[3]) if len(sys.argv) > 3 else 3)
