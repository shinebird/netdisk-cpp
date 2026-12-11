"""Loopback transfer, cancellation and worker isolation checks."""
import base64
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import select
import socket
import tarfile
import time
import itertools
import json
from threading import Event, Thread
from urllib.parse import quote, urlencode, urlsplit

from batch_upload_websocket import websocket


def verify_archive_source(request, source, dest, name, expected):
    def encode(value):
        return base64.b64encode(quote(str(value), safe="").encode()).decode()
    payload = {"sessionID": 100, "URL": encode(source), "outPath": encode(dest)}
    status, _, data = request("/service/util/downloadAndExtract", body=json.dumps(payload))
    assert status == 200 and json.loads(data) == {"status": "succeed"}, (dest, status, data)
    assert (dest / name).read_bytes() == expected
    (dest / name).unlink()


def verify_download_extract(root, request, connect, auth, self_url, download_url, expected):
    route = "/service/util/downloadAndExtract"
    ids = itertools.count(5000)

    def transfer(source, dest, session=None, **options):
        def encode(value):
            return base64.b64encode(quote(str(value), safe="").encode()).decode()
        body = {"URL": encode(source), "outPath": encode(dest),
                "sessionID": next(ids) if session is None else session, **options}
        code, _, data = request(route, body=json.dumps(body))
        assert code == 200, (code, data)
        return json.loads(data)

    def check(dest):
        assert any(p.read_bytes() == expected for p in dest.rglob("*") if p.is_file())

    target = self_url + download_url + "&" + urlencode({"username":auth["username"], "token":auth["Token"]})
    assert transfer("ftp://example.invalid/test", root / "unused")["reason"] == "Unsupported protocol"
    with ThreadPoolExecutor(6) as pool:
        dirs = [root / f"pull-{i}" for i in range(6)]
        for dest, result in zip(dirs, pool.map(lambda d: transfer(target, d), dirs)):
            assert result == {"status":"succeed"}, result
            check(dest)

    arrived, release = Event(), Event()
    archive = request(download_url)[2]
    tar_bytes = io.BytesIO()
    with tarfile.open(fileobj=tar_bytes, mode="w") as tar:
        member = tarfile.TarInfo("progress.bin")
        member.size = len(expected)
        tar.addfile(member, io.BytesIO(expected))
    flowing, finish = Event(), Event()
    held = [Event(), Event()]
    queued_started = Event()

    class Upstream(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_CONNECT(self):
            address = urlsplit(self_url)
            assert self.path == address.netloc and address.hostname == "::1"
            with socket.create_connection((address.hostname, address.port), timeout=10) as peer:
                self.send_response(200)
                self.end_headers()
                while True:
                    readable, _, _ = select.select([self.connection, peer], [], [], 10)
                    if not readable:
                        return
                    for source in readable:
                        block = source.recv(65536)
                        if not block:
                            return
                        (peer if source is self.connection else self.connection).sendall(block)

        def do_GET(self):
            if self.path == "/progress":
                self.send_response(200)
                self.end_headers()
                data = tar_bytes.getvalue()
                self.wfile.write(data[:131072])
                flowing.set()
                finish.wait(15)
                self.wfile.write(data[131072:])
                return
            if self.path == "/redirect":
                self.send_response(302)
                self.send_header("Location", "/archive")
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(archive)))
            self.end_headers()
            if self.path == "/cut":
                self.wfile.write(archive[:10])
                return
            if self.path.startswith("/hold"):
                held[int(self.path[-1])].set()
                release.wait(15)
                return
            if self.path == "/queued":
                queued_started.set()
            if self.path == "/pause":
                arrived.set()
                release.wait(15)
                return
            self.wfile.write(archive)

    with ThreadingHTTPServer(("127.0.0.1", 0), Upstream) as server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        url = f"http://127.0.0.1:{server.server_port}"
        try:
            for suffix, options in [("/redirect", {}), ("/archive", {"proxyHostName":"127.0.0.1", "proxyPort":server.server_port})]:
                dest = root / "http-pull"
                assert transfer(url + suffix, dest, **options) == {"status":"succeed"}
                check(dest)
            ws_path = "/webSocket/downloadAndExtract/000/current/websocket"
            assert transfer(target, root / "tunnel", proxyHostName="127.0.0.1",
                            proxyPort=server.server_port) == {"status":"succeed"}
            check(root / "tunnel")
            with ThreadPoolExecutor(1) as pool:
                with websocket(connect, auth, ws_path, absolute=True) as ws:
                    assert ws.receive(1) == b"o"
                    previous = ws.message()["currentId"]
                    copying = pool.submit(transfer, url + "/progress", root / "live", previous)
                    assert flowing.wait(5)
                    initial = ws.message()
                    assert initial["currentFile"] == "progress.bin" and initial["size"] == len(expected)
                    assert initial["id"] == 1 and 0 < initial["percent"] < 1
                try:
                    with websocket(connect, auth, ws_path, absolute=True) as ws:
                        assert ws.receive(1) == b"o"
                        ws.message()
                        ws.command({"id": previous})
                        resumed = ws.message()
                        assert resumed["currentFile"] == initial["currentFile"]
                        assert resumed["percent"] == initial["percent"]
                finally:
                    finish.set()
                assert copying.result(10) == {"status":"succeed"}
                assert (root / "live" / "progress.bin").read_bytes() == expected
            with websocket(connect, auth, ws_path, absolute=True) as ws:
                assert ws.receive(1) == b"o"
                session = ws.message()["currentId"]
            interrupted = transfer(url + "/cut", root / "cut")
            assert interrupted == {"status":"fail", "reason":"Connection aborted"}, interrupted
            with ThreadPoolExecutor(3) as pool:
                def cancel(job):
                    command = json.dumps({"sessionID":job, "type":"transferCompressedFiles"})
                    return json.loads(request("/service/util/stopTransfer", body=command)[2])["status"]
                jobs = [pool.submit(transfer, url + f"/hold{i}", root / f"held{i}", 601+i)
                        for i in range(2)]
                try:
                    assert all(event.wait(8) for event in held)
                    queued = pool.submit(transfer, url + "/queued", root / "queued", 603)
                    deadline = time.monotonic() + 5
                    while cancel(603) != "succeed":
                        assert time.monotonic() < deadline
                        time.sleep(0.02)
                    assert queued.result(5) == {"status":"stop succeed"} and not queued_started.is_set()
                finally:
                    for index, job in enumerate(jobs):
                        assert cancel(601 + index) == "succeed"
                        assert job.result(5) == {"status":"stop succeed"}
            with ThreadPoolExecutor(1) as pool:
                pending = pool.submit(transfer, url + "/pause", root / "cancelled", session)
                try:
                    assert arrived.wait(10)
                    assert transfer(url + "/pause", root / "cancelled", session) == {"status":"running"}
                    with websocket(connect, auth, ws_path, absolute=True) as ws:
                        assert ws.receive(1) == b"o"
                        ws.message()
                        ws.command({"id":session})
                        ws.sync()
                    stop = json.dumps({"sessionID":session, "type":"transferCompressedFiles"})
                    assert json.loads(request("/service/util/stopTransfer", body=stop)[2])["status"] == "succeed"
                    assert pending.result(5) == {"status":"stop succeed"}
                finally:
                    release.set()
        finally:
            release.set()
            finish.set()
            server.shutdown()
            thread.join()
    print("PASS: concurrent self-download, HTTP redirect/proxy, SockJS resume and stalled upstream cancellation")
