"""Use a private executable directory, a separate working directory and real loopback TLS."""
import argparse
from contextlib import closing, contextmanager
import hashlib
import json
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time

from server import HOST, port, process, request
from work_modes import command, setup


def checksum(data):
    return hashlib.sha256(data).hexdigest()


def protocol(home):
    import grpc
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

    proto = Path(__file__).resolve().parents[1] / "proto"
    descriptor = home / "transfer.pb"
    subprocess.run(["protoc", "-I", proto, "--descriptor_set_out=" + str(descriptor),
                    "netdisk/transfer/v1/transfer.proto"], check=True)
    schema = descriptor_pb2.FileDescriptorSet.FromString(descriptor.read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]

    @contextmanager
    def client(number, cert, token):
        credentials = grpc.ssl_channel_credentials(cert.read_bytes())
        with grpc.secure_channel(f"{HOST}:{number}", credentials) as channel:
            def call(name, data, code=grpc.StatusCode.OK):
                method = service.methods_by_name[name]
                message = message_factory.GetMessageClass(method.input_type)
                response = message_factory.GetMessageClass(method.output_type)
                invoke = channel.stream_unary if method.client_streaming else channel.unary_unary
                fn = invoke("/" + service.full_name + "/" + name,
                            request_serializer=message.SerializeToString,
                            response_deserializer=response.FromString)
                payload = iter(message(**item) for item in data) if method.client_streaming else message(**data)
                try:
                    result = fn(payload, timeout=12, metadata=(("authorization", "Bearer " + token),))
                    assert code == grpc.StatusCode.OK, result
                    return result
                except grpc.RpcError as error:
                    assert error.code() == code, (name, error.code(), error.details())
            yield call
    return client


def http(connect, headers):
    def call(action, body, status=200, extra=None, chunked=False):
        conn = connect()
        try:
            data = json.dumps(body) if extra is None else body
            fields = {"Content-Type": "application/json"} if extra is None else extra
            conn.request("POST", "/service/file/uploads/" + action, data,
                         {**headers, **fields}, encode_chunked=chunked)
            response = conn.getresponse()
            raw = response.read()
            assert response.status == status, (action, status, response.status, raw[:300])
            return json.loads(raw) if status < 400 else None
        finally:
            conn.close()
    return call


def part(call, ref, start, data, status=200, digest=None, chunked=False):
    fields = {"Upload-Id": ref["uploadId"], "Upload-Offset": str(start),
              "Upload-Part-SHA256": digest or checksum(data), "Upload-Part-Length": str(len(data))}
    body = iter([data[:3], data[3:]]) if chunked else data
    return call("write", body, status, fields, chunked)


def begin(root, name, data):
    return dict(requestId=secrets.token_hex(16), directory=str(root), fileName=name,
                fileSize=str(len(data)))


def stalled(connect, headers, ref, data):
    conn = connect()
    conn.putrequest("POST", "/service/file/uploads/write")
    for key, value in {**headers, "Upload-Id": ref["uploadId"], "Upload-Offset": "0",
                       "Upload-Part-SHA256": checksum(data), "Content-Length": str(len(data)),
                       "Expect": "100-continue"}.items():
        conn.putheader(key, value)
    conn.endheaders()
    answer = b""
    while not answer.endswith(b"\r\n\r\n"):
        piece = conn.sock.recv(1024)
        assert piece
        answer += piece
    assert answer.startswith(b"HTTP/1.1 100 Continue"), answer
    conn.send(data[:1])
    return conn


def run(executable, root, both, lifecycle):
    binary = root / "binary"
    binary.mkdir()
    app = binary / executable.name
    for file in [executable, *executable.parent.glob("*.dll")]:
        shutil.copy2(file, binary / file.name)
    number, cert, key, connect, login = setup(root)
    other_password = secrets.token_hex(12)
    with sqlite3.connect(root / "users.db") as users:
        users.execute("INSERT INTO users VALUES(2,'admin',?,1)", (other_password,))
    users.close()
    base = [app, "--http-port", str(number), "--listen-address", HOST, "--database-path",
            "users.db", "--tls-cert-chain", cert, "--tls-private-key", key, "--threads", "2"]
    db = binary / "uploads.db"
    if both:
        import grpc
        rpc = protocol(root)
        rpc_port = port()
        while rpc_port == number:
            rpc_port = port()
        base.extend(["--grpc-port", str(rpc_port)])
    options = [*base, "--resumable-upload", "both" if both else "http"]

    @contextmanager
    def server(args):
        with process(args, root) as child:
            try:
                headers = login()
                yield http(connect, headers), headers["Token"]
            except Exception:
                if child.poll() is not None:
                    print("Exit", child.returncode, child.stderr.read()[-800:])
                raise

    with server(base) as (call, token):
        call("list", {}, 403)
        assert "resumableUpload" not in json.loads(request(connect, token)[1])
        if both:
            with rpc(rpc_port, cert, token) as invoke:
                caps = invoke("GetCapabilities", {})
                assert caps.upload_file and not caps.HasField("resumable_upload")
                invoke("ListUploads", {}, grpc.StatusCode.PERMISSION_DENIED)
                data = secrets.token_bytes(377)
                result = invoke("UploadFile", [
                    dict(header=dict(directory=str(root), file_name="ordinary.bin", file_size=len(data))),
                    dict(chunk=dict(offset=0, data=data)), dict(commit={})])
                assert result.bytes_written == len(data)
                assert (root / "ordinary.bin").read_bytes() == data
        assert not db.exists() and not (root / "uploads.db").exists()
    print("resumption off by default, no state database")
    head = secrets.token_bytes(8 * 1024 * 1024)
    tail = secrets.token_bytes(377)
    full = head + tail
    first = begin(root, "断点.bin", full)
    first["requestId"] = "00ff" * 8
    target = root / first["fileName"]
    with server(options) as (call, token):
        assert db.is_file() and not (root / "uploads.db").exists()
        caps = json.loads(request(connect, token)[1])["resumableUpload"]
        assert caps["crossProtocol"] == both and caps["checkpointBytes"] == len(head)
        http(connect, {})("list", {}, 401)
        initial = call("begin", first)
        assert initial["digestMode"] == "STREAMING" and initial["state"] == "OPEN"
        ref = {"uploadId": initial["uploadId"]}
        assert call("begin", first) == initial
        status, body = request(connect, username="admin", password=other_password)
        assert status == 200
        admin = {"username": "admin", "Token": json.loads(body)["Token"]}
        other = http(connect, admin)
        assert not other("list", {})["uploads"]
        other("status", ref, 404)
        other("abort", ref, 404)
        with closing(stalled(connect, {"username": "user", "Token": token}, ref, head)):
            assert call("status", ref)["state"] == "WRITING"
            assert call("list", {"state": "WRITING"})["uploads"][0]["uploadId"] == ref["uploadId"]
            part(call, ref, 0, tail, 409)
            call("abort", ref, 409)
            if both:
                with rpc(rpc_port, cert, admin["Token"]) as invoke:
                    invoke("GetUploadStatus", dict(upload_id=bytes.fromhex(ref["uploadId"])),
                           grpc.StatusCode.NOT_FOUND)
        for _ in range(100):
            if call("status", ref)["state"] == "OPEN":
                break
            time.sleep(.01)
        else:
            raise AssertionError("Writer lease was not released")
        assert not target.exists()
        call("begin", dict(first, fileName="different"), 409)
        call("begin", begin(binary, "uploads.db", b""), 403)
        call("commit", dict(ref, sha256=checksum(full)), 409)
        # A short final read or an extra chunk must not advance the checkpoint,
        # even if a complete buffer was already passed to the file worker.
        block = head[:256 * 1024]
        fields = {"Upload-Id": ref["uploadId"], "Upload-Offset": "0",
                  "Upload-Part-SHA256": checksum(block), "Upload-Part-Length": str(len(block))}
        for chunks in ([block, tail], [block[:17], block[17:-1]]):
            call("write", iter(chunks), 400, fields, chunked=True)
            assert call("status", ref)["committedOffset"] == "0"
        part(call, ref, 0, tail, 422, "00" * 32)
        assert call("status", ref)["committedOffset"] == "0"
        progress = part(call, ref, 0, head)
        assert progress["committedOffset"] == str(len(head))
        assert progress["prefixSha256"] == checksum(head)
        assert not target.exists()
        stage = next(root.glob(".netdisk-upload-*.part"))
        assert stage.stat().st_size == len(head)
        part(call, ref, 0, b"x", 409)
        if both:
            with rpc(rpc_port, cert, token) as invoke:
                info = invoke("GetCapabilities", {}).resumable_upload
                assert info.cross_protocol and info.checkpoint_bytes == len(head)
                invoke("GetFileInfo", {"path": str(stage)}, grpc.StatusCode.PERMISSION_DENIED)
                invoke("GetFileInfo", {"path": str(db)}, grpc.StatusCode.PERMISSION_DENIED)
                assert invoke("ListUploads", {}).uploads[0].committed_offset == len(head)
    print("persistent checkpoint and metadata")
    with stage.open("ab") as stream:
        stream.write(b"uncommitted")
    commit = dict(ref, sha256=checksum(full))
    with server(options) as (call, token):
        assert call("status", ref) == progress
        if both:
            with rpc(rpc_port, cert, token) as invoke:
                id_bytes = bytes.fromhex(ref["uploadId"])
                header = dict(upload_id=id_bytes, offset=len(head))
                chunk = dict(offset=len(head), data=tail)
                digest = dict(offset=len(head), length=len(tail), sha256=bytes.fromhex(checksum(tail)))
                invoke("WriteUpload", [dict(header=header), dict(chunk=chunk)],
                       grpc.StatusCode.INVALID_ARGUMENT)
                step = invoke("WriteUpload", [dict(header=header), dict(chunk=chunk),
                                               dict(part_digest=digest)])
                assert step.state == "READY"
                assert invoke("GetUploadStatus", dict(upload_id=id_bytes)) == step
        else:
            assert part(call, ref, len(head), tail, chunked=True)["state"] == "READY"
        call("commit", ref, 400)
        call("commit", dict(ref, sha256=checksum(head)), 422)
        receipt = call("commit", commit)
        assert receipt["sha256"] == checksum(target.read_bytes()) == checksum(full)
        assert receipt["bytesWritten"] == str(len(full)) and not stage.exists()
        assert call("commit", commit) == receipt
        call("abort", ref, 409)
        call("commit", dict(ref, sha256=checksum(head)), 409)
        if both:
            with rpc(rpc_port, cert, token) as invoke:
                playback = invoke("CommitUpload", dict(upload_id=id_bytes, sha256=bytes.fromhex(checksum(full))))
                assert playback.committed_at_ms == receipt["committedAtMs"]
    print("restart, resume, commit and replay")
    target.write_bytes(b"newer version")
    with server([*options, "--upload-verification", "readback"]) as (call, token):
        assert call("commit", commit) == receipt
        assert target.read_bytes() == b"newer version"
        assert call("begin", first)["receipt"] == receipt
        empty = begin(root, "zero", b"")
        empty.update(digestMode="PRECOMPUTED", sha256=checksum(b""))
        record = call("begin", empty)
        assert record["state"] == "READY"
        assert call("commit", dict(uploadId=record["uploadId"]))["bytesWritten"] == "0"
        assert (root / "zero").read_bytes() == b""
        page = call("list", {"limit": 1})
        assert page["nextId"] and len(page["uploads"]) == 1
        assert call("list", dict(afterId=page["nextId"]))["uploads"]
        replace = dict(begin(root, target.name, tail), confirmed=True)
        another = dict(uploadId=call("begin", replace)["uploadId"])
        part(call, another, 0, tail, chunked=True)
        target.write_bytes(b"concurrent change")
        call("commit", dict(another, sha256=checksum(tail)), 409)
        for _ in range(2):
            assert call("abort", another)["state"] == "ABORTED"
        if both:
            with rpc(rpc_port, cert, token) as invoke:
                args = dict(request_id=secrets.token_bytes(16),
                            file=dict(directory=str(root), file_name="grpc.bin", file_size=len(tail)))
                created = invoke("BeginUpload", args)
                key = dict(upload_id=created.upload_id)
                assert invoke("AbortUpload", key).state == "ABORTED"
                assert call("status", dict(uploadId=created.upload_id.hex()))["state"] == "ABORTED"
        assert not list(root.glob(".netdisk-upload-*.part"))
    print("readback, empty, pagination, races and abort")
    with sqlite3.connect(db) as con:
        assert con.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        assert con.execute("SELECT count(*) FROM upload_receipts").fetchone()[0] == 2
    con.close()

    # Seed the two crash boundaries around the same-directory rename, plus
    # one ambiguous case. Never change a database while the server owns it.
    with server(options) as (call, token):
        samples = []
        for name in ("moved", "pending", "uncertain", "expired", "corrupt"):
            key = call("begin", begin(root, name, tail))["uploadId"]
            item = {"uploadId": key}
            part(call, item, 0, tail)
            samples.append((item, root / f".netdisk-upload-{key}.part"))
        call("begin", begin(root, "quota", b"") | {"fileSize": str(65 * 1024**3)}, 429)
    with sqlite3.connect(db) as con:
        for item, _ in samples[:3]:
            con.execute("UPDATE upload_sessions SET state='PUBLISHING' WHERE id=?",
                        (bytes.fromhex(item["uploadId"]),))
        con.execute("UPDATE upload_sessions SET expires=0 WHERE id=?",
                    (bytes.fromhex(samples[3][0]["uploadId"]),))
    con.close()
    samples[0][1].rename(root / "moved")
    samples[2][1].unlink()
    (root / "uncertain").write_bytes(b"external file")
    samples[4][1].write_bytes(b"x" * len(tail))
    with server(options) as (call, token):
        states = [call("status", item)["state"] for item, _ in samples]
        assert states == ["COMMITTED", "READY", "IN_DOUBT", "EXPIRED", "READY"], states
        assert not samples[3][1].exists()
        for (item, _), code in zip(samples, (200, 200, 409, 410, 422)):
            call("commit", dict(item, sha256=checksum(tail)), code)
        assert (root / "moved").read_bytes() == (root / "pending").read_bytes() == tail
        assert (root / "uncertain").read_bytes() == b"external file"
        assert not (root / "corrupt").exists()
        call("abort", samples[4][0])
    print("publish recovery, uncertain target, expiry, quota and damaged prefix")
    if lifecycle:
        driver = binary / lifecycle.name
        shutil.copy2(lifecycle, driver)
        with process([driver, "--resumable-upload"], root) as child:
            assert command(child, f"{number} 0 2") == "ready"
            headers = login()
            call = http(connect, headers)
            key = call("begin", begin(root, "stopped", tail))["uploadId"]
            item = {"uploadId": key}
            with closing(stalled(connect, headers, item, tail)):
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=8) == 0
        with server(options) as (call, token):
            assert call("status", item)["committedOffset"] == "0"
            part(call, item, 0, tail)
            call("commit", dict(item, sha256=checksum(tail)))
            assert (root / "stopped").read_bytes() == tail
        print("graceful shutdown during body wait and resume")
    shutil.copyfile(root / "users.db", root / "other.db")
    changed = ["other.db" if arg == "users.db" else arg for arg in options]
    result = subprocess.run(changed, cwd=root, capture_output=True, timeout=10)
    assert result.returncode and b"Incompatible uploads.db" in result.stderr, result.stderr
    print("user database mismatch rejected")
    if both:
        # Start with only the RPC interface enabled and use a single stream
        # containing two independent checkpoints. Then switch to HTTPS only.
        rpc_only = ["grpc" if value == "both" else value for value in options]
        with server(rpc_only) as (call, token):
            call("list", {}, 403)
            assert "resumableUpload" not in json.loads(request(connect, token)[1])
            with rpc(rpc_port, cert, token) as invoke:
                caps = invoke("GetCapabilities", {})
                assert caps.HasField("resumable_upload") and not caps.resumable_upload.cross_protocol
                pieces = [head[:256 * 1024], tail]
                content = b"".join(pieces)
                args = dict(request_id=secrets.token_bytes(16), digest_mode=1,
                            sha256=hashlib.sha256(content).digest(),
                            file=dict(directory=str(root), file_name="two.bin", file_size=len(content)))
                key = invoke("BeginUpload", args).upload_id
                messages = [dict(header=dict(upload_id=key, offset=0))]
                start = 0
                for data in pieces:
                    messages.append(dict(chunk=dict(offset=start, data=data)))
                    messages.append(dict(part_digest=dict(offset=start, length=len(data),
                                                         sha256=hashlib.sha256(data).digest())))
                    start += len(data)
                assert invoke("WriteUpload", messages).state == "READY"
                assert invoke("CommitUpload", dict(upload_id=key)).sha256 == args["sha256"]
                assert (root / "two.bin").read_bytes() == content
        http_only = ["http" if value == "both" else value for value in options]
        with server(http_only) as (call, token):
            assert call("status", dict(uploadId=key.hex()))["receipt"]["sha256"] == checksum(content)
            with rpc(rpc_port, cert, token) as invoke:
                caps = invoke("GetCapabilities", {})
                assert caps.upload_file and not caps.HasField("resumable_upload")
                invoke("ListUploads", {}, grpc.StatusCode.PERMISSION_DENIED)
        print("protocol-specific switches and multi-part gRPC stream")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        run(args.app.resolve(), Path(temp), args.grpc, args.lifecycle)
