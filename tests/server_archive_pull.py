"""Authenticated archive pull. All data and trust roots are local to this test."""
import argparse
from contextlib import closing, ExitStack
from http.client import HTTPSConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from queue import Queue
import secrets
import sqlite3
import ssl
import subprocess
import tempfile
from threading import Event
import time
from types import SimpleNamespace
from unittest.mock import patch

from local_tls import issue
from native_archive_download import sha
from native_archive_extract import digest, tar
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, port, process, request
from server_archive_grpc import post
from transfer_socks5 import serving
from work_modes import command


def wait(f, auth, task, state="SUCCEEDED"):
    for _ in range(240):
        item = post(f, auth, dict(taskId=task), 200, "status")
        if item["state"] not in ("RUNNING", "QUEUED", "STOPPING"):
            assert item["state"] == state, item
            return item
        time.sleep(.05)
    raise TimeoutError(task)


def mock_https(cert, key, payload, mode, pending, release):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def do_GET(self):
            assert self.path == "/service/capabilities" and self.headers.get("Token")
            body = json.dumps(dict(version=1, downloadArchive=mode[0] != "old",
                                   download=[dict(method="tar", codec="", minLevel=0, maxLevel=0)])).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            assert self.path == "/service/file/download/archive" and self.headers.get("Token")
            self.rfile.read(int(self.headers["Content-Length"]))
            action = mode[0]
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Netdisk-Archive-Method", "zip" if action == "header" else "tar")
            self.send_header("Netdisk-Archive-Codec", "")
            self.send_header("Netdisk-Archive-Level", "0")
            self.end_headers()
            if action == "header":
                self.close_connection = True
                return
            blob = payload[0]
            self.wfile.write(b"%x\r\n" % len(blob) + blob + b"\r\n")
            if action == "hold":
                pending.put(True)
                release.wait(30)
            if action in ("hold", "short"):
                self.close_connection = True
            else:
                self.wfile.write(b"0\r\n\r\n")

    server = ThreadingHTTPServer((HOST, 0), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    server.socket = ctx.wrap_socket(server.socket, server_side=True)
    return server


def mock_grpc(f, cert, key, payload, mode):
    import grpc
    from concurrent.futures import ThreadPoolExecutor
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

    schema = descriptor_pb2.FileDescriptorSet.FromString((f.root / "transfer.pb").read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]
    caps = message_factory.GetMessageClass(service.methods_by_name["GetCapabilities"].output_type)
    response = message_factory.GetMessageClass(service.methods_by_name["DownloadArchive"].output_type)

    def features(_, context):
        assert context.time_remaining() <= 61
        return caps(version=1, download_archive=mode[0] != "old", download=[dict(method="tar")])

    def stream(_, context):
        assert context.time_remaining() is None or context.time_remaining() > 7200
        header = response(header=dict(method="tar", extension=".tar"))
        if mode[0] != "missing":
            yield header
        if mode[0] == "duplicate":
            yield header
        yield response(chunk=dict(offset=int(mode[0] == "offset"), data=payload))
        if mode[0] == "late-error":
            context.abort(grpc.StatusCode.INTERNAL, "incomplete")

    server = grpc.server(ThreadPoolExecutor(max_workers=3))
    server.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(service.full_name, {
        "GetCapabilities": grpc.unary_unary_rpc_method_handler(features, response_serializer=caps.SerializeToString),
        "DownloadArchive": grpc.unary_stream_rpc_method_handler(stream, response_serializer=response.SerializeToString)
    }),))
    number = server.add_secure_port(HOST + ":0", grpc.ssl_server_credentials(((key.read_bytes(), cert.read_bytes()),)))
    server.start()
    return server, number


def failures(f, args, auth, base, cert, key):
    mode, pending, release = ["ok"], Queue(), Event()
    blob = [tar(("file", b"x" * 155000))]
    with ExitStack() as stack:
        http = stack.enter_context(serving(mock_https(cert, key, blob, mode, pending, release)))
        stack.callback(release.set)
        endpoints = {"http": http}
        if args.grpc:
            server, rpc = mock_grpc(f, cert, key, blob[0], mode)
            stack.callback(lambda: server.stop(0).wait(8))
            endpoints["grpc"] = rpc

        def job(data="http", **extra):
            task = secrets.token_hex(16)
            peer = dict(base, protocol=data, port=endpoints[data], **extra)
            return dict(taskId=task, destination=str(f.root / task), peerArchive=peer)

        def submit(body, status=202):
            return post(f, auth, body, status, "extract")

        for data in endpoints:
            for action in (["old", "header", "short"] if data == "http" else
                           ["old", "missing", "duplicate", "offset", "late-error"]):
                mode[0] = action
                body = job(data)
                wait(f, auth, submit(body)["taskId"], "FAILED")
                assert not list(Path(body["destination"]).glob("*")), action
            mode[0] = "ok"
            # This source supports ordinary archives only. Never retry as a flat selection.
            body = job(data)
            peer = body["peerArchive"]
            peer["tree"] = dict(basePath=str(f.root), paths=peer.pop("paths"))
            wait(f, auth, submit(body)["taskId"], "FAILED")
            assert not list(Path(body["destination"]).glob("*"))
            body = job(data, sha256=digest(blob[0]).upper())
            good = wait(f, auth, submit(body)["taskId"])
            assert good["archivePull"]["digestVerified"]
            assert good["archivePull"]["receipt"]["sha256"] == digest(blob[0])
            assert (Path(body["destination"]) / "file").stat().st_size == 155000
            body = job(data, sha256="00" * 32)
            failed = wait(f, auth, submit(body)["taskId"], "FAILED")
            assert failed["errorCode"] == "DIGEST_MISMATCH"
            assert not list(Path(body["destination"]).glob("*"))
        print("PASS malformed headers, incomplete stream, digest mismatch and verified short tail", list(endpoints))

        if os.name == "nt":
            # Deny replacement of the second file after the first one is published.
            blob[0] = tar(("first", b"new"), ("second", b"replace"))
            body = job(confirmed=True)
            dest = Path(body["destination"])
            dest.mkdir()
            blocked = dest / "second"
            blocked.write_bytes(b"old")
            with blocked.open("rb"):
                item = wait(f, auth, submit(body)["taskId"], "FAILED")
            assert item["errorCode"] == "PARTIAL_EXTRACTION" and item["archivePull"]["publishedFiles"] == "1"
            assert (dest / "first").read_bytes() == b"new" and blocked.read_bytes() == b"old"
            assert not list(dest.glob("*.part"))
            assert f.invoke("status", "--task", item["taskId"], protocol="grpc" if args.grpc else "http") == [item]
            print("PASS partial publication count, clean stage and original file retained")
        for bad in (tar(("../outside", b"unsafe")), tar(("link", None)), b"corrupt"):
            blob[0] = bad
            body = job()
            wait(f, auth, submit(body)["taskId"], "FAILED")
            assert not list(Path(body["destination"]).glob("*")) and not (f.root / "outside").exists()
        blob[0] = tar(("large", os.urandom(480000)))
        mode[0] = "hold"
        items = [job() for _ in range(6)]
        ids = [submit(item)["taskId"] for item in items]
        for _ in range(2):
            pending.get(timeout=12)
        submit(job(), 429)
        for _ in range(100):
            rows = [r for r in post(f, auth, {}, 200, "list")["tasks"] if r["taskId"] in ids]
            if sum(int(r["progress"]["processedBytes"]) > 0 for r in rows) == 2:
                break
            time.sleep(.04)
        assert sorted(r["state"] for r in rows) == ["QUEUED"] * 4 + ["RUNNING"] * 2
        assert sum(int(r["progress"]["processedBytes"]) > 0 for r in rows) == 2
        for r in sorted(rows, key=lambda x: x["state"]):
            if args.grpc:
                f.invoke("stop", "--task", r["taskId"], protocol="grpc")
            else:
                post(f, auth, dict(taskId=r["taskId"]), 200, "stop")
        for item in items:
            wait(f, auth, item["taskId"], "STOPPED")
            assert not list(Path(item["destination"]).glob("*"))
        if args.lifecycle:
            with process([args.lifecycle.resolve()], f.root) as child:
                number = port()
                assert command(child, f"{number} {port() if args.grpc else 0} 1") == "ready"
                tls = ssl.create_default_context(cafile=str(cert))
                other = SimpleNamespace(connect=lambda: HTTPSConnection(HOST, number, context=tls, timeout=6))
                status, raw = request(other.connect, password=f.secret)
                assert status == 200
                body = job()
                post(other, dict(username="user", Token=json.loads(raw)["Token"]), body, op="extract")
                pending.get(timeout=12)
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=12) == 0 and not list(Path(body["destination"]).glob("*"))
        release.set()
        mode[0] = "ok"
        wait(f, auth, submit(job())["taskId"])
        print("PASS unsafe archives, two concurrent decoders, four queued, overload, stop and reuse")


def expiry(f, auth, source, cert, key):
    """Use a short-lived source build and delay the encrypted body on loopback."""
    import base64
    import select
    import socket
    import socketserver

    home = f.root / "short"
    home.mkdir()
    other = Tasks(home, source, source, True)
    other.base[other.base.index("--tls-cert-chain") + 1] = cert
    other.base[other.base.index("--tls-private-key") + 1] = key
    payload = home / "data.bin"
    payload.write_bytes(os.urandom(12 * 1024 * 1024 + 377))
    paused = Queue()
    release = Event()

    class Delay(socketserver.BaseRequestHandler):
        def handle(self):
            count = 0
            try:
                with socket.create_connection((HOST, self.server.upstream), timeout=15) as remote:
                    while True:
                        readable, _, _ = select.select([remote, self.request], [], [], 20)
                        if not readable:
                            return
                        for stream in readable:
                            data = stream.recv(65536)
                            if not data:
                                return
                            if stream is remote:
                                count += len(data)
                                if count > 1024 * 1024 and not release.is_set():
                                    paused.put(self.server.upstream)
                                    release.wait(15)
                                self.request.sendall(data)
                            else:
                                remote.sendall(data)
            except OSError:
                return

    with ExitStack() as stack:
        stack.enter_context(process(other.base, home))
        http = int(other.origin.rsplit(":", 1)[1])
        ports = {}
        for protocol_name, number in (("http", http), ("grpc", other.rpc)):
            relay = socketserver.ThreadingTCPServer((HOST, 0), Delay)
            relay.daemon_threads = True
            relay.upstream = number
            ports[protocol_name] = stack.enter_context(serving(relay))
        stack.callback(release.set)
        tls = ssl.create_default_context(cafile=str(cert))
        for _ in range(100):
            try:
                status, raw = request(lambda: HTTPSConnection(HOST, http, context=tls, timeout=6),
                                      password=other.secret)
                break
            except ConnectionRefusedError:
                time.sleep(.05)
        else:
            raise TimeoutError("short-token source")
        assert status == 200
        token = json.loads(raw)["Token"]
        claims = json.loads(base64.urlsafe_b64decode(token.split(".")[1] + "=="))
        assert 3 <= claims["exp"] - claims["iat"] <= 10

        def pair(label):
            jobs = []
            for data, number in ports.items():
                peer = dict(protocol=data, host=HOST, port=number, username="user", token=token,
                            paths=[str(payload)], method="tar")
                dest = home / (label + data)
                task = dict(taskId=secrets.token_hex(16), destination=str(dest), peerArchive=peer)
                jobs.append((post(f, auth, task, op="extract")["taskId"], dest))
            return jobs

        active = pair("running")
        assert {paused.get(timeout=8) for _ in active} == {http, other.rpc}
        queued = pair("queued")
        for task, _ in queued:
            assert post(f, auth, dict(taskId=task), 200, "status")["state"] == "QUEUED"
        assert claims["exp"] > time.time()
        time.sleep(claims["exp"] - time.time() + .5)
        release.set()
        for task, dest in active:
            wait(f, auth, task)
            assert sha(dest / payload.name) == sha(payload)
        for task, dest in queued:
            assert wait(f, auth, task, "FAILED")["errorCode"] == "PEER_REJECTED"
            assert not list(dest.glob("*"))
        print("PASS HTTPS and gRPC bodies crossed token expiry, queued requests denied")


def exercise(f, args):
    root = f.root
    cert = Path(f.env["SSL_CERT_FILE"])
    key = root / "grpc-test-key.pem"
    src = root / "source"
    src.mkdir()
    peer_cert, peer_key = issue(src, "source")
    roots = root / "both.pem"
    roots.write_bytes(cert.read_bytes() + peer_cert.read_bytes())
    secret = secrets.token_hex(18)
    with closing(sqlite3.connect(src / "users.db")) as db, db:
        db.execute("CREATE TABLE users(id INTEGER PRIMARY KEY,username TEXT,password TEXT,auth INT)")
        db.execute("INSERT INTO users VALUES(1,'reader',?,0)", (secret,))
    with closing(sqlite3.connect(root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret,))
    http, rpc = port(), port()
    address = f"{HOST}:{http}"
    origin = "https://" + address
    peer = [f.base[0], "--listen-address", HOST, "--database-path", "users.db", "--threads", "2",
            "--http-port", str(http), "--tls-cert-chain", peer_cert, "--tls-private-key", peer_key]
    if args.grpc:
        peer.extend(["--grpc-port", str(rpc)])
    leaf = src / "清单;1.txt"
    leaf.write_bytes(os.urandom(377))
    folder = src / "照片"
    (folder / "空目录").mkdir(parents=True)
    (folder / "empty").touch()
    payload = folder / "data.bin"
    payload.write_bytes(os.urandom(1024 * 1024 + 377))
    with ExitStack() as stack:
        stack.enter_context(process(peer, src))
        stack.enter_context(process([*f.base, "--tls-ca-file", roots], root))
        auth = f.login()
        status, raw = request(f.connect, auth["Token"])
        caps = json.loads(raw)
        assert status == 200 and caps["backgroundArchivePull"] and caps["backgroundGrpcPull"] == args.grpc
        tls = ssl.create_default_context(cafile=str(peer_cert))
        status, raw = request(lambda: HTTPSConnection(HOST, http, context=tls, timeout=8),
                              username="reader", password=secret)
        assert status == 200
        token = json.loads(raw)["Token"]
        base = dict(protocol="http", host=HOST, port=http, username="reader", token=token,
                    paths=[str(leaf)], method="tar")
        dest = root / "invalid"
        body = dict(taskId=secrets.token_hex(16), destination=str(dest), peerArchive=base)
        post(f, {}, body, 401, "extract")
        for invalid in (dict(port=0), dict(port=65536), dict(host="user@localhost"), dict(host=address),
                        dict(protocol="ftp"), dict(paths=[]), dict(token="a\r\nb"), dict(sha256="00"),
                        dict(confirmed=1), dict(level=1), dict(proxy={}), dict(method="unknown")):
            post(f, auth, dict(body, peerArchive=dict(base, **invalid)), 400, "extract")
        for invalid in (dict(source=str(leaf)), dict(proxy={}), dict(destination="relative")):
            post(f, auth, dict(body, **invalid), 400, "extract")
        if args.grpc:
            import grpc
            with protocol(root)(f.rpc, cert, auth["Token"]) as call:
                assert call("GetCapabilities", {}).background_grpc_pull
                query = dict(task_id=bytes.fromhex(body["taskId"]), destination=str(dest))
                for invalid in (dict(protocol=0), dict(sha256=b""), dict(port=65536)):
                    call("StartDownloadAndExtract", dict(query, peer_archive={**base, "protocol": 2, **invalid}),
                         grpc.StatusCode.INVALID_ARGUMENT)
                call("StartDownloadAndExtract", dict(query, source="a", peer_archive=dict(base, protocol=1)),
                     grpc.StatusCode.INVALID_ARGUMENT)
        else:
            post(f, auth, dict(body, peerArchive=dict(base, protocol="grpc")), 400, "extract")
        assert not f.invoke("list")
        print("PASS capabilities, authentication, exclusive source, peer, port, digest and proxy validation")

        def pull(directory, *extra, data="http", control="http", method="tar", code=0):
            opts = ["--peer-grpc-port", str(rpc)] if data == "grpc" else []
            return f.invoke("extract", "--peer", origin, "--peer-username", "reader",
                            "--tls-ca-file", roots, "--directory", directory, "--source", leaf,
                            "--method", method, "--peer-protocol", data, *opts, "--wait", *extra,
                            lines=(secret,), protocol=control, code=code)

        protocols = ["http", "grpc"] if args.grpc else ["http"]
        for data in protocols:
            for control in protocols:
                dest = root / (data + "-" + control)
                item, = pull(dest, "--source", folder, control=control, data=data)
                info = item["archivePull"]
                r = info["receipt"]
                assert item["state"] == "SUCCEEDED" and info["protocol"] == data
                assert not info["confirmed"] and not info["digestVerified"]
                assert r["fileCount"] == "3" and r["directoryCount"] == "2"
                assert int(r["extractedSize"]) == payload.stat().st_size + 377
                assert int(r["archiveSize"]) > 0 and len(bytes.fromhex(r["sha256"])) == 32
                assert sha(dest / leaf.name) == sha(leaf)
                tree = dest / folder.name
                assert (tree / "空目录").is_dir() and not (tree / "empty").stat().st_size
                assert sha(tree / payload.name) == sha(payload)
                reverse = "grpc" if args.grpc and control == "http" else "http"
                assert f.invoke("status", "--task", item["taskId"], protocol=reverse) == [item]
                assert not f.invoke("status", "--task", item["taskId"], user="admin", code=1)
                assert "peerProtocol" not in item and "receivedFiles" not in item["progress"]
            dest = root / ("conflict-" + data)
            dest.mkdir()
            old = dest / leaf.name
            old.write_bytes(b"keep")
            assert pull(dest, data=data, code=1)[0]["state"] == "FAILED" and old.read_bytes() == b"keep"
            assert pull(dest, "--confirmed", data=data)[0]["archivePull"]["confirmed"] and sha(old) == sha(leaf)
            for method in ("zip", "zstd", "gzip", "xz", "bzip2"):
                out = root / (method + data)
                assert pull(out, data=data, method=method)[0]["state"] == "SUCCEEDED"
                assert sha(out / leaf.name) == sha(leaf)
            wrong = root / ("digest-" + data)
            failed, = pull(wrong, "--sha256", "00" * 32, data=data, code=1)
            assert failed["errorCode"] == "DIGEST_MISMATCH" and not list(wrong.glob("*"))
            # Each independent CLI command logged in. Refresh both test sessions before
            # the negative cases so only the intended condition can cause rejection.
            auth = f.login()
            status, raw = request(lambda: HTTPSConnection(HOST, http, context=tls, timeout=8),
                                  username="reader", password=secret)
            assert status == 200
            base["token"] = json.loads(raw)["Token"]
            if args.profiles:
                for i, profile in enumerate(caps["download"]):
                    peer_archive = dict(base, protocol=data, port=rpc if data == "grpc" else http,
                                        method=profile["method"], codec=profile["codec"])
                    directory = root / f"profile-{data}-{i}"
                    query = dict(body, taskId=secrets.token_hex(16), peerArchive=peer_archive,
                                 destination=str(directory))
                    wait(f, auth, post(f, auth, query, op="extract")["taskId"])
                    assert sha(directory / leaf.name) == sha(leaf)
                print("PASS all", len(caps["download"]), "advertised pull profiles at default levels", data)
            for change in (dict(token="expired"), dict(paths=[str(src / "missing")]), dict(host="localhost")):
                bad = dict(base, protocol=data, port=rpc if data == "grpc" else http, **change)
                item = post(f, auth, dict(body, taskId=secrets.token_hex(16), peerArchive=bad), op="extract")
                failed = wait(f, auth, item["taskId"], "FAILED")
                if "token" in change or "paths" in change:
                    assert failed["errorCode"] == "PEER_REJECTED", failed
        print("PASS control/data matrix, SHA-256, folders, empty file, 377 B tail, profiles and overwrite", protocols)
        for bad in (["--source-stdin"], ["--proxy-type", "http", "--proxy-port", "80", "--proxy-host", HOST],
                    ["--sha256", "01"], ["--peer-grpc-port", "42"]):
            assert not pull(root, *bad, code=1)
        if not args.grpc:
            assert not pull(root, data="grpc", code=1)
        auth = f.login()
        failures(f, args, auth, base, cert, key)
        if args.grpc and args.short_source:
            expiry(f, f.login(), args.short_source.resolve(), cert, key)
        history = json.dumps(f.invoke("list"))
        assert all(value not in history for value in (token, base["token"], secret, auth["Token"], address, str(src)))
        if args.legacy:
            before = f.cli
            try:
                f.cli = args.legacy.resolve()
                for control in protocols:
                    rows = f.invoke("list", protocol=control)
                    assert rows and all("archivePull" not in r for r in rows)
            finally:
                f.cli = before
            home = root / "legacy"
            home.mkdir()
            old = Tasks(home, args.legacy.resolve(), before, args.grpc)
            with process(old.base, home):
                old_auth = old.login()
                post(old, old_auth, body, 400, "extract")
                for control in protocols:
                    assert not old.invoke("extract", "--peer", origin, "--peer-username", "reader",
                                          "--directory", old.destination, "--source", leaf, code=1,
                                          lines=(secret,), protocol=control)
                assert not old.invoke("list")
            print("PASS previous clients can list tasks, unsupported servers cannot enqueue pulls")
        if args.browser:
            directory = root / "web"
            script = Path(__file__).parents[1] / "frontend/tests/server-archive-pull.mjs"
            subprocess.run(["node", script.resolve(), f.origin, address, str(rpc) if args.grpc else "",
                            leaf, folder, directory], check=True, timeout=90,
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_PEER_PASSWORD": secret})
            assert sha(directory / leaf.name) == sha(leaf)
            assert sha(directory / folder.name / payload.name) == sha(payload)
        if args.grpc:
            home = root / "outgoing"
            home.mkdir()
            other = Tasks(home, args.exe.resolve(), (args.http_cli or args.exe).resolve(), False)
            both = home / "roots.pem"
            both.write_bytes(Path(other.env["SSL_CERT_FILE"]).read_bytes() + peer_cert.read_bytes())
            with patch.dict(os.environ, dict(grpc_proxy=f"http://{HOST}:{port()}", no_proxy="", NO_PROXY="")):
                stack.enter_context(process([*other.base, "--tls-ca-file", peer_cert], home))
            other.login()
            result, = other.invoke("extract", "--peer", origin, "--peer-username", "reader", "--source", leaf,
                                   "--directory", other.destination, "--peer-protocol", "grpc",
                                   "--peer-grpc-port", str(rpc), "--tls-ca-file", both, "--wait", lines=(secret,))
            assert result["state"] == "SUCCEEDED" and sha(other.destination / leaf.name) == sha(leaf)
            print("PASS no inbound gRPC port, direct outbound connection and explicit per-process trust")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--http-cli", type=Path)
    parser.add_argument("--profiles", action="store_true")
    parser.add_argument("--legacy", type=Path, help="Optional P18 executable")
    parser.add_argument("--short-source", type=Path, help="Optional isolated 3-10 second JWT source")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="archive-pull-") as home:
        fixture = Tasks(Path(home), args.exe.resolve(), args.exe.resolve(), args.grpc)
        with patch.dict(os.environ, fixture.env):
            exercise(fixture, args)
