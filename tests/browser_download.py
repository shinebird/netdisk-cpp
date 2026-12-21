"""Loopback checks for file download grants, browser previews and Range retries."""
import argparse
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
import threading
import time

from file_icon_http import sample_png
from native_upload import Fixture
from server import process, request
from work_modes import command

ROOT = "/service/file/download/"
PREPARE = ROOT + "prepare"
PREVIEW = "/service/preview/fileIcon"
MIB = 1024 * 1024


def exercise(f, args):
    source = f.root / "短尾 +%.bin"
    payload = os.urandom(MIB + 377)
    source.write_bytes(payload)
    empty = f.root / "zero"
    empty.touch()
    folder = f.root / "归档"
    folder.mkdir()
    (folder / "empty").mkdir()
    nested = folder / "file.bin"
    nested.write_bytes(payload)
    picture = f.root / "中文 +%#.png"
    picture.write_bytes(sample_png(b"\x11\x22\x44"))
    hidden = f.root / ".netdisk-download-hidden.part"
    hidden.write_bytes(b"unpublished")
    large = f.root / "slow.bin"
    large.write_bytes(os.urandom(10 * MIB + 377))
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.executemany("INSERT INTO users VALUES(?,?,?,?)",
                       [(i, f"user{i}", f.secret, int(i == 2)) for i in range(2, 18)])

    def post(path, obj, expected=200, user=None, **changes):
        headers = {**(auth if user is None else user), "Origin": f.origin,
                   "Content-Type": "application/json", **changes}
        with closing(f.connect()) as conn:
            data = json.dumps(obj, ensure_ascii=False).encode()
            conn.request("POST", path, data, headers)
            res = conn.getresponse()
            body = res.read()
            assert res.status == expected, (path, res.status, expected)
            return res, body

    def check_cookie(response, url, age):
        token, *flags = response.getheader("Set-Cookie").split("; ")
        assert token.startswith("__Secure-netdisk_file=")
        assert set(flags) == {"Secure", "HttpOnly", "SameSite=Strict", f"Max-Age={age}", "Path=" + url}
        return token

    def prepare(path=source, user=None, expected=200, **changes):
        res, body = post(PREPARE, {"path": str(path)}, expected, user, **changes)
        if expected != 200:
            assert not res.getheader("Set-Cookie")
            return
        info = json.loads(body)
        key = info["downloadId"]
        assert re.fullmatch("[0-9a-f]{32}", key)
        assert info == dict(downloadId=key, directory=path.is_dir(), expiresIn=60, rangeSupported=True)
        assert res.getheader("Cache-Control") == "no-store"
        url = ROOT + "save/" + key
        return url, check_cookie(res, url, 60)

    def get(ticket, expected=200, **changes):
        with closing(f.connect()) as conn:
            conn.request("GET", ticket[0], headers={"Cookie": ticket[1], **changes})
            res = conn.getresponse()
            body = res.read()
            assert res.status in (expected if isinstance(expected, tuple) else (expected,)), (res.status, expected)
            if res.status in (200, 206):
                assert res.getheader("Accept-Ranges") == "bytes"
                assert res.getheader("Content-Disposition").startswith("attachment;")
                assert "no-store" in res.getheader("Cache-Control")
                assert len(body) == int(res.getheader("Content-Length"))
            return res, body

    def renew(ticket, response):
        return ticket[0], check_cookie(response, ticket[0], 7200)

    def stalled(conn, ticket):
        conn.connect()
        conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        conn.request("GET", ticket[0], headers={"Cookie": ticket[1]})
        res = conn.getresponse()
        assert res.status == 200
        return res

    with process(f.base, f.root):
        auth = f.login()
        code, body = request(f.connect, auth["Token"])
        caps = json.loads(body)
        assert code == 200 and caps["browserFileDownload"] and caps["browserFilePreview"]
        for path in (PREPARE, PREVIEW):
            post(path, {"path": str(source)}, 401, user={})
            post(path, {"path": str(source)}, 400, **{"Content-Type": "text/plain"})
            for obj in ({}, {"path": 42}, {"path": "relative"}, {"path": "x\0y"},
                        {"path": str(source), "extra": True}):
                post(path, obj, 400)
            post(path, {"path": str(hidden)}, 403)
            post(path, {"path": str(f.root / "missing")}, 404)
            headers = {**auth, "Origin": f.origin, "Content-Type": "application/json"}
            limit = 256 * 1024
            for data, framing in [(b"", {"Content-Length": str(limit + 1)}),
                                  (b"40001\r\n", {"Transfer-Encoding": "chunked"})]:
                with closing(f.connect()) as conn:
                    conn.request("POST", path, data, {**headers, **framing})
                    assert conn.getresponse().status == 413
            with closing(f.connect()) as conn:
                exact = json.dumps({"path": str(picture)}, ensure_ascii=False).encode().ljust(limit)
                conn.request("POST", path, iter([exact[:3], exact[3:]]), headers)
                res = conn.getresponse()
                body = res.read()
                assert res.status == 200
                if path == PREPARE:
                    url = ROOT + "save/" + json.loads(body)["downloadId"]
                    assert get((url, check_cookie(res, url, 60)))[1] == picture.read_bytes()
                else:
                    assert body.startswith(b"\x89PNG\r\n\x1a\n")
        print("PASS exact 256 KiB JSON and oversize fixed/chunked download and preview requests")
        post(PREVIEW, {"path": str(picture), "largeIcon": 1}, 400)
        for item in (picture, folder, source):
            for big in (False, True):
                res, image = post(PREVIEW, {"path": str(item), "largeIcon": big})
                assert res.getheader("Content-Type") == "image/png"
                assert image[:8] == b"\x89PNG\r\n\x1a\n" and image[-8:-4] == b"IEND"
                assert 0 < max(int.from_bytes(image[k:k+4]) for k in (16, 20)) <= (1024 if big else 256)
        prepare(expected=400, Origin="")
        prepare(expected=400, Origin="https://localhost")
        prepare(expected=400, Range="bytes=2-")
        one, two = prepare(), prepare(empty)
        get(one, 401, Cookie="")
        get(one, 401, Cookie=two[1])
        get(one, 401, Cookie=one[1] + "; " + one[1])
        get(one, 401, Host="localhost")
        get(one, 401, Origin="https://localhost")
        get(one, 400, **{"Sec-Fetch-Site": "cross-site"})
        get(one, 400, **auth)
        get((one[0] + "?extra=1", one[1]), 401)
        assert get(two)[1] == b""
        res, data = get(one)
        assert data == payload
        key = renew(one, res)
        get(key, 410)
        etag = res.getheader("ETag")
        assert etag == '"' + res.getheader("Netdisk-File-Version") + '"'
        for spec, first, last in [("0-50", 0, 50), ("55-90", 55, 90), ("77-", 77, len(data)-1),
                                  ("-377", MIB, len(data)-1)]:
            part, chunk = get(key, 206, Range="bytes=" + spec, **{"If-Range": etag})
            assert chunk == data[first:last+1]
            assert part.getheader("Content-Range") == f"bytes {first}-{last}/{len(data)}"
        get(key, 412, Range="bytes=7-", **{"If-Range": '"other"'})
        for value in ("9999999-", "1-2,4-6", "4-1", "-0"):
            res, _ = get(key, 416, Range="bytes=" + value)
            assert res.getheader("Content-Range") == f"bytes */{len(data)}"
        sparse = f.root / "sparse"
        with sparse.open("wb") as out:
            out.seek(2**32 + 37)
            out.write(payload[:377])
        assert get(prepare(sparse), 206, Range="bytes=-377")[1] == payload[:377]
        sparse.unlink()
        print("PASS PNG, auth, validation, isolated grants, full, empty, >4 GiB and Range responses")

        ticket = prepare()
        barrier = threading.Barrier(2)

        def compete():
            barrier.wait(timeout=5)
            return get(ticket, (200, 410))[0].status

        with ThreadPoolExecutor(2) as pool:
            results = [pool.submit(compete) for _ in range(2)]
            assert sorted(r.result() for r in results) == [200, 410]
        for change in ("replace", "append", "truncate", "delete"):
            ticket = prepare()
            res, data = get(ticket, 206, Range="bytes=0-376")
            assert data == payload[:377]
            if change == "replace":
                tmp = f.root / "replacement"
                tmp.write_bytes(os.urandom(len(payload)))
                tmp.replace(source)
            elif change == "delete":
                source.unlink()
            else:
                source.write_bytes(payload[:128] if change == "truncate" else payload + b"x")
            get(renew(ticket, res), 404 if change == "delete" else 412, Range="bytes=377-")
            source.write_bytes(payload)
        ticket = prepare()
        source.write_bytes(payload[:40])
        get(ticket, 412)
        source.write_bytes(payload)
        with closing(f.connect()) as conn:
            ticket = prepare(large)
            with stalled(conn, ticket) as res:
                prefix = res.read(12345)
                resume = renew(ticket, res)
        tail = get(resume, 206, Range=f"bytes={len(prefix)}-")[1]
        assert hashlib.sha256(prefix + tail).digest() == hashlib.sha256(large.read_bytes()).digest()
        print("PASS first-claim race, replacement, append, truncate, delete and interrupted SHA-256")

        ticket = prepare(folder)
        first, archive = get(ticket)
        assert archive.startswith(b"7z\xbc\xaf\x27\x1c")
        saved = f.root / "folder.7z"
        saved.write_bytes(archive)
        with tempfile.TemporaryDirectory(dir=f.root) as dest:
            subprocess.run([args.bsdtar, "-xf", saved, "-C", dest], check=True, timeout=15)
            assert next(Path(dest).rglob("file.bin")).read_bytes() == payload
        resume = renew(ticket, first)
        assert get(resume, 206, Range="bytes=1-6")[1] == archive[1:7]
        assert get(prepare(folder))[1] == archive
        nested.write_bytes(b"new")
        get(resume, 412, Range="bytes=6-")
        new = prepare(folder)
        res, changed = get(new)
        assert changed != archive
        time.sleep(6)
        get(renew(new, res), 412, Range="bytes=1-")
        print("PASS original .7z bytes, extraction, short retention, changed and released cache")

        users = [auth]
        for i in range(2, 18):
            name = f"user{i}"
            code, body = request(f.connect, username=name, password=f.secret)
            assert code == 200
            users.append({"username": name, "Token": json.loads(body)["Token"]})
        pending = [prepare(empty, user) for user in users[:16] for _ in range(4)]
        prepare(empty, users[16], 429)
        prepare(empty, users[0], 429)
        for item in pending:
            get(item)
        with closing(f.connect()) as conn:
            ticket = prepare(large)
            with stalled(conn, ticket) as res:
                active = renew(ticket, res)
                group = [prepare(empty) for _ in range(4)]
                prepare(empty, expected=429)
                oldest = group[0]
                for item in group:
                    get(item)
                for _ in range(12):
                    get(prepare(empty))
                get(oldest, 410, Range="bytes=0-")
                assert get(active, 206, Range="bytes=0-376")[1] == res.read(377)
        oldest = prepare(empty)
        get(oldest)
        for user in users[1:]:
            for _ in range(16):
                get(prepare(empty, user))
        get(oldest, 410, Range="bytes=0-")
        print("PASS 4/64 pending, 16/256 resumable, both roles, idle eviction and active protection")

        stale = prepare()
        for _ in range(10):
            auth = f.login()
        get(stale, 401)
        if args.expiry:
            old, ticket = prepare(), prepare(large)
            with closing(f.connect()) as conn, stalled(conn, ticket) as res:
                active = renew(ticket, res)
                prefix = res.read(377)
                time.sleep(62)
                assert prefix + res.read() == large.read_bytes()
                assert get(active, 206, Range="bytes=-377")[1] == large.read_bytes()[-377:]
                get(old, (401, 410))
            print("PASS 60 s expiry, continued transfer and renewed Range")
        leftover = prepare()
    with process(f.base, f.root):
        auth = f.login()
        get(leftover, 401)
        get(prepare())
    print("PASS login eviction and service restart")
    if args.lifecycle:
        with process([args.lifecycle.resolve()], f.root) as server, closing(f.connect()) as conn:
            assert command(server, f"{f.origin.rsplit(':', 1)[1]} 0 3") == "ready"
            auth = f.login()
            prepare()
            with stalled(conn, prepare(large)) as res:
                assert res.read(377)
                server.stdin.write("stop\n")
                server.stdin.flush()
                assert server.wait(timeout=8) == 0
        print("PASS pending and active download shutdown")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("bsdtar", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--expiry", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    args.bsdtar = args.bsdtar.resolve()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory() as temp:
        exercise(Fixture(Path(temp), exe, exe, args.grpc), args)
