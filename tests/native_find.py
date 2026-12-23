"""File search on real TLS connections. --large also scans a private 100,000-file tree."""
import argparse
from contextlib import closing, ExitStack
import json
from pathlib import Path
import socket
import sqlite3
import sys
import tempfile
import time

from native_files import Files, file_service, interrupt, query
from server import process, request


def search(conn, data, auth, expected=200):
    conn.request("POST", "/service/file/search", json.dumps(data),
                 {"Content-Type": "application/json", **auth})
    response = conn.getresponse()
    raw = response.read()
    assert response.status == expected, (data, response.status, raw[:180])
    if expected != 200:
        return
    assert response.chunked and response.getheader("Content-Type") == "application/x-ndjson"
    assert raw.endswith(b"\n")
    rows, previous, end = [], 0, None
    for line in raw.splitlines():
        obj = json.loads(line)
        assert end is None and len(line) < 256 * 1024
        if obj["type"] == "file":
            rows.append(obj["file"])
        else:
            assert obj["type"] in ("end", "progress")
            assert previous <= int(obj["scanned"]) <= 1000000
            previous = int(obj["scanned"])
            assert obj["matched"] == str(len(rows)) and len(rows) <= previous
            assert 0 <= int(obj["skipped"]) <= previous
            if obj["type"] == "end":
                end = obj
    assert end and end["truncated"] == (end["reason"] != "COMPLETED")
    return rows, end


def basic(f, protocols, auth):
    root = f.root / "搜索"
    folder = root / "sub目录"
    folder.mkdir(parents=True)
    for name in ("Alpha.txt", "中文.txt", "É.dat"):
        (root / name).touch()
    (folder / "alpha.TXT").write_bytes(b"x" * 377)
    child = folder / "deep"
    child.mkdir()
    (child / "Alpha.txt").touch()
    base = dict(path=str(root), name="alpha")
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        assert json.load(conn.getresponse())["fileSearch"] == dict(
            version=1, maxResults=10000, maxDepth=64, maxScanned=1000000)
        search(conn, base, {}, 401)
        for invalid in [dict(path="relative"), dict(path="root"), dict(name=""), dict(name="中" * 86),
                        dict(name="\0"), dict(limit=0), dict(limit=True), dict(limit=10001),
                        dict(maxDepth=65), dict(maxDepth=0), dict(recursive=1), dict(type="both"),
                        dict(caseSensitive="yes"), dict(extra=0)]:
            search(conn, {**base, **invalid}, auth, 400)
        for item, code in [("missing", 404), ("Alpha.txt", 412), (".netdisk-upload-u.part", 403)]:
            search(conn, dict(base, path=str(root / item)), auth, code)
        paths = {"path": str(root)}
        current = query(conn, "list", paths, auth)
        legacy = query(conn, "listFiles", paths, auth)
        assert len(current) == 4
        assert {e["absolutePath"] for e in current} == {e["absolutePath"] for e in legacy}
        direct, summary = search(conn, base, auth)
        assert len(direct) == 1 and summary["scanned"] == "4"
        nested, summary = search(conn, dict(base, recursive=True), auth)
        assert len(nested) == 3 and summary["scanned"] == "7"
        assert sorted(r["fileSize"] for r in nested) == ["0", "0", "377"]
        assert search(conn, dict(base, recursive=True, limit=2), auth)[1]["reason"] == "RESULT_LIMIT"
        assert search(conn, dict(base, recursive=True, maxDepth=1), auth)[1]["reason"] == "DEPTH_LIMIT"
        assert search(conn, dict(base, name="sub", recursive=True, type="file"), auth)[0] == []
    for proto in protocols:
        def find(name, *args, **kw):
            return f.run("find", "--path", root, "--name", name, *args, protocol=proto, **kw)
        assert find("alpha") == direct
        assert find("alpha", "--recursive", "--type", "file") == nested
        assert find("alpha", "--recursive", "--case-sensitive") == [
            x for x in nested if x["fileSize"] == "377"]
        assert find("目录", "--type", "directory")[0]["isDirectory"]
        assert find("中文", user="admin")[0]["fileName"] == "中文.txt"
        assert not find("é") and not find("*.txt")
        assert len(find("alpha", "--recursive", "--limit", "2", expected=2)) == 2
        assert find("alpha", "--recursive", "--max-depth", "1", expected=2) == direct
        assert find("alpha", "--type", "bogus", expected=1) == []
        assert find("alpha", "--max-depth", "0", expected=1) == []
        print("PASS name-only, Unicode, case, type, recursion, depth, truncation, roles", proto)
    auth = f.login()
    (folder / ".netdisk-upload-u.part").touch()
    (folder / ".netdisk-download-u.part").touch()
    with closing(f.connect()) as conn:
        rows, summary = search(conn, dict(base, name=".part", recursive=True), auth)
        assert not rows and summary["skipped"] == "2", summary
    for proto in protocols:
        assert f.run("find", "--path", root, "--name", "alpha", "--recursive",
                     protocol=proto, expected=2) == nested
    print("PASS old and new UTF-8 lists, reserved paths omitted, partial exit status, keep-alive")
    link = root / "link"
    if sys.platform == "win32":
        import _winapi
        _winapi.CreateJunction(str(folder), str(link))
    else:
        link.symlink_to(folder, target_is_directory=True)
    with closing(f.connect()) as conn:
        rows, summary = search(conn, dict(base, recursive=True), auth)
        assert rows == nested and summary["skipped"] == "3"
        search(conn, dict(base, path=str(link)), auth, 403)
    for proto in protocols:
        assert f.run("find", "--path", root, "--name", "alpha", "--recursive",
                     protocol=proto, expected=2) == nested
    print("PASS link subtree skipped and link root denied")


def find_links(f, protocols, auth):
    root = f.root / "link-search"
    root.mkdir()
    folder = root / "sub"
    folder.mkdir()
    plain = folder / "test.data"
    plain.touch()
    (root / "test.hard").hardlink_to(plain)
    (root / "test.link").symlink_to("sub/test.data")
    (root / "test.self").symlink_to("test.self")
    (root / "test.dir").symlink_to("sub", target_is_directory=True)
    if sys.platform == "win32":
        import _winapi
        _winapi.CreateJunction(str(folder), str(root / "test.junction"))
    base = dict(path=str(root), recursive=True, name="test", inspectLinks=True)
    with closing(f.connect()) as conn:
        search(conn, dict(base, type="symlink", inspectLinks=False), auth, 400)
        search(conn, dict(base, inspectLinks="true"), auth, 400)
        rows, end = search(conn, base, auth)
        assert end["skipped"] == "0" and len(rows) == (6 if sys.platform == "win32" else 5)
        if sys.platform == "win32":
            assert next(e for e in rows if e["fileName"] == "test.junction")["linkInfo"]["kind"] == "REPARSE_POINT"
        assert all("target" not in r["linkInfo"] for r in rows)
    for protocol in protocols:
        def find(*args, **kw):
            return f.run("find", "--path", root, "--name", "test", "--recursive",
                         *args, protocol=protocol, **kw)
        assert find("--inspect-links") == rows
        assert {e["fileName"] for e in find("--type", "symlink")} == {"test.self", "test.dir", "test.link"}
        hard = find("--type", "hardlinked")
        assert {e["fileName"] for e in hard} == {"test.data", "test.hard"}
        assert find("--inspect-links", "--type", "file") == hard
        assert len(find("--type", "hardlinked", "--limit", "1", expected=2)) == 1
    print("PASS link filters, no directory link traversal, paired hard links and result limit")


def rpc_checks(f, auth, root):
    import grpc
    from google.protobuf import message_factory

    service = file_service(f)
    method = service.methods_by_name["SearchFiles"]
    msg = message_factory.GetMessageClass(method.input_type)
    result = message_factory.GetMessageClass(method.output_type)
    credentials = grpc.ssl_channel_credentials(Path(f.env["SSL_CERT_FILE"]).read_bytes())
    metadata = (("authorization", "Bearer " + auth["Token"]),)
    with grpc.secure_channel(f"127.0.0.1:{f.rpc}", credentials) as channel:
        call = channel.unary_stream("/" + service.full_name + "/SearchFiles",
                                    request_serializer=msg.SerializeToString,
                                    response_deserializer=result.FromString)
        base = dict(path=str(root), name="文档")
        for extra, code in [({}, grpc.StatusCode.UNAUTHENTICATED), (dict(type=42), grpc.StatusCode.INVALID_ARGUMENT),
                            (dict(limit=0), grpc.StatusCode.INVALID_ARGUMENT), (dict(max_depth=65), grpc.StatusCode.INVALID_ARGUMENT),
                            (dict(path="root"), grpc.StatusCode.INVALID_ARGUMENT), (dict(path=str(root / "missing")), grpc.StatusCode.NOT_FOUND)]:
            try:
                list(call(msg(**{**base, **extra}), metadata=metadata if extra else (), timeout=12))
                raise AssertionError(extra)
            except grpc.RpcError as err:
                assert err.code() == code, (extra, err.code(), err.details())
        count = 0
        summary = None
        for part in call(msg(**base, limit=720), metadata=metadata, timeout=30):
            assert summary is None and len(part.files) <= 128 and part.ByteSize() <= 256 * 1024
            count += len(part.files)
            assert part.matched == count <= part.scanned
            if part.HasField("summary"):
                summary = part.summary
        assert count == 720 and summary and summary.truncated and summary.reason == summary.RESULT_LIMIT
        print("PASS gRPC validation, batch bounds and final summary")


def large(f, auth, protocols, root, signals):
    for i in range(1200, 99999):
        (root / f"文档{i:06}").touch()
    (root / "末尾-target.txt").touch()
    print("Created 100,000 entries", flush=True)
    data = dict(path=str(root), name="文档", limit=10000)
    with closing(f.connect()) as conn:
        rows, summary = search(conn, dict(data, name="no such name"), auth)
        assert not rows and summary["scanned"] == "100000" and summary["reason"] == "COMPLETED"
    for proto in protocols:
        assert len(f.run("find", "--path", root, "--name", "target", protocol=proto)) == 1
        row, = f.run("find", "--path", root, "--name", "target", "--inspect-links", protocol=proto)
        assert row["linkInfo"]["kind"] == "REGULAR"
        if signals:
            interrupt(f, root, proto, "find", "--name", "文档", "--limit", "10000")
            interrupt(f, root, proto, "find", "--name", "文档", "--limit", "10000", "--inspect-links")
        print("PASS sparse search over 100,000 entries", proto)
    with ExitStack() as stalled:
        auth = f.login()
        for owner in range(4):
            token = auth
            if owner:
                status, body = request(f.connect, username=f"other{owner}", password=f.secret)
                assert status == 200
                token = {"Token": json.loads(body)["Token"], "username": f"other{owner}"}
            for _ in range(2):
                conn = stalled.enter_context(closing(f.connect()))
                conn.connect()
                conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
                conn.request("POST", "/service/file/search", json.dumps(data),
                             {"Content-Type": "application/json", **token})
                res = stalled.enter_context(closing(conn.getresponse()))
                assert res.status == 200, res.status
                assert json.loads(res.readline())["type"] == "file"
            with closing(f.connect()) as conn:
                search(conn, data, token, 503)
                assert query(conn, "info", {"path": str(root)}, token)["isDirectory"]
            if not owner and "grpc" in protocols:
                f.run("find", "--path", root, "--name", "target", protocol="grpc", expected=1)
        f.run("find", "--path", root, "--name", "target", user="admin", expected=1)
    until = time.monotonic() + 15
    while True:
        with closing(f.connect()) as conn:
            conn.request("POST", "/service/file/search", json.dumps(dict(data, limit=1)),
                         {"Content-Type": "application/json", **auth})
            res = conn.getresponse()
            body = res.read()
            if res.status == 200:
                assert json.loads(body.splitlines()[-1])["matched"] == "1"
                break
            assert res.status == 503 and time.monotonic() < until
            time.sleep(.05)
    print("PASS shared per-user and global search quotas, independent stat, recovery")


def run(args):
    with tempfile.TemporaryDirectory(prefix="find-") as home:
        exe = args.exe.resolve()
        f = Files(Path(home), exe, exe, args.grpc)
        with closing(sqlite3.connect(f.root / "users.db")) as db:
            db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
            for i in range(1, 4):
                db.execute("INSERT INTO users VALUES(?,?,?,0)", (i+2, f"other{i}", f.secret))
            db.commit()
        root = f.root / "many"
        root.mkdir()
        for i in range(1200):
            (root / f"文档{i:06}").touch()
        protocols = ["http", "grpc"] if args.grpc else ["http"]
        with process(f.base, f.root):
            basic(f, protocols, f.login())
            find_links(f, protocols, f.login())
            if args.grpc:
                rpc_checks(f, f.login(), root)
            if args.large:
                large(f, f.login(), protocols, root, args.signals)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--large", action="store_true")
    parser.add_argument("--signals", action="store_true")
    run(parser.parse_args())
