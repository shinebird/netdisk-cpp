"""Loss after commit with controllable HTTPS and gRPC peers. No archive may be replayed."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import ssl
import subprocess
import tempfile
from threading import Event
import time
from unittest.mock import patch

from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, process
from server_archive_grpc import post
from server_archive_https import job
from server_archive_pull import wait
from transfer_socks5 import serving


class Record:
    def __init__(self):
        self.sent = {}
        self.queries = []
        self.mode = "ok"
        self.entered = Event()
        self.release = Event()

    def store(self, key, body):
        assert len(bytes.fromhex(key)) == 16 and key not in self.sent
        self.sent[key] = dict(archiveSize=str(len(body)), extractedSize="377", fileCount="1",
                              directoryCount="0", sha256=hashlib.sha256(body).hexdigest())

        if self.mode.startswith("skip-") and self.mode != "skip-missing":
            self.sent[key]["skipped"] = dict(files="1", bytes="377" if self.mode == "skip-ok" else "378")

        if self.mode.startswith("compare-"):
            self.sent[key].update(conflictPolicy="overwrite-if-different",
                                  skipped=dict(files="0", bytes="0"),
                                  created=dict(files="0", bytes="0"),
                                  replaced=dict(files="1", bytes="377"))
            if self.mode == "compare-invalid":
                self.sent[key]["replaced"]["bytes"] = "376"
            if self.mode == "compare-policy":
                self.sent[key].update(conflictPolicy="skip-identical", created=dict(files="1", bytes="377"),
                                      replaced=dict(files="0", bytes="0"))

    def lookup(self, key):
        self.queries.append(key)
        if self.mode == "hold":
            self.entered.set()
            self.release.wait(20)
        doc = dict(receiptId=key, createdAtMs=1)
        if self.mode == "invalid-time":
            return dict(doc, state="PUBLISHING", finishedAtMs=0)
        if self.mode == "pending" or self.mode == "delayed" and self.queries.count(key) == 1:
            return dict(doc, state="PUBLISHING")
        doc["finishedAtMs"] = 2
        if self.mode == "doubt":
            return dict(doc, state="IN_DOUBT", errorCode="PUBLICATION_UNCERTAIN")
        if self.mode == "partial":
            return dict(doc, state="PARTIAL", publishedFiles="1", errorCode="PARTIAL_PUBLICATION")
        if self.mode == "compare-early":
            return dict(doc, state="FAILED", errorCode="DESTINATION_CHANGED")
        if self.mode == "failed":
            return dict(doc, state="FAILED", errorCode="UPLOAD_FAILED")
        doc.update(self.sent[key], state="COMMITTED")
        if self.mode == "contradiction":
            doc.update(errorCode="UPLOAD_FAILED")
        for field in ("archiveSize", "extractedSize", "fileCount", "directoryCount", "receiptId", "sha256"):
            if self.mode == field:
                doc[field] = "0" * len(doc[field]) if field in ("receiptId", "sha256") else "7"
        return doc


def https_peer(record, cert, key):
    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def handle_one_request(self):
            # Edge can close an unused speculative TLS connection without a request.
            self.raw_requestline = b""
            try:
                super().handle_one_request()
            except ConnectionError:
                if self.raw_requestline:
                    raise
                self.close_connection = True

        def reply(self, **fields):
            raw = json.dumps(fields).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Connection", "close")
            self.send_header("Access-Control-Allow-Headers", "Content-Type")
            self.end_headers()
            self.wfile.write(raw)

        def do_OPTIONS(self):
            self.reply()

        def do_GET(self):
            assert self.path == "/service/capabilities"
            self.reply(version=1, uploadArchive=True, archiveConflicts=dict(version=1, skipExisting=True, overwriteIfDifferent=True),
                       archiveReceipts=dict(retentionSeconds=86400),
                       download=[dict(method="tar", codec="", minLevel=0, maxLevel=0)])

        def do_POST(self):
            if self.path == "/login":
                self.rfile.read(int(self.headers["Content-Length"]))
                self.reply(loginStatus="success", Token="refreshed")
                return
            if self.path == "/service/file/upload/archive/receipt":
                query = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                assert list(query) == ["receiptId"]
                if record.mode == "expired":
                    record.queries.append(query["receiptId"])
                    self.send_error(401)
                    return
                if record.mode == "stall":
                    record.queries.append(query["receiptId"])
                    self.close_connection = True
                    self.connection.settimeout(15)
                    try:
                        assert not self.rfile.read(1)
                    except ConnectionError:
                        pass
                    return
                self.reply(**record.lookup(query["receiptId"]))
                return
            assert self.path == "/service/file/upload/archive"
            if record.mode.startswith("skip-"):
                assert "Netdisk-Archive-Directory" not in self.headers
                assert self.headers["Netdisk-Archive-Skip-Existing-Directory"]
            if record.mode.startswith("compare-"):
                assert "Netdisk-Archive-Directory" not in self.headers
                assert self.headers["Netdisk-Archive-Overwrite-If-Different-Directory"]
            key = self.headers["Netdisk-Archive-Receipt-Id"]
            data = bytearray()
            if record.mode == "compare-early":
                assert int(self.rfile.readline(), 16) > 0
                record.store(key, self.rfile.read(1))
                self.close_connection = True
                return
            while size := int(self.rfile.readline(), 16):
                data.extend(self.rfile.read(size))
                assert self.rfile.read(2) == b"\r\n"
            digest = hashlib.sha256(data).digest()
            assert self.rfile.readline() == b"Content-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n"
            assert self.rfile.readline() == b"\r\n"
            record.store(key, data)
            if record.mode == "invalid":
                self.reply(state="COMMITTED", receiptId=key, **dict(record.sent[key], fileCount="4"))
            else:
                self.close_connection = True

    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    server = ThreadingHTTPServer((HOST, 0), Peer)
    server.socket = tls.wrap_socket(server.socket, server_side=True)
    return serving(server)


def grpc_peer(record, f, cert, key):
    import grpc
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory
    protocol(f.root)
    schema = descriptor_pb2.FileDescriptorSet.FromString((f.root / "transfer.pb").read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]
    message = message_factory.GetMessageClass
    methods = service.methods_by_name

    def caps(_, context):
        return dict(version=1, upload_archive=True, archive_conflicts=dict(version=1, skip_existing=True, overwrite_if_different=True),
                    archive_receipts=dict(retention_seconds=86400),
                    download=[dict(method="tar")])

    def upload(requests, context):
        header = next(requests).header
        if record.mode.startswith("skip-"):
            assert not header.directory and header.skip_existing_directory
        if record.mode.startswith("compare-"):
            assert not header.directory and header.overwrite_if_different_directory
        id_ = header.receipt_id
        if record.mode == "compare-early":
            assert next(requests).HasField("chunk")
            record.store(id_.hex(), b"")
            context.abort(grpc.StatusCode.UNAVAILABLE, "early close")
        data = bytearray()
        commit = None
        for msg in requests:
            assert commit is None
            if msg.HasField("chunk"):
                assert msg.chunk.offset == len(data)
                data.extend(msg.chunk.data)
            else:
                commit = msg.commit
        assert commit.archive_size == len(data) and commit.sha256 == hashlib.sha256(data).digest()
        record.store(id_.hex(), data)
        context.abort(grpc.StatusCode.UNAVAILABLE, "lost response")

    def lookup(req, context):
        if record.mode == "expired":
            record.queries.append(req.receipt_id.hex())
            context.abort(grpc.StatusCode.UNAUTHENTICATED, "expired")
        if record.mode == "stall":
            record.queries.append(req.receipt_id.hex())
            done = Event()
            context.add_callback(done.set)
            assert done.wait(15)
            context.abort(grpc.StatusCode.CANCELLED, "closed")
        doc = record.lookup(req.receipt_id.hex())
        result = dict(receipt_id=bytes.fromhex(doc["receiptId"]), state="ARCHIVE_" + doc["state"],
                      created_at_ms=1)
        if "finishedAtMs" in doc:
            result["finished_at_ms"] = doc["finishedAtMs"]
        if "sha256" in doc:
            result["receipt"] = dict(archive_size=int(doc["archiveSize"]), extracted_size=int(doc["extractedSize"]),
                                     file_count=int(doc["fileCount"]), directory_count=int(doc["directoryCount"]),
                                     sha256=bytes.fromhex(doc["sha256"]), receipt_id=req.receipt_id)
            if "skipped" in doc:
                result["receipt"]["skipped"] = {k: int(v) for k, v in doc["skipped"].items()}
            if "conflictPolicy" in doc:
                result["receipt"]["conflict_policy"] = doc["conflictPolicy"]
                for field in ("created", "replaced"):
                    result["receipt"][field] = {k: int(v) for k, v in doc[field].items()}
        if "publishedFiles" in doc:
            result["published_files"] = int(doc["publishedFiles"])
        if "errorCode" in doc:
            result["error_code"] = doc["errorCode"]
        return result

    def handler(method, run):
        impl = methods[method]
        handle = grpc.stream_unary_rpc_method_handler if impl.client_streaming else grpc.unary_unary_rpc_method_handler
        return handle(run, request_deserializer=message(impl.input_type).FromString,
                      response_serializer=lambda obj: message(impl.output_type)(**obj).SerializeToString())

    server = grpc.server(ThreadPoolExecutor(max_workers=3))
    handlers = {name: handler(name, run) for name, run in (
        ("GetCapabilities", caps), ("UploadArchive", upload), ("GetArchiveUploadReceipt", lookup))}
    server.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(service.full_name, handlers),))
    pair = (key.read_bytes(), cert.read_bytes())
    number = server.add_secure_port(HOST+":0", grpc.ssl_server_credentials((pair,)))
    server.start()
    return server, number


def exercise(f, args):
    cert, key = Path(f.env["SSL_CERT_FILE"]), f.root / "grpc-test-key.pem"
    source = f.root / "test.bin"
    source.write_bytes(os.urandom(377))
    record = Record()
    password = secrets.token_hex(16)
    with ExitStack() as stack:
        number = stack.enter_context(https_peer(record, cert, key))
        host = HOST + ":" + str(number)
        if args.grpc:
            server, rpc = grpc_peer(record, f, cert, key)
            stack.callback(lambda: server.stop(0).wait(5))
        stack.enter_context(process([*f.base, "--tls-ca-file", cert], f.root))
        auth = f.login()
        for wire in (["http", "grpc"] if args.grpc else ["http"]):
            def submit(mode, state, queries):
                record.mode = mode
                prev = len(record.sent)
                body = job(source, f.destination, number, "initial")
                if wire == "grpc":
                    del body["verifiedHttpsTarget"]
                    body["grpcTarget"] = dict(host=HOST, port=rpc)
                if mode.startswith("skip-"):
                    body["skipExistingDestination"] = body.pop("destination")
                if mode.startswith("compare-"):
                    body["overwriteIfDifferentDestination"] = body.pop("destination")
                post(f, auth, body)
                task = wait(f, auth, body["taskId"], state)
                rid = task["receiptId"]
                assert rid in record.sent and len(record.sent) == prev+1
                assert record.queries.count(rid) == queries, (mode, record.queries.count(rid))
                assert task["receiptRecovered"] == (state != "UNCERTAIN")
                if state == "SUCCEEDED":
                    receipt = task.get("archiveReceipt") or task["verifiedHttpsUpload"]["receipt"]
                    assert receipt == record.sent[rid]
                return task

            doubt = submit("doubt", "UNCERTAIN", 1)
            assert doubt["errorCode"] == "PUBLICATION_UNCERTAIN"
            checked, = f.invoke("verify", "--task", doubt["taskId"], "--peer", "https://"+host,
                                "--peer-username", "user", lines=(password,), code=2,
                                protocol="grpc" if args.grpc else "http")
            assert checked["state"] == "UNCERTAIN" and checked["errorCode"] == "PUBLICATION_UNCERTAIN"
            assert not checked["receiptRecovered"] and record.queries.count(doubt["receiptId"]) == 2
            print("PASS automatic and manual IN_DOUBT remains uncertain", wire)
            submit("ok", "SUCCEEDED", 1)
            assert submit("skip-ok", "SUCCEEDED", 1)["skipExisting"]
            submit("skip-missing", "UNCERTAIN", 1)
            submit("skip-invalid", "UNCERTAIN", 1)
            small = source.read_bytes()
            source.write_bytes(os.urandom(8 * 1024 * 1024 + 377))
            early = submit("compare-early", "FAILED", 1)
            assert early["errorCode"] == "DESTINATION_CHANGED", early
            source.write_bytes(small)
            assert submit("compare-ok", "SUCCEEDED", 1)["conflictPolicy"] == "overwrite-if-different"
            submit("compare-invalid", "UNCERTAIN", 1)
            submit("compare-policy", "UNCERTAIN", 1)
            print("PASS conditional replacement recovery, wrong totals and wrong policy", wire)
            print("PASS skip recovery, missing/invalid skip counts and no replay", wire)
            submit("delayed", "SUCCEEDED", 2)
            assert submit("partial", "FAILED", 1)["errorCode"] == "PARTIAL_PUBLICATION"
            assert submit("failed", "FAILED", 1)["errorCode"] == "PEER_REJECTED"
            for field in ("expired", "contradiction", "invalid-time", "sha256", "archiveSize", "extractedSize", "fileCount", "directoryCount", "receiptId"):
                submit(field, "UNCERTAIN", 1)
            if wire == "http":
                submit("invalid", "UNCERTAIN", 0)
            if args.deadline:
                start = time.monotonic()
                submit("stall", "UNCERTAIN", 1)
                assert 9 <= time.monotonic() - start < 12
                print("PASS bounded query under stalled peer", wire)
            task = submit("pending", "UNCERTAIN", 3)
            print("PASS lost response, delayed, partial, failure and mismatches", wire)
            old = len(record.sent)
            data = dict(taskId=task["taskId"], receiptId=task["receiptId"], username="user",
                        host=host, token="refreshed")
            n = len(record.queries)
            for change in (dict(host="localhost"), dict(username="other"), dict(receiptId="0"*32)):
                post(f, auth, dict(data, **change), 400, "verify")
            assert len(record.queries) == n
            assert post(f, auth, data, 200, "verify")["state"] == "UNCERTAIN"
            record.mode = "hold"
            record.entered.clear()
            record.release.clear()
            with ThreadPoolExecutor(max_workers=1) as worker:
                first = worker.submit(post, f, auth, data, 200, "verify")
                try:
                    assert record.entered.wait(5)
                    post(f, auth, data, 429, "verify")
                    record.mode = "pending"
                finally:
                    record.release.set()
                assert first.result()["state"] == "UNCERTAIN"
            record.mode = "ok"
            row, = f.invoke("verify", "--task", task["taskId"], "--peer", "https://"+host,
                            "--peer-username", "user", lines=(password,),
                            protocol="grpc" if wire == "http" and args.grpc else "http")
            assert row["state"] == "SUCCEEDED" and row["receiptRecovered"]
            assert wait(f, auth, task["taskId"])["receiptId"] == task["receiptId"]
            post(f, auth, data, 400, "verify")
            assert len(record.sent) == old
            print("PASS bound manual query, terminal transition and no replay", wire)
            if args.browser and wire == "http":
                task = submit("invalid", "UNCERTAIN", 0)
                record.mode = "ok"
                old = len(record.sent)
                script = Path(__file__).resolve().parents[1] / "frontend/tests/archive-receipts.mjs"
                subprocess.run(["node", script, f.origin, host, task["taskId"], task["receiptId"], doubt["taskId"]],
                               env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_PEER_PASSWORD": password},
                               check=True, timeout=60)
                assert len(record.sent) == old
                wait(f, auth, task["taskId"])
            record.mode = "ok"
            cmd = [f.cli, "upload", "--archive", "--method", "tar", "--source", source,
                   "--destination", f.destination, "--protocol", wire, "--server", "https://"+host,
                   "--username", "user", "--password-stdin"]
            if wire == "grpc":
                cmd += ["--grpc-port", str(rpc)]
            proc = subprocess.run(cmd, input=password+"\n", text=True, capture_output=True,
                                  env=f.env, cwd=f.root, timeout=25)
            assert proc.returncode == 0, proc.stderr[-500:]
            row = json.loads(proc.stdout)
            assert row["receiptRecovered"] and record.queries.count(row["receiptId"]) == 1
            print("PASS native recovery", wire)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--deadline", action="store_true", help="stall each receipt query for 10 seconds")
    parser.add_argument("--browser", action="store_true")
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory() as folder:
        fixture = Tasks(Path(folder), exe, exe, args.grpc)
        with patch.dict(os.environ, fixture.env):
            exercise(fixture, args)
