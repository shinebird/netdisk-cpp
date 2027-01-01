"""Exercise the strict HTTP/gRPC archive contract and the unified native CLI."""
import argparse
from contextlib import closing
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import signal
import sqlite3
import ssl
import subprocess
import tempfile
import threading
import zipfile

from native_download import Downloads
from server import process

ENDPOINT = "/service/file/download/archive"
MIB = 1024 * 1024


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_tree(bsdtar, f, row, expected):
    archive = Path(row["path"])
    assert archive.parent == f.destination and row["state"] == "DOWNLOADED"
    assert row["sha256"] == sha(archive) and int(row["fileSize"]) == archive.stat().st_size
    with tempfile.TemporaryDirectory(dir=f.root) as folder:
        subprocess.run([bsdtar, "-xf", archive, "-C", folder], check=True, timeout=30)
        actual = {p.relative_to(folder).as_posix(): None if p.is_dir() else sha(p)
                  for p in Path(folder).rglob("*")}
        assert actual == expected, (row, actual)
    archive.unlink()


def contract(f, docs, note, conflict):
    auth = f.login()

    def post(body, status, headers=auth):
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT, body=json.dumps(body).encode(),
                         headers={**headers, "Content-Type": "application/json"})
            response = conn.getresponse()
            assert response.status in status, (response.status, body)
            return response.read()

    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        caps = json.loads(conn.getresponse().read())
        assert caps["downloadArchive"] and caps["batchDownloadArchive"]
    paths = [str(docs), str(note)]
    post({"paths": paths}, (401, 403), {})
    post({"paths": paths}, (400,), {**auth, "Range": "bytes=1-"})
    for fields in [{}, {"paths": []}, {"paths": ["relative"]}, {"paths": [34]},
                   {"paths": [str(note) + "\0"]}, {"paths": paths, "method": "unknown"},
                   {"paths": paths, "codec": "unknown"}, {"paths": paths, "level": 1000},
                   {"paths": paths, "level": 1.5}]:
        post(fields, (400,))
    post({"paths": [*paths, str(f.root / "absent")]}, (404,))
    post({"paths": [str(note), str(conflict)]}, (409,))
    reserved = f.root / ".netdisk-download-reserved.part"
    reserved.write_bytes(b"reserved")
    post({"paths": [str(reserved)]}, (403,))
    with closing(f.connect()) as conn:
        for _ in range(2):
            conn.request("POST", ENDPOINT, json.dumps({"paths": paths}), headers=auth)
            res = conn.getresponse()
            assert res.status == 200 and res.getheader("Transfer-Encoding") == "chunked"
            assert res.getheader("Netdisk-Archive-Method") == "zip"
            assert res.read().startswith(b"PK")
    print("PASS strict HTTP validation, permissions, duplicate names and keep-alive")
    assert len(caps["download"]) == 23
    return caps["download"]


def interrupt(f, big, protocol, *, extract=False):
    cmd = f.args("download", "--archive", "--source", big, "--method", "tar", protocol=protocol)
    if extract:
        cmd.append("--extract")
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
                    child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                    assert child.wait(timeout=15) == 130
                    break
            else:
                raise AssertionError("Archive transfer never started")
        finally:
            if child.poll() is None:
                child.kill()
    assert not list(f.destination.iterdir())
    print("PASS archive cancellation and cleanup", protocol)


def exercise(f, args):
    docs = f.root / "docs"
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
    expected = {"docs": None, "docs/nested": None, "docs/empty": None,
                "docs/zero": sha(docs / "zero"), "docs/nested/" + leaf.name: sha(leaf),
                note.name: sha(note)}
    relative = {**expected, "elsewhere": None, "elsewhere/readme.txt": sha(conflict)}
    big = f.root / "large.bin"
    big.write_bytes(os.urandom(9 * MIB + 377))
    with closing(sqlite3.connect(f.root / "users.db")) as conn, conn:
        conn.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    with process(f.base, f.root):
        profiles = contract(f, docs, note, conflict)
        if not args.grpc:
            assert "without gRPC" in f.call("download", "--archive", "--source", note,
                                            protocol="grpc", error=True)
        for protocol in (["http", "grpc"] if args.grpc else ["http"]):
            def get(*options, error=False):
                return f.call("download", "--archive", "--source", note, *options,
                              protocol=protocol, error=error)

            # A rejected resume attempt can initialize the task database.
            original = f.state
            f.state = f.root / f"resume-{protocol}"
            try:
                get("--resume-mode", "required", error=True)
                assert not list(f.destination.iterdir())
            finally:
                f.state = original

            for bad in [("--name", "../escape"), ("--method", "invalid"),
                        ("--level", "42"), ("--source", conflict),
                        ("--source", f.root / "absent"), ("--source", "relative")]:
                get(*bad, error=True)
                assert not list(f.destination.iterdir()), bad
            f.call("download", "--source", note, "--method", "zip", error=True)
            archive = f.destination / "files.zip"
            archive.write_bytes(b"old")
            get(error=True)
            get("--confirmed", "--sha256", "0" * 64, error=True)
            assert archive.read_bytes() == b"old" and list(f.destination.iterdir()) == [archive]
            row, = get("--confirmed", "--source", note)
            assert Path(row["path"]) == archive and row["codec"] == "deflate"
            with zipfile.ZipFile(archive) as z:
                assert z.namelist() == [note.name] and z.read(note.name) == b"readme"
            archive.unlink()
            cmd = f.args("download", "--archive", "--source", big, "--method", "tar", protocol=protocol)
            cmd[cmd.index("--username") + 1] = "admin"
            result = subprocess.run(cmd, input=(f.secret + "\n").encode(), env=f.env, cwd=f.root,
                                    capture_output=True, timeout=45)
            assert result.returncode == 0, result.stderr[-500:]
            check_tree(args.bsdtar, f, json.loads(result.stdout), {big.name: sha(big)})
            if args.signals:
                interrupt(f, big, protocol)
            for profile in profiles:
                options = ["--method", profile["method"], "--level", str(profile["defaultLevel"])]
                if profile["codec"]:
                    options += ["--codec", profile["codec"]]
                row, = get("--source", docs, "--source", note, "--name", "归档 +", *options)
                assert row["method"] == profile["method"] and row["codec"] == profile["codec"]
                assert Path(row["path"]).name.startswith("归档 +.")
                check_tree(args.bsdtar, f, row, expected)
                row, = get("--relative-to", f.root, "--source", conflict, "--source", docs,
                           "--source", conflict, *options)
                check_tree(args.bsdtar, f, row, relative)
            assert not list(f.destination.iterdir()) and not (f.state / "downloads.db").exists()
            print("PASS flat and relative layouts in all 23 profiles, tree hashes, empty entries, admin, overwrite and digest", protocol)


def grpc_peer(f, payload, mode):
    import grpc
    from concurrent.futures import ThreadPoolExecutor
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

    descriptor = f.root / "archive.pb"
    proto = Path(__file__).resolve().parents[1] / "proto"
    subprocess.run(["protoc", "-I", proto, "--descriptor_set_out=" + str(descriptor),
                    "netdisk/transfer/v1/transfer.proto"], check=True)
    schema = descriptor_pb2.FileDescriptorSet.FromString(descriptor.read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]
    method = service.methods_by_name["DownloadArchive"]
    response = message_factory.GetMessageClass(method.output_type)

    def send(request, context):
        remaining = context.time_remaining()
        if remaining is not None and remaining <= 2 * 60 * 60:
            context.abort(grpc.StatusCode.FAILED_PRECONDITION, "Unexpected archive deadline")
        header = response(header=dict(method="zip", codec="deflate", level=9, extension=".zip",
                                      relative_paths=mode[0] == "wrong-layout"))
        if mode[0] != "no-header":
            yield header
        if mode[0] == "duplicate":
            yield header
        if mode[0] == "empty":
            return
        yield response(chunk=dict(offset=int(mode[0] == "offset"), data=payload))
        if mode[0] == "late-error":
            context.abort(grpc.StatusCode.INTERNAL, "producer failed")

    server = grpc.server(ThreadPoolExecutor(max_workers=2))
    handler = grpc.unary_stream_rpc_method_handler(send, response_serializer=response.SerializeToString)
    server.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(
        service.full_name, {method.name: handler}),))
    pair = ((f.root / "grpc-test-key.pem").read_bytes(), Path(f.env["SSL_CERT_FILE"]).read_bytes())
    f.rpc = server.add_secure_port("127.0.0.1:0", grpc.ssl_server_credentials((pair,)))
    server.start()
    return server


def lock_stage(directory):
    """Make the real Windows write to the private stage fail without filling a disk."""
    import ctypes
    from ctypes import wintypes

    path, = directory.glob(".netdisk-download-*.part")
    dll = ctypes.WinDLL("kernel32", use_last_error=True)
    open_file = dll.CreateFileW
    open_file.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                          wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    open_file.restype = wintypes.HANDLE
    # Open for reading only and allow the downloader to remove its own temporary file.
    handle = open_file(str(path), 0x80000000, 7, None, 3, 0, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    handle = wintypes.HANDLE(handle)
    if not dll.LockFile(handle, 0, 0, 1, 0):
        error = ctypes.get_last_error()
        dll.CloseHandle(handle)
        raise ctypes.WinError(error)
    return lambda: dll.CloseHandle(handle)


def faults(f, grpc):
    # Send a valid ZIP in full before failing the transport. A matching digest is insufficient.
    source = f.root / "fault.zip"
    with zipfile.ZipFile(source, "w") as archive:
        archive.writestr("sample", b"x" * 377)
    payload = source.read_bytes()
    target = f.destination / "files.zip"
    mode = ["truncated"]
    locks = []

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            self.send_response(200)
            if self.path == "/login":
                body = b'{"loginStatus":"success","Token":"local-test"}'
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_header("Netdisk-Archive-Method", "zip")
            self.send_header("Netdisk-Archive-Codec", "store" if mode[0] == "codec" else "deflate")
            self.send_header("Netdisk-Archive-Level", "9")
            if mode[0] == "wrong-layout":
                self.send_header("Netdisk-Archive-Layout", "relative")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            if mode[0] == "locked":
                locks.append(lock_stage(f.destination))
            if mode[0] == "race":
                target.write_bytes(b"competing file")
            if mode[0] != "empty":
                self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")
            if mode[0] == "truncated":
                self.close_connection = True
            else:
                self.wfile.write(b"0\r\n\r\n")

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    with HTTPServer(("127.0.0.1", 0), Peer) as server:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        f.origin = f"https://127.0.0.1:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        rpc = None
        try:
            cases = {"http": ["truncated", "codec", "empty"]}
            if grpc:
                rpc = grpc_peer(f, payload, mode)
                cases["grpc"] = ["late-error", "no-header", "duplicate", "offset", "empty"]
            common = ("download", "--archive", "--source", source, "--sha256", sha(source))
            for protocol, failures in cases.items():
                target.write_bytes(b"original")
                failures.append("wrong-layout")
                for case in failures:
                    mode[0] = case
                    f.call(*common, "--confirmed", protocol=protocol, error=True)
                    assert target.read_bytes() == b"original" and list(f.destination.iterdir()) == [target]
                # Even when the decoder saw a complete file, an invalid terminal status
                # must keep the old destination and discard every staged file.
                member = f.destination / "sample"
                member.write_bytes(b"old")
                for case in failures:
                    mode[0] = case
                    f.call(*common, "--extract", "--confirmed", protocol=protocol, error=True)
                    assert member.read_bytes() == b"old" and not list(f.destination.glob("*.part"))
                mode[0] = "complete"
                extracted, = f.call(*common, "--extract", "--confirmed", protocol=protocol)
                assert extracted["sha256Verified"] and member.read_bytes() == b"x" * 377
                member.unlink()
                row, = f.call(*common, "--confirmed", protocol=protocol)
                assert target.read_bytes() == payload and row["sha256"] == sha(source)
                target.unlink()
                print("PASS malformed response, late failure, matching SHA-256 and cleanup", protocol)
            if os.name == "nt":
                mode[0] = "locked"
                target.write_bytes(b"prior")
                try:
                    error = f.call(*common, "--confirmed", error=True)
                    assert locks and "Local download file" in error, error
                finally:
                    for close in locks:
                        close()
                assert target.read_bytes() == b"prior" and list(f.destination.iterdir()) == [target]
                target.unlink()
                print("PASS local stage write failure, cleanup and preservation of prior archive")
            mode[0] = "race"
            f.call(*common, error=True)
            assert target.read_bytes() == b"competing file" and list(f.destination.iterdir()) == [target]
            print("PASS target created during transfer stays intact")
        finally:
            if rpc is not None:
                rpc.stop(0).wait(5)
            server.shutdown()
            thread.join(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("server", type=Path)
    parser.add_argument("bsdtar", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--signals", action="store_true")
    args = parser.parse_args()
    args.bsdtar = args.bsdtar.resolve()
    with tempfile.TemporaryDirectory() as temp:
        exe = args.server.resolve()
        f = Downloads(Path(temp), exe, exe, args.grpc)
        exercise(f, args)
        faults(f, args.grpc)
