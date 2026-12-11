"""A loopback CONNECT proxy which can pause an upload and drop its receipt channel."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
import select
import socket
import socketserver
import threading
import time

from batch_upload_websocket import websocket


def verify_proxy(root, connect, request, host_port, auth, encoded):
    waiting, release, dropped = threading.Event(), threading.Event(), threading.Event()
    drop_receipts = threading.Event()
    source = root / "proxy-file"
    source.write_bytes(os.urandom(10 * 1024 * 1024))

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            line = self.rfile.readline()
            assert line.split()[:2] == [b"CONNECT", f"[::1]:{host_port}".encode()], line
            while self.rfile.readline().strip():
                pass
            with self.server.lock:
                self.server.count += 1
                number = self.server.count
            with socket.create_connection(("::1", host_port), timeout=10) as peer:
                self.wfile.write(b"HTTP/1.1 200 OK\r\n\r\n")
                sent = 0
                while not release.is_set():
                    if number == 2 and drop_receipts.is_set():
                        dropped.set()
                        return
                    readable, _, _ = select.select([self.connection, peer], [], [], 0.1)
                    for stream in readable:
                        try:
                            data = stream.recv(32768)
                            if not data:
                                return
                            (peer if stream is self.connection else self.connection).sendall(data)
                        except OSError:
                            return
                        if number == 3 and stream is self.connection:
                            sent += len(data)
                            if sent >= 131072:
                                waiting.set()
                                release.wait(25)
                                return

    class Proxy(socketserver.ThreadingTCPServer):
        daemon_threads = True

    with Proxy(("127.0.0.1", 0), Handler) as proxy, ThreadPoolExecutor(1) as pool:
        proxy.count = 0
        proxy.lock = threading.Lock()
        thread = threading.Thread(target=proxy.serve_forever, daemon=True)
        thread.start()
        def start(body):
            code, _, result = request("/service/util/batchUploadFiles", body=json.dumps(body), timeout=30)
            assert code == 200
            return json.loads(result)
        try:
            with websocket(connect, auth, "/000/sender/websocket") as ws:
                assert ws.receive(1) == b"o"
                job = ws.message()["currentId"]
                body = dict(host=encoded(f"[::1]:{host_port}"),username=encoded(auth["username"]),
                            token=encoded(auth["Token"]),sourcePath=encoded(json.dumps([str(source)])),
                            targetPath=encoded(root/"proxy-output"),sessionID=job,method="tar",level=0,
                            proxyHostName="127.0.0.1",proxyPort=proxy.server_address[1])
                pending = pool.submit(start, body)
                assert waiting.wait(10)
                progress = ws.message()
                assert progress["fileTotalNum"] == 1 and progress["currentFile"] == source.name
                assert progress["size"] == source.stat().st_size
                deadline = time.monotonic() + 5
                while not progress.get("receivedId"):
                    assert time.monotonic() < deadline, progress
                    progress = ws.message()
                assert progress["receivedId"] == 1
                drop_receipts.set()
                assert dropped.wait(5)
            with websocket(connect, auth, "/000/resumed/websocket") as ws:
                assert ws.receive(1) == b"o"
                ws.message()
                ws.command({"id":job})
                assert ws.message()["currentFile"] == source.name
            assert start(body) == {"status":"running"}
            deadline = time.monotonic() + 6
            while proxy.count < 4 and time.monotonic() < deadline:
                time.sleep(0.02)
            assert proxy.count >= 4, "Sender did not reconnect the receipt channel"
            stop = json.dumps({"sessionID":job,"type":"batchUploadCompressedFiles"})
            assert json.loads(request("/service/util/stopTransfer",body=stop)[2])["status"] == "succeed"
            assert pending.result(6)["status"] == "stop succeed"
        finally:
            release.set()
            proxy.shutdown()
            thread.join()
    # Keep the two admitted jobs in CONNECT. The third must be cancellable before it opens a socket.
    both_started, unblock = threading.Event(), threading.Event()
    class Paused(socketserver.BaseRequestHandler):
        def handle(self):
            with self.server.lock:
                self.server.count += 1
                if self.server.count == 2:
                    both_started.set()
            unblock.wait(15)
    with Proxy(("127.0.0.1",0),Paused) as paused, ThreadPoolExecutor(3) as pool:
        paused.lock = threading.Lock()
        paused.count = 0
        thread = threading.Thread(target=paused.serve_forever,daemon=True)
        thread.start()
        def stop(job_id):
            data = json.dumps({"sessionID":job_id,"type":"batchUploadCompressedFiles"})
            return json.loads(request("/service/util/stopTransfer",body=data)[2])["status"]
        try:
            job_data = dict(body,proxyPort=paused.server_address[1])
            active = [pool.submit(start,dict(job_data,sessionID=i)) for i in (70001,70002)]
            assert both_started.wait(8)
            queued = pool.submit(start,dict(job_data,sessionID=70003))
            deadline=time.monotonic()+5
            while stop(70003)!="succeed":
                assert time.monotonic()<deadline
                time.sleep(0.02)
            assert queued.result(5)["status"]=="stop succeed" and paused.count==2
            for i,future in zip((70001,70002),active):
                assert stop(i)=="succeed"
                assert future.result(5)["status"]=="stop succeed"
        finally:
            unblock.set()
            paused.shutdown()
            thread.join()
    print("PASS: CONNECT proxy, sender progress/resume, receipt reconnect, duplicate POST and cancellation")
