"""Batch links over local TLS. All exported files and script runs use private test directories."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import sqlite3
import subprocess
import tempfile
import time
from urllib.parse import quote, urlencode, urlsplit

from grpc_download import sparse_file
from native_upload import Fixture
from resumable_upload import protocol
from server import process, request
from work_modes import command

BASE = "/service/file/batchDownload/"


def item_url(item):
    return BASE + "item/" + item["name"] + "?key=" + item["key"]


def legacy(f, auth, sources):
    def query_value(text):
        return base64.b64encode(quote(text, safe="").encode()).decode()

    def download(target):
        with closing(f.connect()) as conn:
            conn.request("GET", target)
            res = conn.getresponse()
            assert res.status == 200, res.status
            return res.read()

    params = dict(username=auth["username"], token=auth["Token"], domain=query_value("127.0.0.1"),
                  path=query_value(str(f.destination)))
    links = download(BASE.rstrip("/") + "?" + urlencode(params)).decode().splitlines()
    assert len(links) == len(sources) + 1
    for i, url in enumerate(links):
        parsed = urlsplit(url)
        assert parsed.scheme + "://" + parsed.netloc == f.origin
        content = download(parsed.path + "?" + parsed.query)
        if i < len(sources):
            assert content == sources[i].read_bytes()
        else:
            assert content.count(b"Move-Item ") == len(sources)
            assert content.count(b"New-Item ") == 2
            assert "子 [1]''/文 #+%''.txt".encode() in content
    print("PASS legacy GET links, special characters, contents and movePath without extra headers")


def external(f, items, sources):
    folder = f.root / "download"
    folder.mkdir()
    cert = f.root / "grpc-test-cert.pem"
    urls = [f.origin + item_url(item) for item in items]
    links = folder / "batch_download_link.txt"
    links.write_text("\n".join(urls) + "\n", encoding="utf8")
    first = folder / items[0]["name"]
    # Use a partial file to force the downloader to resume.
    first.write_bytes(sources[0].read_bytes()[:524288])
    result = subprocess.run(["aria2c", "--no-conf", "--no-proxy=127.0.0.1", "--allow-overwrite=false",
                             "--auto-file-renaming=false", "--continue=true", "--max-tries=1",
                             "--ca-certificate=" + str(cert), "-s4", "-x4", "-k1M", "-i", links],
                            env=f.env, cwd=folder, capture_output=True, timeout=75)
    if result.returncode:
        log = re.sub(rb'key=[a-z0-9]+', b'key=...', result.stdout + result.stderr)
        raise AssertionError((result.returncode, log[:1500]))
    for source, item in zip(sources, items):
        local = folder / item["name"]
        assert hashlib.sha256(source.read_bytes()).digest() == hashlib.sha256(local.read_bytes()).digest()
    script = folder / "move_path.ps1"
    assert script.is_file()
    result = subprocess.run(["curl", "-q", "--noproxy", "*", "--cacert", cert, "-fsS", "--range",
                             "-377", "--config", "-"], input=('url = "' + urls[0] + '"\n').encode(),
                            capture_output=True, cwd=folder, timeout=20)
    assert result.returncode == 0 and result.stdout == sources[0].read_bytes()[-377:]
    print("PASS aria2 list import and resume, curl suffix, verified TLS and file hashes")
    # Only run our generated mapping in the new test folder. Never run a user's scripts.
    def restore(success):
        result = subprocess.run([os.environ.get("NETDISK_PWSH", "pwsh"), "-NoProfile", "-NonInteractive",
                                 "-File", script], capture_output=True, cwd=folder, timeout=40)
        assert (result.returncode == 0) == success, result.stderr[-700:]

    last = folder / items[-2]["name"]
    backup = folder / "missing.tmp"
    last.rename(backup)
    restore(False)
    assert first.is_file()
    backup.rename(last)
    conflict = folder / sources[0].name
    conflict.write_bytes(b"keep")
    restore(False)
    assert conflict.read_bytes() == b"keep" and first.is_file()
    conflict.unlink()
    restore(True)
    for source in sources:
        assert (folder / source.relative_to(f.destination)).read_bytes() == source.read_bytes()
    assert (folder / "空目录").is_dir()
    print("PASS restore missing file, conflict, alias collision, quoted names, empty directories")


def exercise(f, args):
    root = f.destination
    cert = f.root / "grpc-test-cert.pem"
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    (root / "空目录").mkdir()
    (root / "子 [1]'").mkdir()
    sources = [root / name for name in ("0 first.txt", "1.txt", "README", "empty",
                                        "子 [1]'/1.txt", "子 [1]'/文 #+%'.txt")]
    for i, source in enumerate(sources):
        source.write_bytes(os.urandom([12*1024*1024+377, 377, 2, 0, 1025, 386][i]))
    (root / ".netdisk-download-unfinished.part").touch()
    empty = root / "空目录"

    def post(op, body=None, expected=200, user=None, extra=None):
        with closing(f.connect()) as conn:
            conn.timeout = 100
            conn.request("POST", BASE+op, json.dumps(body or {}, ensure_ascii=False).encode(),
                         {"Content-Type": "application/json", **(auth if user is None else user), **(extra or {})})
            res = conn.getresponse()
            data = res.read()
            assert res.status == expected, (op, res.status, expected)
            if expected == 200:
                assert "no-store" in res.getheader("Cache-Control")
                return json.loads(data)

    def create(path=root, status=200, **kw):
        return post("create", {"path": str(path)}, status, **kw)

    def revoke(batch, expected=200, **kw):
        return post("revoke", {"batchId": batch["batchId"]}, expected, **kw)

    def get(item, expected=200, method="GET", **headers):
        with closing(f.connect()) as conn:
            conn.request(method, item_url(item), headers=headers)
            res = conn.getresponse()
            body = res.read()
            assert res.status == expected, (method, res.status, expected)
            if method == "HEAD":
                assert not body
            return res, body

    log = f.root / "batch.log"
    with process([*f.base, "--log-file-path", log], f.root):
        auth = f.login()
        original_token = auth["Token"]
        if args.short_token:
            batch = create()
            item = batch["items"][0]
            with closing(f.connect()) as conn:
                conn.connect()
                conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                conn.request("GET", item_url(item))
                res = conn.getresponse()
                prefix = res.read(377)
                delay = batch["expiresAtMs"] / 1000 - time.time()
                assert 0 < delay <= 5, "use the isolated five-second login image"
                time.sleep(delay + .4)
                get(item, 401, Range="bytes=377-")
                assert prefix + res.read() == sources[0].read_bytes()
                auth = f.login()
                assert not post("list")["batches"]
            print("PASS login expiry blocks new requests, active body completes")
            return
        assert json.loads(request(f.connect, auth["Token"])[1])["batchDownloadLinks"]
        admin = {"username": "admin", "Token": json.loads(request(f.connect, username="admin",
                                                                  password=f.secret)[1])["Token"]}
        create(status=401, user={})
        create("relative", 400)
        create(root / "missing", 404)
        create(sources[0], 404)
        create(status=400, extra={"Origin": "https://localhost"})
        post("revoke", {"batchId": "bad"}, 400)
        batch = create()
        items = batch["items"]
        first = items[0]
        assert batch["fileCount"] == len(sources) and batch["directoryCount"] == 2
        assert int(batch["totalBytes"]) == sum(p.stat().st_size for p in sources)
        assert len({i["key"] for i in items}) == len(sources)+1
        assert all(re.fullmatch("[a-f0-9]{32}", item["key"]) for item in items)
        assert items[-1]["name"] == "move_path.ps1"
        listing = post("list")["batches"]
        assert listing == [{k:v for k,v in batch.items() if k != "items"}]
        assert not post("list", user=admin)["batches"]
        revoke(batch, 404, user=admin)
        get({**items[1], "key": first["key"]}, 401)
        get({**first, "key": first["key"] + "&extra=1"}, 401)
        get({**first, "key": ""}, 401, "HEAD")
        for source, item in zip(sources, items):
            res, _ = get(item, method="HEAD")
            assert int(res.getheader("Content-Length")) == source.stat().st_size
            assert res.getheader("Accept-Ranges") == "bytes"
            assert get(item)[1] == source.read_bytes()
        script = get(items[-1])[1]
        assert get(items[3], Range="bytes=0-")[1] == b""
        get(items[3], 416, Range="bytes=1-")
        assert get(items[-1], 206, Range="bytes=0-376")[1] == script[:377]
        assert str(root).encode() not in script and auth["Token"].encode() not in script
        etag = get(first, method="HEAD")[0].getheader("ETag")
        get(first, 416, Range="bytes=20-1")
        get(first, 412, Range="bytes=0-12", **{"If-Range": '"different"'})

        def part(i):
            return get(first, 206, Range=f"bytes={i*1024}-{i*1024+1023}", **{"If-Range": etag})[1]

        with ThreadPoolExecutor(4) as pool:
            assert b"".join(pool.map(part, range(16))) == sources[0].read_bytes()[:16384]
        print("PASS authenticated creation, private list, role isolation, item binding, HEAD, GET and Range")
        if args.external:
            external(f, items, sources)
        legacy(f, auth, sources)
        (root / "0 added.txt").touch()
        assert get(items[-1])[1] == script
        sources[1].write_bytes(b"changed")
        get(items[1], 412)
        replaced = root / "replacement"
        replaced.write_bytes(b"12")
        replaced.replace(sources[2])
        get(items[2], 412)
        sources[3].unlink()
        get(items[3], 404)
        # Revoke blocks new attempts. An accepted response may finish.
        with closing(f.connect()) as conn:
            conn.connect()
            conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
            conn.request("GET", item_url(first))
            res = conn.getresponse()
            prefix = res.read(377)
            revoke(batch)
            get(first, 401)
            assert prefix + res.read() == sources[0].read_bytes()
        print("PASS immutable numbering, version changes, deletion, revoke and active response")
        group = [create(empty) for _ in range(4)]
        assert all(len(g["items"]) == 1 for g in group)
        create(empty, 429)
        for g in group:
            revoke(g)
        large = f.root / "large"
        large.mkdir()
        sparse = sparse_file(large / "sparse.bin")
        batch = create(large)
        with sparse.open("rb") as stream:
            stream.seek(-377, 2)
            assert get(batch["items"][0], 206, Range="bytes=-377")[1] == stream.read()
        revoke(batch)
        print("PASS empty directories, task quota and sparse >4 GiB tail")
        if args.grpc:
            import grpc
            client = protocol(f.root)
            with client(f.rpc, cert, auth["Token"]) as call:
                assert call("GetCapabilities", {}).batch_download_links
                b = create(large)
                records = call("ListBatchDownloadLinks", {}).batches
                assert [r.batch_id for r in records] == [b["batchId"]]
                call("RevokeBatchDownloadLinks", {"batch_id": b["batchId"]})
                get(b["items"][0], 401)
                call("CreateBatchDownloadLinks", {"path": "relative"}, grpc.StatusCode.INVALID_ARGUMENT)
                r = call("CreateBatchDownloadLinks", {"path": str(large)})
                assert post("list")["batches"][0]["batchId"] == r.batch.batch_id
                item = dict(name=r.items[0].name, key=r.items[0].key)
                get(item, 206, Range="bytes=-377")
                revoke({"batchId": r.batch.batch_id})
                get(item, 401)
            print("PASS HTTPS to gRPC and gRPC to HTTPS listing, download and revoke")
        if args.stress:
            link = large / "link"
            if os.name == "nt":
                subprocess.run([os.environ.get("NETDISK_PWSH", "pwsh"), "-NoProfile", "-NonInteractive",
                                "-Command", "$ErrorActionPreference='Stop'; "
                                "New-Item -ItemType Junction -Path $env:TEST_LINK -Target $env:TEST_TARGET | Out-Null"],
                               env=dict(f.env, TEST_LINK=str(link), TEST_TARGET=str(empty)), check=True, timeout=15)
            else:
                link.symlink_to(empty, target_is_directory=True)
            try:
                create(large, 403)
                create(link, 403)
            finally:
                if os.name == "nt":
                    link.rmdir()
                else:
                    link.unlink()
            assert empty.is_dir() and not post("list")["batches"]
            print("PASS linked root and nested link rejection")
            tree = f.root / "tree"
            tree.mkdir()
            for i in range(10001):
                if i in (0, 1, 100, 1000, 10000):
                    job = create(tree)
                    assert len(job["items"]) == i+1
                    revoke(job)
                (tree / str(i)).touch()
            create(tree, 413)
            assert not post("list")["batches"]
            print("PASS 0, 1, 100, 1,000, 10,000 entries and rollback at 10,001")
            with closing(sqlite3.connect(f.root / "users.db")) as db, db:
                db.executemany("INSERT INTO users VALUES(?,?,?,0)",
                               [(n, f"peer{n}", f.secret) for n in range(3, 18)])
            peers = [admin]
            for n in range(3, 18):
                name = f"peer{n}"
                status, raw = request(f.connect, username=name, password=f.secret)
                assert status == 200
                peers.append({"username": name, "Token": json.loads(raw)["Token"]})
            jobs = [(p, create(empty, user=p)) for p in peers for _ in range(4)]
            create(empty, 429)
            for p, job in jobs:
                revoke(job, user=p)
            print("PASS 64 active batches across 16 users and global quota recovery")
        stale = create(empty)
        for _ in range(10):
            auth = f.login()
        get(stale["items"][0], 401)
        assert not post("list")["batches"]
        old = create(empty)["items"][0]
    data = log.read_bytes()
    assert (BASE + "item/" + first["name"]).encode() in data
    assert original_token.encode() not in data and b"?key=" not in data
    assert all(item["key"].encode() not in data for item in items)
    with process(f.base, f.root):
        auth = f.login()
        get(old, 401)
    if args.lifecycle:
        with process([args.lifecycle], f.root) as child:
            assert command(child, f"{f.origin.rsplit(':',1)[1]} 0 3") == "ready"
            auth = f.login()
            job = create()
            with closing(f.connect()) as conn:
                conn.request("GET", item_url(job["items"][1]))
                assert conn.getresponse().read(377)
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=10) == 0
    print("PASS eviction, restart isolation, log check and shutdown")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--external", action="store_true")
    parser.add_argument("--stress", action="store_true")
    parser.add_argument("--short-token", action="store_true", help="only for a five-second login test image")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    if args.lifecycle:
        args.lifecycle = args.lifecycle.resolve()
    with tempfile.TemporaryDirectory() as folder:
        exe = args.exe.resolve()
        exercise(Fixture(Path(folder), exe, exe, args.grpc), args)
