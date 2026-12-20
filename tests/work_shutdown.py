"""Bounded archive admission, slow peers and requestStop / SIGINT on loopback TLS."""
from contextlib import ExitStack, closing
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import time
from urllib.parse import urlencode

from batch_send_http import encoded
from batch_upload_http import ENDPOINT, headers, tar
from server import port, process, released, request
from batch_upload_websocket import websocket
from work_modes import command, setup


def run(root, lifecycle, client=None):
    number, _, _, connect, login = setup(root)
    archive = tar([("data", os.urandom(65536 + 377))])
    source = root / "slow.bin"
    source.write_bytes(os.urandom(12 * 1024 * 1024 + 377))

    rpc = port() if client else 0
    while rpc == number:
        rpc = port()
    for threads, action in [(1, "stop"), (3, "signal")]:
        scratch = root / f"temporary-{threads}"
        scratch.mkdir()
        os.environ.update(TMP=str(scratch), TEMP=str(scratch), TMPDIR=str(scratch))
        with process([lifecycle], root) as child, ExitStack() as clients:
            assert command(child, f"{number} {rpc} {threads}") == "ready"
            auth = login()

            def pending(index):
                upload = clients.enter_context(closing(connect()))
                upload.putrequest("POST", ENDPOINT)
                for key, value in {**auth, **headers(root / f"{threads}-{index}", "tar")}.items():
                    upload.putheader(key, value)
                upload.putheader("Content-Length", str(len(archive)))
                upload.putheader("Expect", "100-continue")
                upload.endheaders()
                return upload

            def wait_for(active, queued):
                for _ in range(300):
                    stats = command(child, "stats").split()
                    if stats[4:6] == [str(active), str(queued)]:
                        return
                    time.sleep(.01)
                raise AssertionError(stats)

            def interim(upload):
                reply = b""
                while not reply.endswith(b"\r\n\r\n"):
                    data = upload.sock.recv(1024)
                    assert data
                    reply += data
                assert reply.startswith(b"HTTP/1.1 100 Continue"), reply[:100]

            slots = [pending(i) for i in range(12)]
            wait_for(4, 8)
            assert command(child, "mode compact") == "busy"
            overloaded = pending(12)
            # A rejected request must not receive a spurious 100 or consume the next request.
            data = overloaded.sock.recv(1024)
            assert data.startswith(b"HTTP/1.1 503 "), data[:100]
            assert b"connection: close" in data.lower()
            assert request(connect, auth["Token"])[0] == 200
            # Release all callers. Admission order is not TLS connection order.
            for upload in slots:
                upload.send(archive)
            for upload in slots:
                reply = upload.getresponse()
                assert reply.status == 200, reply.status
                reply.read()
            wait_for(0, 0)
            for i in range(12):
                assert (root / f"{threads}-{i}" / "data").read_bytes() == archive[512:512+65536+377]
            assert command(child, "mode compact") == "applied"
            print("PASS 4 active + 8 waiting, HTTP 503 before continue, recovery", threads)

            # Hold the directory cache through the beginning of shutdown. Its five-second
            # retention timer must not delay a one-second graceful deadline.
            cache = root / f"cache-{threads}"
            cache.mkdir()
            (cache / "item").write_bytes(b"cache")
            with closing(connect()) as conn:
                conn.request("GET", "/service/file/download?" + urlencode({"path": encoded(cache)}),
                             headers=auth)
                reply = conn.getresponse()
                assert reply.status == 200 and reply.read().startswith(b"7z")
            assert list(scratch.rglob("directory.7z"))

            # A stalled HTTP response holds a bounded archive producer. Three uploads
            # wait for network data, and two others are queued before 100-continue.
            slow = clients.enter_context(closing(connect()))
            link = "/service/file/download?" + urlencode(
                {"path": encoded(source), "useZip": "true", "compressMethod": "tar"})
            slow.request("GET", link, headers=auth)
            response = clients.enter_context(closing(slow.getresponse()))
            assert response.status == 200
            wait_for(1, 0)
            for i in range(3):
                interim(pending(20 + i))
            pending(23)
            pending(24)
            wait_for(4, 2)
            assert request(connect, auth["Token"])[0] == 200
            # Hold an ordinary upload after temporary file creation as well.
            staging = root / f"staging-{threads}"
            partial = clients.enter_context(closing(connect()))
            partial.putrequest("POST", "/service/file/upload")
            info = json.dumps(dict(path=encoded(staging), fileName=encoded("incomplete.bin"),
                                   size=1048576, confirmed=True))
            for key, value in auth.items():
                partial.putheader(key, value)
            partial.putheader("info", info)
            partial.putheader("Content-Length", "1048576")
            partial.putheader("Expect", "100-continue")
            partial.endheaders()
            interim(partial)
            partial.send(b"partial")
            assert any(staging.iterdir())
            ws = clients.enter_context(websocket(connect, auth, "/websocket"))
            assert ws.message(False)["currentId"] > 0
            if client:
                probe = clients.enter_context(process([client, str(rpc)], root))
                assert command(probe, "check " + auth["Token"]) == "ok"
            # This already accepted login must still be allowed to use the database lane.
            active = clients.enter_context(closing(connect()))
            body = json.dumps({"username": "user", "password": "wrong"}).encode()
            active.putrequest("POST", "/login")
            active.putheader("Content-Length", str(len(body)))
            active.endheaders(body[:-1])
            time.sleep(.08)
            start = time.monotonic()
            child.stdin.write(action + "\n")
            child.stdin.flush()
            assert ws.receive(8)[:2] == struct.pack(">H", 1001)
            ws.send(8, struct.pack(">H", 1001))
            active.send(body[-1:])
            assert active.getresponse().status == 200
            assert child.wait(timeout=6) == 0
            assert time.monotonic() - start < 5
        assert not list(scratch.iterdir()), "archive cache retained after server exit"
        assert not list(staging.iterdir()), "temporary upload leaked or was published"
        released(number)
        if client:
            released(rpc)
            print("PASS gRPC TLS queries with a saturated archive pool and active WSS", threads)
        print("PASS slow archive producer, stalled readers, queued requests, login and shutdown", action)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        run(Path(folder), *(Path(arg).resolve() for arg in sys.argv[1:]))
