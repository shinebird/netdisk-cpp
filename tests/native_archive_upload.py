"""Native archive upload, streaming commit and publication over real loopback TLS."""
import argparse
import base64
from contextlib import closing
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import io
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import ssl
import subprocess
import tarfile
import tempfile
import threading
import time
from urllib.parse import quote

from native_upload import Fixture
from resumable_upload import protocol
from server import process

ENDPOINT = "/service/file/upload/archive"
MIB = 1024 * 1024


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def archive(*items):
    output = io.BytesIO()
    with tarfile.open(mode="w", fileobj=output) as tar:
        for name, data in items:
            member = tarfile.TarInfo(name)
            if data is None:
                member.type = tarfile.SYMTYPE
                member.linkname = "sibling"
            else:
                member.size = len(data)
            tar.addfile(member, None if data is None else io.BytesIO(data))
    # The reader may finish before the last network byte.
    return output.getvalue() + bytes(377)


def begin(conn, auth, root, **extra):
    conn.putrequest("POST", ENDPOINT)
    encoded = base64.b64encode(quote(str(root), safe="").encode()).decode()
    headers = {**auth, "Content-Type": "application/octet-stream", "Transfer-Encoding": "chunked",
               "Netdisk-Archive-Directory": encoded, "Netdisk-Archive-Method": "tar",
               "Trailer": "Content-Digest", **extra}
    for key, value in headers.items():
        conn.putheader(key, value)
    conn.endheaders()
    if "Expect" in extra:
        response = b""
        while not response.endswith(b"\r\n\r\n"):
            block = conn.sock.recv(1024)
            assert block
            response += block
        assert response.startswith(b"HTTP/1.1 100 Continue"), response


def send(conn, data):
    conn.send(b"%x\r\n" % len(data) + data + b"\r\n")


def end(conn, digest, count=1):
    field = b"Content-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n"
    conn.send(b"0\r\n" + field * count + b"\r\n")
    response = conn.getresponse()
    return response.status, response.read()


def wait_for(check):
    until = time.monotonic() + 5
    while not check():
        assert time.monotonic() < until, "Upload state did not settle"
        time.sleep(.01)


def contract(f):
    auth = f.login()
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        caps = json.loads(conn.getresponse().read())
        assert caps["uploadArchive"] and caps["batchUploadArchive"] and len(caps["download"]) == 23
    root = f.root / "wire"
    root.mkdir()
    target = root / "note"
    old = b"previous"
    target.write_bytes(old)
    body = archive(("note", b"updated"))
    digest = hashlib.sha256(body).digest()
    confirmed = {"Netdisk-Archive-Confirmed": "true"}

    def post(status, payload=body, headers=auth, checksum=None, copies=1, **options):
        with closing(f.connect()) as conn:
            begin(conn, headers, root, **options)
            send(conn, payload)
            code, data = end(conn, checksum or hashlib.sha256(payload).digest(), copies)
            assert code == status, (code, data[:200], status)

    for headers, status, extras in [({}, (401, 403), {}), (auth, (400,), {"Netdisk-Archive-Level": "bad"})]:
        with closing(f.connect()) as conn:
            begin(conn, headers, root, **extras)
            response = conn.getresponse()
            assert response.status in status, response.status
            response.read()
    post(409)
    post(400, copies=0, **confirmed)
    post(400, copies=2, **confirmed)
    post(400, payload=body[:514], **confirmed)
    post(422, checksum=hashlib.sha256(body[:-377]).digest(), **confirmed)
    for name, value in [("note", b"duplicate"), ("../escape", b"escape"),
                        ("link", None), (".netdisk-upload-hidden.part", b"private")]:
        post(400, archive(("note", b"new"), (name, value)), **confirmed)
    assert not (f.root / "escape").exists()
    assert list(root.iterdir()) == [target] and target.read_bytes() == old
    with closing(f.connect()) as conn:
        begin(conn, auth, root, Expect="100-continue", **confirmed)
        large = archive(("note", os.urandom(MIB + 377)))
        send(conn, large[:-512])
        wait_for(lambda: list(root.glob("*.part")))
        assert target.read_bytes() == old
    wait_for(lambda: not list(root.glob("*.part")))
    assert target.read_bytes() == old
    with closing(f.connect()) as conn:
        conn.connect()
        sock = conn.sock
        conn.auto_open = 0  # A transparent reconnect would hide a broken keep-alive.
        for _ in range(2):
            begin(conn, auth, root, Expect="100-continue", **confirmed)
            for block in [body[:1], body[1:-377], body[-377:]]:
                send(conn, block)
            code, reply = end(conn, digest)
            assert code == 200, (code, reply)
            assert conn.sock is sock
            result = json.loads(reply)
            assert result["sha256"] == digest.hex() and int(result["archiveSize"]) == len(body)
            assert result["state"] == "COMMITTED" and target.read_bytes() == b"updated"
    print("PASS HTTPS digest, boundaries, staging, conflict, disconnect, retry and connection reuse")
    return caps["download"]


def grpc_contract(f):
    import grpc

    def staged_archive(value):
        # Some libarchive builds read ahead before exposing the first entry.
        # Supply sufficient tar padding for these two pre-EOF observations.
        payload = archive(("hello", value))
        return payload[:-377].ljust(160 * 1024, b"\0") + payload[-377:]

    root = f.root / "grpc"
    body = archive(("hello", b"test"))
    digest = hashlib.sha256(body).digest()
    h = dict(header=dict(directory=str(root), method="tar"))
    chunk = dict(chunk=dict(data=body))
    commit = dict(commit=dict(archive_size=len(body), sha256=digest))
    rpc = protocol(f.root)
    with rpc(f.rpc, Path(f.env["SSL_CERT_FILE"]), f.login()["Token"]) as call:
        for messages in [[], [chunk], [h, h], [h, dict(chunk=dict(data=b""))],
                         [h, dict(chunk=dict(offset=1, data=body))],
                         [h, dict(chunk=dict(data=bytes(256 * 1024 + 1)))],
                         [h, chunk], [h, chunk, commit, chunk], [h, chunk, commit, commit],
                         [h, chunk, dict(commit=dict(archive_size=len(body), sha256=b"a"))],
                         [h, chunk, dict(commit=dict(archive_size=1, sha256=digest))]]:
            call("UploadArchive", messages, grpc.StatusCode.INVALID_ARGUMENT)
        call("UploadArchive", [h, chunk, dict(commit=dict(archive_size=len(body), sha256=bytes(32)))],
             grpc.StatusCode.DATA_LOSS)
        assert not list(root.iterdir())

        # Both transports target an absent name. Only the first complete upload can publish.
        competing = staged_archive(b"lost race")
        # Deliver a full HTTP receive block before waiting for staging without a final chunk.
        competing = competing[:-377].ljust(MIB, b"\0") + competing[-377:]
        with closing(f.connect()) as conn:
            begin(conn, f.login(), root, Expect="100-continue")
            send(conn, competing)
            wait_for(lambda: list(root.glob("*.part")))
            result = call("UploadArchive", [h, chunk, commit])
            assert result.sha256 == digest
            assert end(conn, hashlib.sha256(competing).digest())[0] == 409
            assert (root / "hello").read_bytes() == b"test" and not list(root.glob("*.part"))
            (root / "hello").unlink()

        padded = staged_archive(b"test")
        padded_digest = hashlib.sha256(padded).digest()

        def pending():
            yield h
            yield dict(chunk=dict(data=padded))
            yield dict(commit=dict(archive_size=len(padded), sha256=padded_digest))
            wait_for(lambda: list(root.glob("*.part")))
            assert not (root / "hello").exists()

        result = call("UploadArchive", pending())
        assert result.archive_size == len(padded) and result.sha256 == padded_digest
        assert result.file_count == 1 and result.extracted_size == 4
        assert (root / "hello").read_bytes() == b"test"
        call("UploadArchive", [h, chunk, commit], grpc.StatusCode.ALREADY_EXISTS)
    print("PASS gRPC sequence, sizes, offset, digest, commit, half-close and publication")


def interrupt(f, big, transport):
    cmd = f.args("upload", "--archive", "--source", big, "--method", "tar", protocol=transport)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stderr=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
                          creationflags=flags) as child:
        child.stdin.write(f.secret + "\n")
        child.stdin.close()
        try:
            for line in child.stderr:
                if line.startswith("{"):
                    progress = json.loads(line)
                    assert progress["size"] is None and "etaSeconds" not in progress
                    if progress.get("archiveBytes", 0) == 0:
                        continue
                    child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                    assert child.wait(timeout=15) == 130
                    break
            else:
                raise AssertionError("No upload progress")
        finally:
            if child.poll() is None:
                child.kill()
    wait_for(lambda: not list(f.destination.iterdir()))
    print("PASS cancellation and cleanup", transport)


def exercise(f, args):
    docs = f.root / "文档"
    nested = docs / "nested"
    nested.mkdir(parents=True)
    (docs / "empty").mkdir()
    (docs / "zero").touch()
    leaf = nested / "中文 +%20.bin"
    leaf.write_bytes(os.urandom(32768 + 377))
    (docs / ".netdisk-download-hidden.part").write_bytes(b"private")
    note = f.root / "readme.txt"
    note.write_bytes(b"readme")
    conflict = f.root / "elsewhere" / note.name
    conflict.parent.mkdir()
    conflict.write_bytes(b"conflict")
    expected = {"文档": None, "文档/nested": None, "文档/empty": None,
                "文档/zero": sha(docs / "zero"), "文档/nested/" + leaf.name: sha(leaf),
                note.name: sha(note)}
    big = f.root / "large.bin"
    big.write_bytes(os.urandom(16 * MIB + 377))
    with closing(sqlite3.connect(f.root / "users.db")) as conn, conn:
        conn.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    with process(f.base, f.root):
        profiles = contract(f)
        if args.grpc:
            grpc_contract(f)
        else:
            assert "without gRPC" in f.call("upload", "--archive", "--source", note,
                                            protocol="grpc", error=True)
        for transport in (["http", "grpc"] if args.grpc else ["http"]):
            def put(*options, error=False):
                return f.call("upload", "--archive", "--source", note, *options,
                              protocol=transport, error=error)

            for bad in [("--resume-mode", "required"), ("--method", "invalid"), ("--level", "42"),
                        ("--source", conflict), ("--source", f.root / "absent")]:
                put(*bad, error=True)
                assert not list(f.destination.iterdir()), bad
            f.call("upload", "--source", note, "--method", "zip", error=True)
            row, = put("--source", note)
            assert row["codec"] == "deflate" and row["fileCount"] == "1"
            dest = f.destination / note.name
            dest.write_bytes(b"old")
            put(error=True)
            assert dest.read_bytes() == b"old"
            put("--confirmed")
            assert sha(dest) == sha(note)
            dest.unlink()
            row, = f.call("upload", "--archive", "--source", docs / "empty", protocol=transport)
            assert row["fileCount"] == "0" and row["directoryCount"] == "1"
            (f.destination / "empty").rmdir()
            if os.name == "nt":
                # Hold the second destination open without delete sharing. Preflight can
                # identify both files, but Windows refuses the second replacement.
                other = f.root / "locked.txt"
                other.write_bytes(b"second")
                locked = f.destination / other.name
                locked.write_bytes(b"old")
                with locked.open("rb"):
                    reason = put("--source", other, "--method", "tar", "--confirmed", error=True)
                assert "Partial archive publication: 1" in reason, reason
                assert sha(dest) == sha(note) and locked.read_bytes() == b"old"
                assert not list(f.destination.glob("*.part"))
                dest.unlink()
                locked.unlink()
                print("PASS second publication failure with first file retained", transport)
            if args.signals:
                with big.open("ab") as out:
                    out.truncate(256 * MIB + 377)
                interrupt(f, big, transport)
                with big.open("ab") as out:
                    out.truncate(16 * MIB + 377)
            cmd = f.args("upload", "--archive", "--source", big, "--method", "tar",
                         protocol=transport)
            cmd[cmd.index("--username") + 1] = "admin"
            result = subprocess.run(cmd, input=(f.secret + "\n").encode(), env=f.env, cwd=f.root,
                                    capture_output=True, timeout=45)
            assert result.returncode == 0, result.stderr[-500:]
            assert json.loads(result.stdout)["protocol"] == transport
            assert sha(f.destination / big.name) == sha(big)
            (f.destination / big.name).unlink()
            for profile in profiles:
                options = ["--method", profile["method"], "--level", str(profile["defaultLevel"])]
                if profile["codec"]:
                    options += ["--codec", profile["codec"]]
                row, = put("--source", docs, *options)
                assert row["method"] == profile["method"] and row["codec"] == profile["codec"]
                assert row["state"] == "COMMITTED" and len(bytes.fromhex(row["sha256"])) == 32
                assert int(row["archiveSize"]) > 0 and int(row["extractedSize"]) == 32768 + 377 + 6
                assert row["fileCount"] == "3" and row["directoryCount"] == "3"
                tree = {p.relative_to(f.destination).as_posix(): None if p.is_dir() else sha(p)
                        for p in f.destination.rglob("*")}
                assert tree == expected, (row, tree)
                shutil.rmtree(f.destination / docs.name)
                dest.unlink()
                # Preserve both identically named files without including their siblings.
                row, = put("--relative-to", f.root, "--source", conflict, *options)
                assert row["fileCount"] == "2" and row["directoryCount"] == "0", row
                assert sha(dest) == sha(note)
                assert sha(f.destination / "elsewhere" / note.name) == sha(conflict)
                (f.destination / "elsewhere" / note.name).unlink()
                (f.destination / "elsewhere").rmdir()
                dest.unlink()
            assert not f.call("list") and not (f.root / "bin/uploads.db").exists()
            print("PASS 23 profiles, relative same-name files, tree hashes, empty entries, admin, overwrite, no tasks", transport)


def shutdown(f, lifecycle):
    """Hold two real archive inputs open across the server's stop request."""
    import grpc
    from work_modes import command

    rpc = protocol(f.root)
    body = archive(("pending", os.urandom(MIB + 377)))
    number = f.origin.rsplit(":", 1)[-1]
    for threads, action in [(1, "stop"), (3, "signal")]:
        with process([lifecycle], f.root) as child, closing(f.connect()) as conn:
            assert command(child, f"{number} {f.rpc} {threads}") == "ready"
            auth = f.login()
            begin(conn, auth, f.destination, Expect="100-continue")
            send(conn, body[:-377])
            wait_for(lambda: list(f.destination.glob("*.part")))
            root = f.root / "interrupted"
            triggered = threading.Event()

            def active():
                yield dict(header=dict(directory=str(root), method="tar"))
                for offset in range(0, MIB, 65536):
                    yield dict(chunk=dict(offset=offset, data=body[offset:offset + 65536]))
                wait_for(lambda: list(root.glob("*.part")))
                triggered.set()
                child.stdin.write(action + "\n")
                child.stdin.flush()
                child.wait(timeout=8)

            with rpc(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
                call("UploadArchive", active(), grpc.StatusCode.UNAVAILABLE)
            assert triggered.is_set() and child.wait(timeout=8) == 0
            assert not list(root.iterdir()) and not list(f.destination.iterdir())
            print("PASS active HTTPS and gRPC archive shutdown, cleanup and release", action)


def grpc_peer(f, mode, received, pause=None):
    import grpc
    from concurrent.futures import ThreadPoolExecutor
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

    schema = descriptor_pb2.FileDescriptorSet.FromString((f.root / "transfer.pb").read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]
    message = message_factory.GetMessageClass
    query = service.methods_by_name["GetCapabilities"]
    upload = service.methods_by_name["UploadArchive"]

    def caps(request, context):
        return message(query.output_type)(version=1, upload_archive=mode[0] != "old",
                                          download=[dict(method="tar")])

    def consume(requests, context):
        deadline = context.time_remaining()
        assert deadline is None or deadline > 7200
        assert next(requests).header.method == "tar"
        if mode[0] == "slow":
            pause(context)
        data = bytearray()
        commit = None
        for request in requests:
            assert commit is None
            if request.HasField("chunk"):
                assert request.chunk.offset == len(data) and 0 < len(request.chunk.data) <= 256 * 1024
                data.extend(request.chunk.data)
            else:
                commit = request.commit
        digest = hashlib.sha256(data).digest()
        assert commit.archive_size == len(data) and commit.sha256 == digest
        received.append(digest)
        if mode[0] == "committing":
            pause(context)
        if mode[0] == "lost":
            context.abort(grpc.StatusCode.UNAVAILABLE, "receipt lost")
        if mode[0] == "partial":
            context.abort(grpc.StatusCode.INTERNAL, "Partial archive publication: 1")
        return message(upload.output_type)(archive_size=len(data), extracted_size=377,
                                           file_count=2 if mode[0] == "count" else 1,
                                           sha256=bytes(32) if mode[0] == "digest" else digest)

    server = grpc.server(ThreadPoolExecutor(max_workers=2))
    handlers = {
        query.name: grpc.unary_unary_rpc_method_handler(
            caps, response_serializer=message(query.output_type).SerializeToString),
        upload.name: grpc.stream_unary_rpc_method_handler(
            consume, request_deserializer=message(upload.input_type).FromString,
            response_serializer=message(upload.output_type).SerializeToString)}
    server.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(service.full_name, handlers),))
    pair = ((f.root / "grpc-test-key.pem").read_bytes(), Path(f.env["SSL_CERT_FILE"]).read_bytes())
    f.rpc = server.add_secure_port("127.0.0.1:0", grpc.ssl_server_credentials((pair,)))
    server.start()
    return server


def receipts(f, grpc):
    mode, received = [None], []
    source = f.root / "payload"
    source.write_bytes(os.urandom(377))

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def reply(self, status=200, **fields):
            data = json.dumps(fields).encode()
            self.send_response(status)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            assert self.path == "/service/capabilities"
            self.reply(version=1, uploadArchive=mode[0] != "old",
                       download=[dict(method="tar", codec="", minLevel=0, maxLevel=0)])

        def do_POST(self):
            if self.path == "/login":
                self.rfile.read(int(self.headers["Content-Length"]))
                self.reply(loginStatus="success", Token="local-test")
                return
            assert self.path == ENDPOINT and self.headers["Expect"] == "100-continue"
            data = bytearray()
            while size := int(self.rfile.readline(), 16):
                data.extend(self.rfile.read(size))
                assert self.rfile.read(2) == b"\r\n"
            digest = hashlib.sha256(data).digest()
            assert self.rfile.readline() == b"Content-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n"
            assert self.rfile.readline() == b"\r\n"
            received.append(digest)
            if mode[0] == "lost":
                self.close_connection = True
            elif mode[0] == "partial":
                self.reply(500, state="PARTIAL", published="1")
            else:
                self.reply(state="COMMITTED", archiveSize=str(len(data)), extractedSize="377",
                           fileCount="2" if mode[0] == "count" else "1", directoryCount="0",
                           sha256="00" * 32 if mode[0] == "digest" else digest.hex())

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    with HTTPServer(("127.0.0.1", 0), Peer) as server:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        f.origin = f"https://127.0.0.1:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        rpc = None
        try:
            if grpc:
                rpc = grpc_peer(f, mode, received)
            for transport in (["http", "grpc"] if grpc else ["http"]):
                for scenario in ["old", "digest", "count", "lost", "partial", "ok"]:
                    mode[0] = scenario
                    received.clear()
                    result = f.call("upload", "--archive", "--method", "tar", "--source", source,
                                    protocol=transport, error=scenario != "ok")
                    assert len(received) == int(scenario != "old"), (scenario, transport, result)
                    if scenario == "ok":
                        assert result[0]["sha256"] == received[0].hex()
                    elif scenario == "partial":
                        assert "Partial archive publication: 1" in result, result
                print("PASS capability refusal, wire digest, bad, lost and partial receipts", transport)
        finally:
            if rpc:
                rpc.stop(0).wait()
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--signals", action="store_true")
    args = parser.parse_args()
    binary = args.exe.resolve()
    with tempfile.TemporaryDirectory() as folder:
        fixture = Fixture(Path(folder), binary, binary, args.grpc)
        exercise(fixture, args)
        if args.lifecycle and args.grpc:
            shutdown(fixture, args.lifecycle.resolve())
        receipts(fixture, args.grpc)
