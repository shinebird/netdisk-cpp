"""Background transfer lifecycle on isolated HTTPS, gRPC and browser clients."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import secrets
import sqlite3
import ssl
import subprocess
import tarfile
import tempfile
import threading
import time
from unittest.mock import patch

from batch_upload_websocket import websocket
from native_upload import Fixture
from resumable_upload import protocol
from server import HOST, process, request
from work_modes import command


def new_id():
    return secrets.token_hex(16)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def run(f, args):
    root = f.root
    with closing(sqlite3.connect(root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret+'A',))
        if args.global_history:
            db.executemany("INSERT INTO users VALUES(?,?,?,0)",
                           [(i, f"user{i}", f.secret) for i in range(3,13)])
    cert, key = root / "grpc-test-cert.pem", root / "grpc-test-key.pem"
    data = os.urandom(1024*1024+377)
    sources = root / "源目录"
    sources.mkdir()
    (sources / "empty").mkdir()
    leaf = sources / "文 件.bin"
    leaf.write_bytes(data)
    (sources / "zero").touch()
    archive = root / "输入.tar"
    with tarfile.open(archive, "w") as out:
        out.add(sources, arcname="tree")
    payload = archive.read_bytes()
    pause, arrived = threading.Event(), threading.Event()
    accesses = []

    class Remote(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            if self.path.startswith("/service/"):
                self.send_error(404)
                return
            accesses.append(self.path)
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            try:
                self.wfile.write(payload[:377])
                if self.path.startswith("/slow"):
                    arrived.set()
                    pause.wait(60)
                self.wfile.write(payload[377:])
            except OSError:
                pass

        def do_POST(self):
            # Simulate a legacy peer accepting the complete POST and losing its reply.
            assert self.path == "/service/file/batchUploadFiles"
            buf = bytearray()
            while n := int(self.rfile.readline().strip(), 16):
                buf.extend(self.rfile.read(n))
                assert self.rfile.read(2) == b"\r\n"
            assert self.rfile.readline() == b"\r\n"
            with tarfile.open(fileobj=io.BytesIO(buf)) as received:
                assert received.extractfile(leaf.name).read() == data
            accesses.append("complete POST")

    def post(action, body, status=200, headers=None):
        with closing(f.connect()) as conn:
            target = action if action.startswith("/") else "/service/transfer/" + action
            conn.request("POST", target, json.dumps(body), {
                "Content-Type": "application/json", **(login if headers is None else headers)})
            res = conn.getresponse()
            raw = res.read()
            assert res.status == status, (target, res.status, status)
            if status < 300:
                assert "no-store" in res.getheader("Cache-Control", "")
                return json.loads(raw)

    def wait(task_id, state=None, timeout=12):
        end = time.monotonic() + timeout
        while True:
            info = post("status", dict(taskId=task_id))
            if info["state"] == state or 'finishedAtMs' in info:
                assert not state or info["state"] == state, info
                return info
            assert time.monotonic() < end, info
            time.sleep(.03)

    def extract(source, name=None):
        task_id = new_id()
        return dict(taskId=task_id, source=str(source), destination=str(root / (name or task_id)))

    def upload(destination):
        return dict(taskId=new_id(), host=f.origin.split("//")[1], token=login["Token"],
                    username="user", paths=[str(sources)], destination=str(destination),
                    method="tar", codec="", level=0)

    def verify(directory):
        assert digest((directory / leaf.name).read_bytes()) == digest(data)
        assert (directory / "empty").is_dir() and (directory / "zero").stat().st_size == 0

    if args.grpc:
        import grpc
        client = protocol(root)

    with ThreadingHTTPServer((HOST, 0), Remote) as remote:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        remote.socket = tls.wrap_socket(remote.socket, server_side=True)
        threading.Thread(target=remote.serve_forever, daemon=True).start()
        host = f"{HOST}:{remote.server_port}"
        slow = f"https://{host}/slow?key={new_id()}"
        with process(f.enabled, root):
            login = f.login()
            status, raw = request(f.connect, login["Token"])
            assert status == 200
            caps = json.loads(raw)
            assert all(caps[k] for k in ("transferTasks", "backgroundBatchUpload", "backgroundExtraction"))
            status, raw = request(f.connect, username="other", password=f.secret+'A')
            other = dict(username="other", Token=json.loads(raw)["Token"])
            if args.short_history:
                # Only run against the isolated image with a three-second retention window.
                active = extract(slow)
                post("extract", active, 202)
                assert arrived.wait(6)
                done = extract(archive)
                post("extract", done, 202)
                wait(done["taskId"], "SUCCEEDED")
                time.sleep(3.4)
                post("status", dict(taskId=done["taskId"]), 404)
                assert post("status", dict(taskId=active["taskId"]))["state"] == "RUNNING"
                post("stop", dict(taskId=active["taskId"]))
                wait(active["taskId"], "STOPPED")
                pause.set()
                remote.shutdown()
                print("PASS isolated history expiration while active transfer survives")
                return
            post("list", {}, 401, {})
            post("extract", extract("relative.tar"), 400)
            post("extract", dict(extract(archive), taskId="invalid"), 400)
            post("extract", dict(extract(archive), proxy={"type":"http","host":"localhost","port":0}), 400)
            post("list", {"owner":2}, 400)
            item = extract(archive)
            ref = dict(taskId=item["taskId"])
            assert post("extract", item, 202)["state"] == "QUEUED"
            info = wait(item["taskId"], "SUCCEEDED")
            verify(Path(item["destination"]) / "tree")
            assert info["progress"]["processedFiles"] == 2
            assert int(info["progress"]["processedBytes"]) == len(data)
            assert info == post("stop", ref)
            post("extract", item, 409)
            post("status", ref, 404, other)
            post("stop", ref, 404, other)
            assert not post("list", {}, headers=other)["tasks"]
            bad = extract(root/"missing")
            post("extract", bad, 202)
            assert wait(bad["taskId"], "FAILED")["errorCode"] == "EXTRACTION_FAILED"
            print("PASS validation, role isolation, duplicate, local archive, empty directory and short tail")

            job = extract(slow)
            task_id = job["taskId"]
            ref = dict(taskId=task_id)
            with ThreadPoolExecutor(2) as pool:
                def start():
                    with closing(f.connect()) as conn:
                        conn.request("POST", "/service/transfer/extract", json.dumps(job),
                                     {**login, "Content-Type":"application/json"})
                        response = conn.getresponse()
                        response.read()
                        return response.status
                assert sorted(pool.map(lambda _: start(), range(2))) == [202, 409]
            assert arrived.wait(6)
            post("extract", job, 409)
            assert accesses.count(slow.split(host)[1]) == 1
            with websocket(f.connect, login, "/webSocket/downloadAndExtract/websocket", absolute=True) as ws:
                ws.message(False)
                ws.command(ref, False)
                assert ws.message(False)["state"] == "RUNNING"
            post("/service/session/logout", {})
            post("status", ref, 401)
            login = f.login()
            assert post("status", ref)["state"] == "RUNNING"
            with websocket(f.connect, login, "/webSocket/downloadAndExtract/123/new/websocket", absolute=True) as ws:
                assert ws.receive(1) == b"o"
                ws.message()
                ws.command(ref)
                assert ws.message()["taskId"] == task_id
            if args.grpc:
                with client(f.rpc, cert, login["Token"]) as call:
                    caps = call("GetCapabilities", {})
                    assert caps.transfer_tasks and caps.background_extraction and caps.background_batch_upload
                    arg = dict(task_id=bytes.fromhex(task_id))
                    assert call("GetTransferTask", arg).state == 2
                    call("StartDownloadAndExtract", dict(arg, source=slow, destination=job["destination"]),
                         grpc.StatusCode.ALREADY_EXISTS)
                    assert call("StopTransferTask", arg).state == 3
                with client(f.rpc, cert, other["Token"]) as call:
                    call("GetTransferTask", arg, grpc.StatusCode.NOT_FOUND)
            else:
                assert post("stop", ref)["state"] == "STOPPING"
            wait(task_id, "STOPPED")
            assert post("stop", ref)["state"] == "STOPPED"
            print("PASS logout, SockJS reattach, raw WSS and repeated stop")

            jobs = [extract(slow) for _ in range(7)]
            for entry in jobs[:6]:
                post("extract", entry, 202)
                if entry in jobs[:2]:
                    wait(entry["taskId"], "RUNNING")
            post("extract", jobs[-1], 429)
            for entry in jobs[2:6]:
                assert post("status", {"taskId":entry["taskId"]})["state"] == "QUEUED"
                post("stop", {"taskId":entry["taskId"]})
                assert "startedAtMs" not in wait(entry["taskId"], "STOPPED")
            for entry in jobs[:2]:
                post("stop", {"taskId":entry["taskId"]})
                wait(entry["taskId"], "STOPPED")
            print("PASS bounded queue, stop before execution and permit recovery")

            send = upload(root / "received")
            post("upload", send, 202)
            summary = wait(send["taskId"], "SUCCEEDED")
            verify(root / "received" / sources.name)
            progress = summary["progress"]
            assert progress["processedFiles"] == progress["totalFiles"] == 2
            assert int(progress["processedBytes"]) == len(data) and int(progress["transferredBytes"]) > len(data)
            with websocket(f.connect, login, "/websocket") as ws:
                ws.message(False)
                ws.command({"taskId":send["taskId"]}, False)
                assert ws.message(False) == summary
            lost = dict(upload(root / "unknown"), host=host, paths=[str(leaf)], token="test-only")
            post("upload", lost, 202)
            assert wait(lost["taskId"], "UNCERTAIN")["errorCode"] == "RECEIPT_UNKNOWN"
            post("upload", lost, 409)
            assert accesses.count("complete POST") == 1
            listed = json.dumps(post("list", {}))
            assert all(s not in listed for s in (login["Token"], slow, "test-only", host))
            print("PASS real self-upload, progress, file hashes and uncertain remote outcome")

            if args.grpc:
                with client(f.rpc, cert, login["Token"]) as call:
                    call("GetTransferTask", {"task_id":b"a"}, grpc.StatusCode.INVALID_ARGUMENT)
                    upload_id = new_id()
                    up = upload(root / "from-rpc")
                    del up["taskId"]
                    call("StartBatchUpload", dict(up, task_id=bytes.fromhex(upload_id)))
                    wait(upload_id, "SUCCEEDED")
                    verify(root / "from-rpc" / sources.name)
                    job_id = new_id()
                    call("StartDownloadAndExtract", dict(task_id=bytes.fromhex(job_id),
                         source=slow, destination=str(root / "delayed")))
                    wait(job_id, "RUNNING")
                    post("stop", dict(taskId=job_id))
                    wait(job_id, "STOPPED")
                    tasks = call("ListTransferTasks", {}).tasks
                    assert all(t.finished_at_ms for t in tasks)
                    assert [t.task_id.hex() for t in tasks] == [t["taskId"] for t in post("list", {})["tasks"]]
                print("PASS all five RPCs and bidirectional task management")

            if args.browser:
                script = Path(__file__).resolve().parents[1] / "frontend/tests/transfer-tasks.mjs"
                subprocess.run(["node", script, f.origin, slow, str(root/"browser")],
                               env={**os.environ,"NETDISK_TEST_PASSWORD":f.secret},
                               check=True, timeout=115)
            pause.set()
            direct = extract(slow, "direct")
            post("extract", direct, 202)
            result = wait(direct["taskId"], "SUCCEEDED")
            assert int(result["progress"]["transferredBytes"]) == len(payload)
            verify(root / "direct/tree")
            print("PASS direct URL archive byte count and extraction")

            if args.history or args.global_history:
                for _ in range(102):
                    job = extract(root/"missing")
                    post("extract", job, 202)
                    wait(job["taskId"], "FAILED")
                assert len(post("list", {})["tasks"]) == 100
                post("status", dict(taskId=item["taskId"]), 404)
                print("PASS retention of newest 100 completed tasks")

            if args.global_history:
                original = login
                for i in range(3, 13):
                    name = f"user{i}"
                    status, raw = request(f.connect, username=name, password=f.secret)
                    assert status == 200
                    login = dict(username=name, Token=json.loads(raw)["Token"])
                    for _ in range(100):
                        job = extract(root / "missing")
                        post("extract", job, 202)
                        wait(job["taskId"], "FAILED")
                    assert len(post("list", {})["tasks"]) == 100
                login = original
                assert not post("list", {})["tasks"]
                print("PASS newest 1,000 records retained across 11 users")

        if args.lifecycle:
            arrived.clear()
            pause.clear()
            with process([args.lifecycle.resolve()], root) as child:
                assert command(child, f"{f.origin.rsplit(':',1)[1]} 0 3") == "ready"
                login = f.login()
                assert not post("list", {})["tasks"]
                post("extract", extract(slow), 202)
                assert arrived.wait(6)
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=10) == 0
            print("PASS server isolation and shutdown during a stalled download")
        pause.set()
        remote.shutdown()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--history", action="store_true")
    parser.add_argument("--global-history", action="store_true")
    parser.add_argument("--short-history", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="tasks-") as folder:
        exe = args.exe.resolve()
        f = Fixture(Path(folder), exe, exe, args.grpc)
        with patch.dict(os.environ, f.env):
            run(f, args)
