"""Exercise netdisk ls/stat and the corresponding TLS query endpoints on loopback."""
import argparse
from contextlib import ExitStack, closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import signal
import socket
import sqlite3
import ssl
import subprocess
import tempfile
from threading import Thread
import time

from native_upload import Fixture
from server import process

LIMIT = 256 * 1024


class Files(Fixture):
    def args(self, op, *args, protocol=None, user="user"):
        cmd = [self.cli, op, "--server", self.origin, "--username", user, "--password-stdin"]
        if protocol:
            cmd.extend(["--protocol", protocol])
        if protocol == "grpc":
            cmd.extend(["--grpc-port", str(self.rpc)])
        return [*cmd, *args]

    def run(self, op, *args, user="user", protocol=None, expected=0):
        cmd = self.args(op, *args, user=user, protocol=protocol)
        proc = subprocess.run(cmd, cwd=self.root, env=self.env, input=self.secret + "\n",
                              text=True, encoding="utf-8", capture_output=True, timeout=60)
        assert self.secret not in proc.stderr + proc.stdout
        assert proc.returncode == expected, (cmd, proc.returncode, proc.stderr[-500:], proc.stdout[-250:])
        return [json.loads(line) for line in proc.stdout.splitlines()]


def query(conn, op, data, auth, expected=200):
    conn.request("POST", "/service/file/" + op, json.dumps(data),
                 {"Content-Type": "application/json", **auth})
    res = conn.getresponse()
    body = res.read()
    assert res.status == expected, (op, data, res.status, body[:200])
    if expected != 200:
        return
    if op == "list":
        assert res.chunked and res.getheader("Content-Type") == "application/x-ndjson"
        assert body.endswith(b"\n")
        lines = [json.loads(line) for line in body.splitlines()]
        end = lines.pop()
        assert end == {"end": True, "count": str(len(lines))}
        return lines
    return json.loads(body)


def check_http(f, folder):
    path = {"path": str(folder)}
    auth = f.login()
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        caps = json.load(conn.getresponse())
        assert caps["listFiles"] and caps["getFileInfo"]
        for op in ["list", "info"]:
            query(conn, op, path, {}, 401)
            for invalid in [{}, {"path": 42}, {"path": ""}, {"path": "relative"},
                            {"path": "a\0b"}, {**path, "extra": 1}]:
                query(conn, op, invalid, auth, 400)
            query(conn, op, {"path": str(folder / "missing")}, auth, 404)
            query(conn, op, {"path": str(folder / ".netdisk-upload-stage.part")}, auth, 403)
        query(conn, "info", {"path": "root"}, auth, 400)
        assert query(conn, "list", {"path": str(folder / "empty")}, auth) == []
        actual = query(conn, "list", path, auth)
        old = query(conn, "listFiles", path, auth)
        assert len(actual) == len(old) == 3
        for row in actual:
            original, = [v for v in old if v["absolutePath"] == row["absolutePath"]]
            assert original["fileName"] == row["fileName"]
            assert original["isDirectory"] == row["isDirectory"]
            assert str(original["lastModified"]) == row["lastModifiedMs"]
            assert row["fileSize"] == (str(original["fileSize"]) if original["fileSizeAvailable"] else None)
            request = {"path": row["absolutePath"]}
            detail = query(conn, "info", request, auth)
            assert detail["isRegularFile"] == query(conn, "checkFileExists", request, auth)
    print("PASS HTTPS authorization, error statuses, keep-alive, legacy file listing and attributes")


def check_links(f, grpc):
    root = f.root / "链接属性"
    root.mkdir()
    real = root / "实际文件.txt"
    real.write_bytes(b"x" * 377)
    alias, copy = root / "hard", root / "copy"
    alias.hardlink_to(real)
    copy.write_bytes(real.read_bytes())
    target = root / "sub"
    target.mkdir()
    (target / "empty").touch()
    (root / "relative").symlink_to(real.name)
    (root / "missing").symlink_to("absent")
    (root / "absolute").symlink_to(real)
    (root / "self").symlink_to("self")
    (root / "hidden").symlink_to(".netdisk-download-x.part")
    (root / "dir").symlink_to("sub", target_is_directory=True)
    (root / ".netdisk-upload-x.part").touch()
    # The executable is a private fixture copy. Ordinary queries do not create this database.
    database = f.root / "bin" / "uploads.db"
    database.touch(exist_ok=False)
    (root / "db-alias").hardlink_to(database)
    auth = f.login()
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        assert json.load(conn.getresponse())["fileLinks"] == dict(version=1, inspect=True, compare=True)
        req = dict(path=str(root), inspectLinks=True)
        for op in ("list", "info"):
            query(conn, op, req, {}, 401)
            query(conn, op, dict(req, inspectLinks=1), auth, 400)
        query(conn, "list", dict(req, sameFileAs=str(real)), auth, 400)
        query(conn, "info", dict(path=str(real), sameFileAs=str(alias)), auth, 400)
        query(conn, "info", dict(req, path=str(real), sameFileAs=str(root / "db-alias")), auth, 403)
        query(conn, "info", dict(req, path=str(real), sameFileAs=str(root / "relative")), auth, 412)
        rows = query(conn, "list", req, auth)
        indexed = {r["fileName"]: r["linkInfo"] for r in rows}
        assert set(indexed) == {real.name, "hard", "copy", "sub", "relative", "missing",
                                "absolute", "self", "hidden", "dir"}, indexed
        assert indexed["hard"] == indexed[real.name] == dict(kind="REGULAR", hardLinkCount="2")
        assert indexed["relative"] == indexed["dir"] == dict(kind="SYMBOLIC_LINK")
        for name, text in [("absolute", None), ("hidden", None), ("missing", "absent"), ("self", "self")]:
            item = query(conn, "info", dict(req, path=str(root / name)), auth)
            assert item["linkInfo"].get("target") == text and item["fileSize"] is None, item
    for protocol in (["http", "grpc"] if grpc else ["http"]):
        def run(op, path, *args, **kw):
            return f.run(op, "--path", path, *args, protocol=protocol, **kw)
        flag = "--inspect-links"
        assert run("ls", root, flag) == rows
        assert run("ls", root / "sub", flag)[0]["fileSize"] == "0"
        assert "linkInfo" not in run("stat", real)[0]
        link, = run("stat", root / "relative", flag, user="admin")
        assert link["linkInfo"] == dict(kind="SYMBOLIC_LINK", target=real.name)
        assert not link["isRegularFile"] and not link["isDirectory"]
        assert run("stat", real, "--same-file-as", alias)[0]["sameFile"] is True
        assert run("stat", real, "--same-file-as", copy)[0]["sameFile"] is False
        run("stat", real, "--same-file-as", root / "relative", expected=1)
        run("stat", root / "dir" / "empty", flag, expected=1)
        run("stat", root / "db-alias", flag, expected=1)
        run("stat", real, "--same-file-as", root / "db-alias", expected=1)
        assert run("ls", root / "dir", flag)[0]["linkInfo"]["kind"] == "SYMBOLIC_LINK"
    # A previous listing is not a snapshot. Re-query the same name after replacing the entry.
    changed = root / "changed"
    changed.hardlink_to(real)
    auth = f.login()
    with closing(f.connect()) as conn:
        request = dict(path=str(changed), sameFileAs=str(real), inspectLinks=True)
        assert query(conn, "info", request, auth)["sameFile"]
        copy.replace(changed)
        assert not query(conn, "info", request, auth)["sameFile"]
        changed.unlink()
        query(conn, "info", request, auth, 404)
        changed.symlink_to(real.name)
        query(conn, "info", request, auth, 412)
        assert query(conn, "info", dict(path=str(changed), inspectLinks=True), auth)["linkInfo"]["target"] == real.name
    print("PASS no-follow listing, stat, hard-link identity, replacement, deletion and protected entries")


def check_clients(f, grpc):
    folder = f.root / "query"
    (folder / "empty").mkdir(parents=True)
    (folder / "zero").touch()
    leaf = folder / "资料 +%20.txt"
    with leaf.open("wb") as stream:
        stream.truncate(2**32 + 377)
    for prefix in ("upload", "download"):
        (folder / f".netdisk-{prefix}-stage.part").touch()
    check_http(f, folder)
    f.call("ls", secret="bad-password", error=True)
    f.call("stat", error=True)
    f.call("ls", "--grpc-port", "65536", error=True)
    f.call("ls", "--protocol", "invalid", error=True)
    if not grpc:
        error = f.call("ls", "--protocol", "grpc", "--grpc-port", "8444", error=True)
        assert "without gRPC" in error, error
    reference = None
    for protocol in (["http", "grpc"] if grpc else ["http"]):
        def call(op, *args, **kwargs):
            return f.run(op, *args, protocol=protocol, **kwargs)

        roots = call("ls")
        assert roots and all(item["absolutePath"] for item in roots)
        assert {x["absolutePath"] for x in roots} == {
            x["absolutePath"] for x in call("ls", "--path", "root")}
        if os.name == "nt":
            drive, = call("stat", "--path", f.root.drive)
            assert drive["isDirectory"] and not drive["isRegularFile"]
        rows = call("ls", "--path", folder)
        assert len(rows) == 3
        entries = {row["fileName"]: row for row in rows}
        assert set(entries) == {"zero", "empty", leaf.name}
        assert entries["zero"]["fileSize"] == "0" and entries["empty"]["fileSize"] is None
        assert entries[leaf.name]["fileSize"] == str(2**32 + 377)
        assert call("ls", "--path", folder / "empty") == []
        assert call("ls", "--path", leaf) == [entries[leaf.name]]
        assert sorted(call("ls", "--path", folder, user="admin"), key=str) == sorted(rows, key=str)
        for name, row in entries.items():
            info, = call("stat", "--path", folder / name, user="admin")
            assert info.pop("isRegularFile") == (name != "empty")
            assert info == row, (info, row)
        for bad in ["relative", folder / "missing", folder / ".netdisk-download-stage.part"]:
            for op in ["ls", "stat"]:
                assert call(op, "--path", bad, expected=1) == []
        if reference is not None:
            assert reference == entries
        reference = entries
        print("PASS root, Chinese, empty directory, zero and >4 GiB, roles, hidden stages,", protocol)
    assert not f.state.exists()
    return folder


def interrupt(f, folder, protocol, op="ls", *args):
    cmd = f.args(op, "--path", folder, *args, protocol=protocol)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, stdout=subprocess.PIPE, creationflags=flags) as child:
        child.stdin.write((f.secret + "\n").encode())
        child.stdin.close()
        child.stdin = None
        try:
            assert json.loads(child.stdout.readline())["fileSize"] == "0"
            child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            # Drain the pipe so an output batch can complete while cancellation is pending.
            _, error = child.communicate(timeout=15)
            assert child.returncode == 130, (child.returncode, error[-300:])
        finally:
            if child.poll() is None:
                child.kill()


def many(f, args, folder):
    large = f.root / "large"
    large.mkdir()
    names = {"目录" * 34 + str(i) for i in range(10000)}
    for name in names:
        (large / name).touch()
    reference = None
    for protocol in (["http", "grpc"] if args.grpc else ["http"]):
        if args.signals:
            interrupt(f, large, protocol)
            interrupt(f, large, protocol, "ls", "--inspect-links")
            assert f.run("ls", "--path", folder / "empty", protocol=protocol) == []
        rows = f.run("ls", "--path", large, protocol=protocol)
        entries = {row["fileName"]: row for row in rows}
        assert len(rows) == len(names) and entries.keys() == names
        assert all(row["fileSize"] == "0" for row in rows)
        if reference is not None:
            assert entries == reference
        reference = entries
        inspected = f.run("ls", "--path", large, "--inspect-links", protocol=protocol)
        assert {r["fileName"] for r in inspected} == names and len(inspected) == len(names)
        assert all(r["linkInfo"] == {"kind": "REGULAR", "hardLinkCount": "1"} for r in inspected)
        print("PASS 10,000 UTF-8 entries, streamed and checked,", protocol)
    return large


def batch_limits(f, args, short):
    # Make each path exceed 2 KiB in UTF-8, while keeping components below 255 bytes.
    deep = f.root
    for _ in range(10):
        deep /= "文" * 70
    deep.mkdir(parents=True)
    names = {str(i) for i in range(270)}
    for name in names:
        (deep / name).touch()

    def first_batch(path):
        with closing(f.connect()) as conn:
            conn.request("POST", "/service/file/list", json.dumps({"path": str(path)}),
                         {"Content-Type": "application/json", **f.login()})
            with closing(conn.getresponse()) as res:
                assert res.status == 200 and res.chunked
                # Inspect actual HTTP/1.1 framing before http.client removes chunk boundaries.
                size = int(res.fp.readline(), 16)
                assert 0 < size <= LIMIT
                data = res.fp.read(size)
                assert data.endswith(b"\n") and res.fp.read(2) == b"\r\n"
                return size, len([json.loads(line) for line in data.splitlines()])

    assert first_batch(short)[1] == 128
    size, count = first_batch(deep)
    assert 250 * 1024 < size <= LIMIT and 0 < count < 128, (size, count)
    for protocol in (["http", "grpc"] if args.grpc else ["http"]):
        rows = f.run("ls", "--path", deep, protocol=protocol)
        assert len(rows) == len(names) and {row["fileName"] for row in rows} == names
    print("PASS HTTP batch caps by count and bytes, long path batch", size, count)


def stalled(f, stack, auth, folder, op="list"):
    conn = stack.enter_context(closing(f.connect()))
    conn.connect()
    conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    data = {"path": str(folder)}
    if op == "search":
        data.update(name="目录", limit=10000)
    conn.request("POST", "/service/file/" + op, json.dumps(data),
                 {"Content-Type": "application/json", **auth})
    response = stack.enter_context(closing(conn.getresponse()))
    assert response.status == 200, response.status
    first = json.loads(response.readline())
    assert (first["file"] if op == "search" else first)["fileSize"] == "0"


def limits(f, lifecycle, folder):
    from work_modes import command
    with process([lifecycle], f.root) as server:
        assert command(server, f"{f.origin.rsplit(':', 1)[1]} 0 3") == "ready"
        auth = f.login()
        with ExitStack() as clients:
            for _ in range(32):
                stalled(f, clients, auth, folder)
            with closing(f.connect()) as conn:
                query(conn, "list", {"path": "root"}, auth, 503)
            # A stalled writer holds a cursor, never a file worker permit.
            with closing(f.connect()) as conn:
                assert query(conn, "info", {"path": str(folder)}, auth)["isDirectory"]
        until = time.monotonic() + 10
        while True:
            with closing(f.connect()) as conn:
                conn.request("POST", "/service/file/list", '{"path":"root"}', auth)
                response = conn.getresponse()
                body = response.read()
                if response.status == 200:
                    assert json.loads(body.splitlines()[-1])["end"]
                    break
                assert response.status == 503 and time.monotonic() < until
                time.sleep(.05)
        with ExitStack() as clients:
            stalled(f, clients, auth, folder)
            stalled(f, clients, auth, folder, "search")
            server.stdin.write("stop\n")
            server.stdin.flush()
            assert server.wait(timeout=10) == 0
    print("PASS 32 stalled HTTPS listings, overload, independent stat, recovery and active list/search stop")


def file_service(f):
    from google.protobuf import descriptor_pb2, descriptor_pool

    descriptor = f.root / "files.pb"
    proto = Path(__file__).resolve().parents[1] / "proto"
    subprocess.run(["protoc", "-I", proto, "--descriptor_set_out=" + str(descriptor),
                    "netdisk/transfer/v1/transfer.proto"], check=True)
    schema = descriptor_pb2.FileDescriptorSet.FromString(descriptor.read_bytes())
    return descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]


def grpc_faults(f):
    import grpc
    from concurrent.futures import ThreadPoolExecutor
    from google.protobuf import message_factory

    service = file_service(f)
    response = message_factory.GetMessageClass(service.methods_by_name["ListFiles"].output_type)
    record = dict(file_name="sample", absolute_path="/sample", file_size=0)
    mode = "late-error"

    def stream(request, context):
        if mode == "empty-batch":
            yield response()
        elif mode == "too-many":
            yield response(files=[record] * 129)
        elif mode == "too-large":
            yield response(files=[dict(absolute_path="/" + "a" * LIMIT)])
        else:
            yield response(files=[record])
            if mode == "late-error":
                context.abort(grpc.StatusCode.INTERNAL, "listing interrupted")

    search = message_factory.GetMessageClass(service.methods_by_name["SearchFiles"].output_type)

    def matches(request, context):
        yield search(files=[record], scanned=3, matched=1)
        if mode == "missing":
            return
        end = search(scanned=4, matched=1, summary=dict(reason=1))
        if mode == "wrong-count":
            end.matched = 2
        yield end
        if mode == "duplicate":
            yield end
        if mode == "late-error":
            context.abort(grpc.StatusCode.INTERNAL, "search interrupted")

    rpc = grpc.server(ThreadPoolExecutor(max_workers=2))
    handler = grpc.unary_stream_rpc_method_handler(stream, response_serializer=response.SerializeToString)
    rpc.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(
        service.full_name, {"ListFiles": handler, "SearchFiles": grpc.unary_stream_rpc_method_handler(
            matches, response_serializer=search.SerializeToString)}),))
    pair = ((f.root / "grpc-test-key.pem").read_bytes(), Path(f.env["SSL_CERT_FILE"]).read_bytes())
    f.rpc = rpc.add_secure_port("127.0.0.1:0", grpc.ssl_server_credentials((pair,)))
    rpc.start()
    try:
        rows = f.run("ls", protocol="grpc", expected=1)
        assert len(rows) == 1 and rows[0]["fileName"] == "sample"
        for mode in ["empty-batch", "too-many", "too-large"]:
            assert f.run("ls", protocol="grpc", expected=1) == []
        mode = "complete"
        assert f.run("ls", protocol="grpc") == rows
        for mode in ("missing", "wrong-count", "duplicate", "late-error", "complete"):
            assert f.run("find", "--path", str(f.root), "--name", "sample", protocol="grpc",
                         expected=0 if mode == "complete" else 1) == rows
        print("PASS gRPC final error after data, search summary checks, invalid batches and retry")
    finally:
        rpc.stop(0).wait()


def faults(f, grpc):
    item = dict(fileName="测试", absolutePath="/测试", isDirectory=False,
                fileSize=str(2**63 + 1), lastModifiedMs="1")
    record = json.dumps(item, ensure_ascii=False).encode() + b"\n"
    end = b'{"end":true,"count":"1"}\n'
    body = record + end
    finish = True

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            self.send_response(200)
            if self.path == "/login":
                token = b'{"loginStatus":"success","Token":"local-test"}'
                self.send_header("Content-Length", str(len(token)))
                self.end_headers()
                self.wfile.write(token)
                return
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.close_connection = True
            try:
                # Split a UTF-8 code point and put several records in a single chunk.
                split = record.index("测".encode()) + 1
                for part in [body[:split], body[split:]]:
                    if part:
                        self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
                if finish:
                    self.wfile.write(b"0\r\n\r\n")
            except OSError:
                pass

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        f.origin = f"https://127.0.0.1:{server.server_port}"
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            assert f.run("ls") == [item]
            for body in [b"", record, record + end[:-1], record + end + end,
                         record + end + record, end, record + b"{}\n", b"x" * LIMIT,
                         record.replace(item["fileSize"].encode(), b"99999999999999999999") + end]:
                f.run("ls", expected=1)
            body = record + end
            finish = False
            f.run("ls", expected=1)
            finish = True
            assert f.run("ls") == [item]
            print("PASS HTTPS split UTF-8, uint64, count, truncation, trailing data, size cap and retry")
            result = json.dumps(dict(type="file", file=item), ensure_ascii=False).encode() + b"\n"
            end = b'{"type":"end","scanned":"2","matched":"1","skipped":"0","reason":"COMPLETED","truncated":false}\n'
            args = ("find", "--path", str(f.root), "--name", "测")
            for body in [result, result + end + end, result + end + result,
                         result + end.replace(b'"matched":"1"', b'"matched":"2"'),
                         result + end.replace(b"false", b"true")]:
                f.run(*args, expected=1)
            body = result + end
            finish = False
            f.run(*args, expected=1)
            finish = True
            assert f.run(*args) == [item]
            print("PASS HTTPS search split UTF-8, summary checks, truncated chunks and retry")
            if grpc:
                grpc_faults(f)
        finally:
            server.shutdown()
            thread.join(timeout=5)


def run(args):
    with tempfile.TemporaryDirectory() as directory:
        exe = args.exe.resolve()
        f = Files(Path(directory), exe, exe, args.grpc)
        with closing(sqlite3.connect(f.root / "users.db")) as db:
            db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
            db.commit()
        with process(f.base, f.root):
            f.login()
            folder = check_clients(f, args.grpc)
            check_links(f, args.grpc)
            large = many(f, args, folder)
            batch_limits(f, args, large)
        if args.lifecycle:
            limits(f, args.lifecycle.resolve(), large)
        faults(f, args.grpc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--signals", action="store_true")
    run(parser.parse_args())
