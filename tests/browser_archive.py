"""Exercise browser archive preparation, one-time delivery and native interoperability."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
from io import BytesIO
import json
import os
from pathlib import Path
import re
import socket
import sqlite3
import subprocess
import tarfile
import tempfile
import threading
import time
import zipfile

from native_archive_download import ENDPOINT, MIB, sha
from native_upload import Fixture
from server import process, request
from work_modes import command


def exercise(f, bsdtar, expiry, lifecycle):
    docs = f.root / "docs"
    docs.mkdir()
    (docs / "empty").mkdir()
    hidden = docs / ".netdisk-download-reserved.part"
    hidden.write_bytes(b"reserved")
    leaf = docs / "中文 + #.bin"
    leaf.write_bytes(os.urandom(32768 + 377))
    note = f.root / "note.txt"
    note.write_bytes(b"note")
    other = docs / note.name
    other.touch()
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.executemany("INSERT INTO users VALUES(?,?,?,?)",
                       [(i, f"user{i}", f.secret, int(i == 2)) for i in range(2, 18)])

    def call(route, data, headers, status):
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT + route, data, headers, encode_chunked=not isinstance(data, bytes))
            res = conn.getresponse()
            body = res.read()
            assert res.status in status, (route[:10], res.status, status, body[:60] if res.status != 200 else None)
            return res, body

    def manifest(*paths, **options):
        return json.dumps(dict(paths=list(map(str, paths)), **options), ensure_ascii=False).encode()

    def prepare(data, status=200, login=None, **changes):
        headers = {**(auth if login is None else login), "Origin": f.origin,
                   "Content-Type": "application/json", **changes}
        res, body = call("/prepare", data, headers, (status,))
        if status != 200:
            assert not res.getheader("Set-Cookie")
            return
        assert res.getheader("Cache-Control") == "no-store"
        info = json.loads(body)
        identifier = info["downloadId"]
        assert re.fullmatch("[a-f0-9]{32}", identifier)
        assert info == {"downloadId": identifier, "expiresIn": 60}
        cookie, *flags = res.getheader("Set-Cookie").split("; ")
        assert cookie.startswith("__Secure-netdisk_archive_" + identifier + "=")
        assert set(flags) == {"Secure", "HttpOnly", "SameSite=Strict", "Max-Age=60",
                              "Path=" + ENDPOINT + "/save"}
        return "/save?id=" + identifier, cookie

    def fields(ticket):
        return {"Origin": f.origin, "Cookie": ticket[1]}

    def save(ticket, status=(200,), data=b"", **changes):
        res, body = call(ticket[0], data, {**fields(ticket), **changes}, status)
        if res.status == 200:
            assert res.chunked and res.getheader("Cache-Control") == "no-store"
            assert "Max-Age=0" in res.getheader("Set-Cookie")
            assert res.getheader("Content-Disposition").startswith("attachment;")
        return res, body

    with process(f.base, f.root):
        auth = f.login()
        code, caps = request(f.connect, auth["Token"])
        assert code == 200
        caps = json.loads(caps)
        assert caps["browserArchiveDownload"] and caps["downloadArchive"]
        tree = json.dumps({"tree": {"basePath": str(f.root), "paths": [str(note), str(other)]}}).encode()
        prepare(tree, 401, login={})
        prepare(tree, 400, Origin="https://localhost")
        ticket = prepare(tree.ljust(MIB))
        res, payload = save(ticket)
        assert res.getheader("Netdisk-Archive-Layout") == "relative"
        with zipfile.ZipFile(BytesIO(payload)) as archive:
            assert sorted(archive.namelist()) == ["docs/note.txt", "note.txt"]
            assert archive.read("note.txt") == b"note" and archive.read("docs/note.txt") == b""
        save(ticket, (410,))
        removed = prepare(tree)
        other.unlink()
        save(removed, (404,))
        other.touch()
        print("PASS relative archive ticket, recheck, same-name contents and one-time use")
        single = manifest(note)
        prepare(single, 401, login={})
        prepare(single, 400, Origin="")
        prepare(single, 400, Origin="https://localhost")
        prepare(single, 400, Range="bytes=0-")
        prepare(single, 400, **{"Content-Type": "text/plain"})
        for data in (b"{", manifest(), manifest("relative"), manifest(note, level=777),
                     manifest(note, method="bogus"), manifest(note, extra=True)):
            prepare(data, 400)
        prepare(manifest(hidden), 403)
        prepare(manifest(note, f.root / "absent"), 404)
        prepare(manifest(note, other), 409)
        # Send the oversize chunk header alone. The parser rejects it before reading the data.
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT + "/prepare", b"100001\r\n", {**auth, "Origin": f.origin,
                         "Transfer-Encoding": "chunked", "Content-Type": "application/json"})
            assert conn.getresponse().status == 413
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT + "/prepare", b"", {**auth, "Origin": f.origin,
                         "Content-Length": str(MIB + 1), "Content-Type": "application/json"})
            assert conn.getresponse().status == 413
        first = prepare(iter([single[:5], single[5:]]))
        second = prepare(single.ljust(MIB))
        for changes in ({"Cookie": ""}, {"Origin": ""}, {"Origin": "https://localhost"},
                        {"Cookie": second[1]}, {"Cookie": first[1] + "; " + first[1]},
                        {"Cookie": "netdisk_ws=" + first[1].split("=", 1)[1]}):
            save(first, (401,), **changes)
        save(first, (400,), Range="bytes=0-")
        save(first, (413,), b"x")
        save(first, (400,), **auth)
        save((first[0] + "&extra=1", first[1]), (401,))
        save(first, (401,), Host="localhost", Origin="https://localhost")
        with closing(f.connect()) as conn:
            conn.request("GET", ENDPOINT + first[0], headers=fields(first))
            assert conn.getresponse().status == 401
        for ticket in (second, first):
            _, body = save(ticket, Cookie=first[1] + "; " + second[1])
            with zipfile.ZipFile(BytesIO(body)) as z:
                assert z.namelist() == [note.name] and z.read(note.name) == note.read_bytes()
            save(ticket, (410,))
        print("PASS manifest, limits, headers, independent cookies, origin, single use")
        ticket = prepare(single)
        barrier = threading.Barrier(2)

        def race():
            barrier.wait(timeout=5)
            return save(ticket, (200, 410))[0].status

        with ThreadPoolExecutor(2) as pool:
            futures = [pool.submit(race) for _ in range(2)]
            assert sorted(item.result() for item in futures) == [200, 410]
        ticket = prepare(manifest(note, other.parent / "empty"))
        (docs / "empty").rmdir()
        save(ticket, (404,))
        save(ticket, (410,))
        (docs / "empty").mkdir()
        ticket = prepare(single)
        for _ in range(10):
            auth = f.login()
        save(ticket, (401,))
        print("PASS simultaneous consumption, revalidation and session eviction")
        users = [auth]
        for i in range(2, 18):
            name = f"user{i}"
            code, body = request(f.connect, username=name, password=f.secret)
            assert code == 200
            users.append({"username": name, "Token": json.loads(body)["Token"]})
        for count, data in [(8, single.ljust(MIB)), (16, single)]:
            tickets = [prepare(data, login=user) for user in users[:count] for _ in range(4)]
            prepare(single, 429, login=users[count])
            prepare(single, 429)
            save(tickets.pop(0))
            prepare(single, 429, login=users[1])
            tickets.append(prepare(data))
            for ticket in tickets:
                save(ticket)
        print("PASS 4 per user, 64 per instance, 32 MiB, immediate quota reuse")
        expected = {"docs": None, "docs/empty": None, "docs/" + leaf.name: sha(leaf),
                    "docs/" + other.name: sha(other), note.name: sha(note)}
        for p in caps["download"]:
            data = manifest(note, docs, note, method=p["method"], codec=p["codec"],
                            level=p["defaultLevel"])
            res, body = save(prepare(data, login=users[1]))
            assert res.getheader("Netdisk-Archive-Method") == p["method"]
            assert res.getheader("Netdisk-Archive-Codec") == p["codec"]
            assert int(res.getheader("Netdisk-Archive-Level")) == p["defaultLevel"]
            archive = f.root / "browser-archive"
            archive.write_bytes(body)
            with tempfile.TemporaryDirectory(dir=f.root) as directory:
                subprocess.run([bsdtar, "-xf", archive, "-C", directory], check=True, timeout=30)
                actual = {path.relative_to(directory).as_posix(): None if path.is_dir() else sha(path)
                          for path in Path(directory).rglob("*")}
                assert actual == expected, (p, actual)
        print("PASS", len(caps["download"]), "profiles, admin, names, empty directory and hashes")
        big = f.root / "big.bin"
        big.write_bytes(os.urandom(10 * MIB + 377))
        data = manifest(big, method="tar")
        ticket = prepare(data)
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT + ticket[0], b"", fields(ticket))
            with conn.getresponse() as res:
                assert res.status == 200 and len(res.read(377)) == 377
        save(ticket, (410,))
        save(prepare(single))
        if expiry:
            ticket = prepare(data)
            pending = [prepare(single) for _ in range(3)]
            with closing(f.connect()) as conn:
                conn.request("POST", ENDPOINT + ticket[0], b"", fields(ticket))
                with conn.getresponse() as res:
                    assert res.status == 200
                    prefix = res.read(377)
                    time.sleep(62)
                    with tarfile.open(fileobj=BytesIO(prefix + res.read())) as archive:
                        with archive.extractfile(big.name) as member:
                            assert hashlib.file_digest(member, "sha256").hexdigest() == sha(big)
            renewed = [prepare(single) for _ in range(4)]
            for old in pending:
                save(old, (401, 410))
            for new in renewed:
                save(new)
            print("PASS real expiry, quota recovery and continued slow transfer beyond 60 s")
        leftover = prepare(single)
    with process(f.base, f.root):
        auth = f.login()
        save(leftover, (401, 410))
        save(prepare(single))
    print("PASS disconnect, retry and restart isolation")
    if lifecycle:
        for active in (False, True):
            with process([lifecycle], f.root) as server, closing(f.connect()) as conn:
                assert command(server, f"{f.origin.rsplit(':', 1)[1]} 0 3") == "ready"
                auth = f.login()
                prepare(single)
                assert command(server, "stats").split()[4:6] == ["0", "0"]
                if active:
                    ticket = prepare(data)
                    conn.connect()
                    conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
                    conn.request("POST", ENDPOINT + ticket[0], b"", fields(ticket))
                    response = conn.getresponse()
                    assert response.status == 200 and len(response.read(377)) == 377
                server.stdin.write("stop\n")
                server.stdin.flush()
                assert server.wait(timeout=8) == 0
                if active:
                    response.close()
        print("PASS pending ticket shutdown, idle archive pool and stalled download shutdown")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("bsdtar", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--expiry", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory() as folder:
        exercise(Fixture(Path(folder), exe, exe, args.grpc), args.bsdtar.resolve(), args.expiry,
                 args.lifecycle.resolve() if args.lifecycle else None)
