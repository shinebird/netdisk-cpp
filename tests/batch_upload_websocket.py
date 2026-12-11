"""Batch upload receipt tests using only the Python standard library."""
import base64
from contextlib import ExitStack, contextmanager
import hashlib
import http.client
import io
import json
import os
import struct
import tarfile
import time

from batch_upload_http import ENDPOINT, headers


ROOT = "/webSocket/batchUploadFiles"


class Frames:
    def __init__(self, sock, reader):
        self.sock = sock
        self.reader = reader

    def send(self, opcode, data):
        # All client commands in this fixture are short, single-frame messages.
        assert len(data) < 126
        mask = os.urandom(4)
        payload = bytes(x ^ mask[i % 4] for i, x in enumerate(data))
        self.sock.sendall(bytes([0x80 | opcode, 0x80 | len(data)]) + mask + payload)

    def receive(self, expected_opcode):
        while True:
            flags, length = struct.unpack("BB", self.reader.read(2))
            assert flags & 0x80 and length < 128
            if length == 126:
                length, = struct.unpack(">H", self.reader.read(2))
            elif length == 127:
                length, = struct.unpack(">Q", self.reader.read(8))
            data = self.reader.read(length)
            assert len(data) == length
            opcode = flags & 15
            if opcode == 9:
                self.send(10, data)
                continue
            assert opcode == expected_opcode, (opcode, data)
            return data

    def message(self, sockjs=True):
        data = self.receive(1)
        if sockjs:
            assert data.startswith(b"a"), data
            data, = json.loads(data[1:])
        return json.loads(data)

    def command(self, message, sockjs=True):
        text = json.dumps(message)
        self.send(1, (json.dumps([text]) if sockjs else text).encode())

    def sync(self):
        # Beast processes the preceding application message before it reads the next ping.
        self.send(9, b"ready")
        assert self.receive(10) == b"ready"


@contextmanager
def websocket(connect, credentials, path, *, absolute=False):
    conn = connect()
    try:
        key = base64.b64encode(os.urandom(16)).decode()
        conn.request("GET", path if absolute else ROOT + path, headers={**credentials, "Connection": "Upgrade", "Upgrade": "websocket",
                     "Sec-WebSocket-Key": key, "Sec-WebSocket-Version": "13"})
        with conn.sock.makefile("rb") as reader:
            status = reader.readline()
            assert status.split()[1] == b"101", status
            fields = http.client.parse_headers(reader)
            digest = hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
            assert fields["Sec-WebSocket-Accept"] == base64.b64encode(digest).decode()
            yield Frames(conn.sock, reader)
    finally:
        conn.close()


def verify_receipts(root, request, connect, auth):
    status, _, info = request(ROOT + "/info?t=1")
    assert status == 200 and json.loads(info)["websocket"] is True
    # Check the HTTP handshake before any WebSocket session is allocated.
    upgrade = {"Connection": "Upgrade", "Upgrade": "websocket",
               "Sec-WebSocket-Version": "13", "Sec-WebSocket-Key": base64.b64encode(os.urandom(16)).decode(),
               "username": "", "Token": ""}
    for path in (ROOT + "/websocket", ROOT + "/000/client/websocket", ROOT + "/receivedFiles",
                 "/webSocket/downloadAndExtract/websocket"):
        assert request(path, upgrade)[0] == 401
    status, fields, _ = request("/service/websocket/ticket", body="{}")
    assert status == 200
    cookie = fields["Set-Cookie"]
    assert all(flag in cookie for flag in ("Secure", "HttpOnly", "SameSite=Strict", "Path=/webSocket/"))
    credential = {"Cookie": cookie.split(";", 1)[0]}
    assert request(ROOT + "/websocket", {**upgrade, **credential, "Origin": "https://untrusted.invalid"})[0] == 401
    conn = connect()
    host = conn.host if ":" not in conn.host else "[" + conn.host + "]"
    conn.close()
    with websocket(connect, {**credential, "Origin": f"https://{host}:{conn.port}"}, "/websocket") as ws:
        assert ws.message(False)["currentId"] > 0
    target = root / "receipt test"
    target.mkdir()
    data = os.urandom(256 * 1024)
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as archive:
        folder = tarfile.TarInfo("folder/")
        folder.type = tarfile.DIRTYPE
        archive.addfile(folder)
        for name, payload in (("one", data), ("two", data), ("empty", b"")):
            info = tarfile.TarInfo("folder/" + name)
            info.size = len(payload)
            archive.addfile(info, io.BytesIO(payload))
    body = buf.getvalue()
    with ExitStack() as stack:
        with websocket(connect, auth, "/000/first/websocket") as first:
            assert first.receive(1) == b"o"
            session = first.message()["currentId"]
            assert 0 < session < 2**53
            upload = connect()
            stack.callback(upload.close)
            upload.putrequest("POST", ENDPOINT)
            for name, value in {**auth, **headers(target, "tar"), "remoteId": str(session),
                                "Content-Length": str(len(body))}.items():
                upload.putheader(name, value)
            upload.endheaders()
            upload.send(body[:131072])
            assert first.message() == {"remoteId": session, "receivedId": 1}
        # The second file starts while disconnected. Leave the third header unsent.
        upload.send(body[131072:393216])
        deadline = time.monotonic() + 10
        while not (target / "folder/two").exists():
            assert time.monotonic() < deadline, "Extraction stopped with the subscriber offline"
            time.sleep(.01)
        second = stack.enter_context(websocket(connect, auth, "/000/second/websocket"))
        assert second.receive(1) == b"o" and second.message()["currentId"] != session
        second.command({"id": session})
        second.sync()
        upload.send(body[393216:])
        assert second.message() == {"remoteId": session, "receivedId": 3}
        response = upload.getresponse()
        assert response.status == 200 and response.read() == b""
        assert (target / "folder/empty").read_bytes() == b""
        assert all((target / "folder" / name).read_bytes() == data for name in ("one", "two"))

        relay = stack.enter_context(websocket(connect, auth, "/receivedFiles"))
        assert 0 < relay.message(False)["currentId"] < 2**31
        raw = stack.enter_context(websocket(connect, auth, "/websocket"))
        raw_id = raw.message(False)["currentId"]
        for destination, receiver, sockjs in ((raw_id, raw, False), (session, second, True)):
            receipt = {"remoteId": destination, "receivedId": 4}
            relay.command(receipt, False)
            assert receiver.message(sockjs) == receipt
        # A replacement can arrive before the original connection notices the disconnect.
        replacement = stack.enter_context(websocket(connect, auth, "/000/third/websocket"))
        assert replacement.receive(1) == b"o" and replacement.message()["currentId"] != raw_id
        replacement.command({"id": raw_id})
        replacement.sync()
        receipt = {"remoteId": raw_id, "receivedId": 5}
        relay.command(receipt, False)
        assert replacement.message() == receipt
        # Receiving an unusable optional header must not change the HTTP result.
        assert request(ENDPOINT, {**headers(target, "tar"), "remoteId": "bad"}, body)[0] == 200
    print("PASS: batch WebSocket receipts, empty files, omitted directories, reconnect during "
          "one POST, no replay, independent subscribers and native Java relay framing")
    verify_upload_responsiveness(root, request, connect, auth)


def verify_upload_responsiveness(root, request, connect, auth):
    count = 1024
    destination = root / "slow subscriber"
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as archive:
        for index in range(count):
            archive.addfile(tarfile.TarInfo(f"entry-{index}"))
    body = buf.getvalue()
    with websocket(connect, auth, "/websocket") as slow:
        session = slow.message(False)["currentId"]
        # Leave this subscriber unread for the rest of the upload.
        upload = connect()
        try:
            upload.putrequest("POST", ENDPOINT)
            for name, value in {**auth, **headers(destination, "tar"), "remoteId": str(session),
                                "Content-Length": str(len(body))}.items():
                upload.putheader(name, value)
            upload.endheaders()
            width = len(body) // 4
            for offset in range(0, width * 3, width):
                upload.send(body[offset:offset + width])
                if offset == 0:
                    deadline = time.monotonic() + 10
                    while not (destination / "entry-0").exists():
                        assert time.monotonic() < deadline, "Archive worker did not start"
                        time.sleep(.01)
                status, _, reply = request(ROOT + "/info", timeout=5)
                assert status == 200 and json.loads(reply)["websocket"] is True
            upload.send(body[width * 3:])
            response = upload.getresponse()
            assert (response.status, response.read()) == (200, b"")
            assert sum(1 for _ in destination.iterdir()) == count
        finally:
            upload.close()
    print("PASS: concurrent HTTPS requests during 1024-file upload with unread WebSocket")
