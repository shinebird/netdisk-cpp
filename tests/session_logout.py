"""Session logout, cross-protocol invalidation and transfer continuity on private TLS."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, ExitStack
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import tempfile
import threading
import time
from urllib.parse import quote, urlencode

from batch_download import item_url
from batch_upload_websocket import websocket
from native_upload import Fixture
from resumable_upload import begin, checksum, http, part, protocol, stalled
from server import process, request
from work_modes import command


LOGOUT = "/service/session/logout"
FILES = "/service/file/download/"
BATCH = "/service/file/batchDownload/"
MIB = 1024 * 1024


def encode(text):
    return base64.b64encode(quote(str(text), safe="").encode()).decode()


def exercise(f, args):
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'admin',?,1)", (f.secret + 'A',))

    def check(login, code=200):
        status, body = request(f.connect, login["Token"], login["username"])
        assert status == code, (code, status)
        if code == 200:
            caps = json.loads(body)
            assert caps["sessionLogout"] and caps["logoutAllSessions"]

    def send(path, credentials, body=None, expected=200, **headers):
        with closing(f.connect()) as conn:
            data = json.dumps(body).encode() if isinstance(body, dict) else body
            conn.request("GET" if body is None else "POST", path, data,
                         {"Origin": f.origin, "Content-Type": "application/json", **credentials, **headers})
            res = conn.getresponse()
            raw = res.read()
            assert res.status in (expected if isinstance(expected, tuple) else (expected,)), (
                path.split("?")[0], res.status, expected)
            return raw, res.headers

    def logout(login, data=None, expected=200):
        raw, headers = send(LOGOUT, login, {} if data is None else data, expected)
        if expected == 200:
            assert headers["Cache-Control"] == "no-store"
            info = json.loads(raw)
            assert info["logoutStatus"] == "success"
            assert info["scope"] == (data or {}).get("scope", "CURRENT")
            return info["revokedSessions"]

    def prepare(login, archive=False):
        route = FILES + ("archive/" if archive else "")
        obj = {"paths": [str(leaf)]} if archive else {"path": str(leaf)}
        raw, fields = send(route + "prepare", login, obj)
        key = json.loads(raw)["downloadId"]
        return route + ("save?id=" if archive else "save/") + key, {
            "Cookie": fields["Set-Cookie"].split(";", 1)[0]}

    def batch(login):
        return json.loads(send(BATCH + "create", login, {"path": str(f.destination)})[0])

    def ws_cookie(login):
        _, headers = send("/service/websocket/ticket", login, {})
        return {"Cookie": headers["Set-Cookie"].split(";", 1)[0], "Origin": f.origin}

    def refused(cookie):
        send("/webSocket/batchUploadFiles/websocket", cookie, expected=401, Connection="Upgrade",
             Upgrade="websocket", **{"Sec-WebSocket-Version": "13",
                                     "Sec-WebSocket-Key": base64.b64encode(os.urandom(16)).decode()})

    def admin_login():
        status, body = request(f.connect, username="admin", password=f.secret + 'A')
        assert status == 200
        return {"username": "admin", "Token": json.loads(body)["Token"]}

    leaf = f.destination / "数据.txt"
    leaf.write_bytes(b"hello")
    all_sessions = {"scope": "ALL", "password": f.secret}
    if args.grpc:
        import grpc
        client = protocol(f.root)

        def rpc(login):
            return client(f.rpc, f.root / "grpc-test-cert.pem", login["Token"])

    with process(f.enabled, f.root):
        login = f.login()
        check(login)
        if args.short_token:
            item = batch(login)
            delay = item["expiresAtMs"] / 1000 - time.time()
            assert 0 < delay <= 5, "Use the isolated five-second login test image"
            with websocket(f.connect, ws_cookie(login), "/websocket") as channel:
                channel.message(False)
                time.sleep(delay + .3)
                channel.sync()
                logout(login, expected=401)
                send(item_url(item["items"][0]), {}, expected=401)
                check(f.login())
            print("PASS expiry blocks new calls without explicit logout notification")
            return
        other = f.login()
        admin = admin_login()
        logout({}, expected=401)
        for obj in ({"scope": "OTHER"}, {"scope": "ALL"}, {"scope": "ALL", "password": ""},
                    {"scope": "CURRENT", "password": f.secret}, {"username": "admin"},
                    {"scope": 1}, b"[]", b"{"):
            logout(login, obj, 400)
        send(LOGOUT, login, {}, 400, Origin="https://localhost")
        send(LOGOUT, login, {}, 400, **{"Content-Type": "text/plain"})
        send(LOGOUT + "?scope=ALL", login, {}, 401)
        send(LOGOUT, login, b" " * 16385, 413)
        with closing(f.connect()) as conn:
            conn.putrequest("POST", LOGOUT)
            for key, value in {**login, "Content-Length": "2", "Content-Type": "application/json"}.items():
                conn.putheader(key, value)
            conn.putheader("Token", login["Token"])
            conn.endheaders(b"{}")
            assert conn.getresponse().status == 400
        logout(login, dict(scope="ALL", password="wrong"), 403)
        check(login)
        check(other)
        check(admin)
        print("PASS invalid scope, body, duplicate headers, origin, password and authentication")

        cookie = ws_cookie(login)
        file_ticket = prepare(login)
        archive_ticket = prepare(login, True)
        resumable = prepare(login)
        assert send(*resumable, expected=206, Range="bytes=0-1")[0] == b"he"
        grant = batch(login)
        second = batch(other)
        for _ in range(2):
            batch(login)
        with ExitStack() as stack:
            ws = stack.enter_context(websocket(f.connect, cookie, "/websocket"))
            progress = stack.enter_context(websocket(f.connect, login, "/webSocket/downloadAndExtract/websocket",
                                                      absolute=True))
            separate = stack.enter_context(websocket(f.connect, other, "/websocket"))
            relay = stack.enter_context(websocket(f.connect, login, "/receivedFiles"))
            for channel in (ws, progress, separate, relay):
                channel.message(False)
            assert logout(login) == 1
            for channel in (ws, progress):
                assert channel.receive(8)[:2] == b"\x03\xe9"
            separate.sync()
            relay.sync()
        refused(cookie)
        logout(login, expected=401)
        check(login, 401)
        check(other)
        check(admin)
        send(*file_ticket, expected=410)
        send(*archive_ticket, b"", 410)
        send(*resumable, expected=410, Range="bytes=2-")
        send(item_url(grant["items"][0]), {}, expected=401)
        assert send(item_url(second["items"][0]), {})[0] == b"hello"
        assert len(json.loads(send(BATCH + "list", other, {})[0])["batches"]) == 1
        for _ in range(4):
            prepare(other)
            prepare(other, True)
        for _ in range(3):
            batch(other)
        print("PASS CURRENT, released quotas, old cookies, new Range, progress close and intact relay")

        fresh = f.login()
        if args.grpc:
            with rpc(login) as call:
                call("GetCapabilities", {}, grpc.StatusCode.UNAUTHENTICATED)
                call("Logout", {}, grpc.StatusCode.UNAUTHENTICATED)
            with rpc(fresh) as call:
                caps = call("GetCapabilities", {})
                assert caps.session_logout and caps.logout_all_sessions
                for obj in (dict(scope=3), dict(scope=2), dict(scope=1, password=f.secret)):
                    call("Logout", obj, grpc.StatusCode.INVALID_ARGUMENT)
                call("Logout", dict(scope=2, password="wrong"), grpc.StatusCode.PERMISSION_DENIED)
                assert call("Logout", {}).scope == 1
                call("GetCapabilities", {}, grpc.StatusCode.UNAUTHENTICATED)
            check(fresh, 401)
            fresh = f.login()
        with websocket(f.connect, ws_cookie(other), "/websocket") as observer:
            observer.message(False)
            if args.grpc:
                with rpc(fresh) as call:
                    out = call("Logout", dict(scope=2, password=f.secret))
                    assert out.revoked_sessions == 2 and out.scope == 2
            else:
                assert logout(fresh, all_sessions) == 2
            assert observer.receive(8)[:2] == b"\x03\xe9"
        check(other, 401)
        check(fresh, 401)
        check(admin)
        send(item_url(second["items"][0]), {}, expected=401)
        new_admin = admin_login()
        assert logout(admin, dict(scope="ALL", password=f.secret+"A")) == 2
        check(new_admin, 401)
        print("PASS ALL, account isolation and protocol parity")

        for _ in range(4):
            start = threading.Barrier(3)
            login = f.login()

            def revoke(use_rpc):
                start.wait(timeout=6)
                if use_rpc:
                    tls = grpc.ssl_channel_credentials((f.root / "grpc-test-cert.pem").read_bytes())
                    with grpc.secure_channel(f"127.0.0.1:{f.rpc}", tls) as ch:
                        try:
                            ch.unary_unary("/netdisk.transfer.v1.Transfer/Logout")(
                                b"", metadata=(("authorization", "Bearer " + login["Token"]),), timeout=6)
                            return 1
                        except grpc.RpcError as e:
                            assert e.code() == grpc.StatusCode.UNAUTHENTICATED
                            return 0
                raw, headers = send(LOGOUT, login, {}, (200, 401))
                return int(b'"success"' in raw)

            with ThreadPoolExecutor(2) as pool:
                jobs = [pool.submit(revoke, v) for v in (False, args.grpc)]
                start.wait(timeout=6)
                assert sum(j.result() for j in jobs) == 1
        old = f.login()
        with ThreadPoolExecutor(2) as pool:
            removal = pool.submit(logout, old, all_sessions)
            concurrent = pool.submit(f.login)
            count = removal.result()
            assert count in (1, 2)
            check(concurrent.result(), 401 if count == 2 else 200)
        check(old, 401)
        newest = f.login()
        logout(old, all_sessions, 401)
        check(newest)
        assert logout(newest, all_sessions) >= 1
        stale = f.login()
        for _ in range(10):
            latest = f.login()
        logout(stale, all_sessions, 401)
        assert logout(latest, all_sessions) == 10
        print("PASS concurrent logout, new login, stale ALL retry and LRU")

        # Both requests have been accepted before logout. Neither body is complete yet.
        login = f.login()
        data = os.urandom(9*MIB + 377)
        leaf.write_bytes(data)
        url = "/service/file/download?" + urlencode({"path": encode(leaf)})
        with closing(f.connect()) as up, closing(f.connect()) as down:
            up.putrequest("POST", "/service/file/upload")
            info = dict(path=encode(f.destination), fileName=encode("ordinary.bin"),
                        size=len(data), confirmed=False)
            for k, v in {**login, "info": json.dumps(info), "Expect": "100-continue",
                         "Content-Length": str(len(data))}.items():
                up.putheader(k, v)
            up.endheaders()
            with up.sock.makefile("rb") as reader:
                assert reader.readline().split()[1] == b"100"
                while (line := reader.readline()) != b"\r\n":
                    assert line
            up.send(data[:377])
            down.connect()
            down.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
            down.request("GET", url, headers=login)
            res = down.getresponse()
            assert res.status == 200
            prefix = res.read(377)
            assert logout(login) == 1
            send(url, login, expected=401, Range="bytes=377-")
            up.send(data[377:])
            reply = up.getresponse()
            assert reply.status == 200 and reply.read() == b"true"
            assert checksum((f.destination / "ordinary.bin").read_bytes()) == checksum(data)
            assert checksum(prefix + res.read()) == checksum(data)
        login = f.login()
        suffix = send(url, login, expected=206, Range="bytes=377-")[0]
        assert checksum(prefix + suffix) == checksum(data)
        print("PASS in-flight upload/download, new Range rejection, login and resume")

        initial = http(f.connect, login)
        head, tail = data[:8*MIB], data[8*MIB:]
        key = initial("begin", begin(f.destination, "resume.bin", data))["uploadId"]
        ref = dict(uploadId=key)
        with closing(stalled(f.connect, login, ref, head)) as writing:
            assert initial("status", ref)["state"] == "WRITING"
            assert logout(login) == 1
            writing.send(head[1:])
            res = writing.getresponse()
            assert res.status == 200 and json.loads(res.read())["committedOffset"] == str(len(head))
        initial("status", ref, 401)
        part(initial, ref, len(head), tail[:377], 401)
        initial("commit", dict(ref, sha256=checksum(data)), 401)
        after = f.login()
        if args.grpc:
            with rpc(after) as call:
                key_bytes = bytes.fromhex(key)
                assert call("GetUploadStatus", dict(upload_id=key_bytes)).committed_offset == len(head)
                offset = len(head)
                messages = [dict(header=dict(upload_id=key_bytes, offset=offset))]
                for i in range(0, len(tail), 262144):
                    messages.append(dict(chunk=dict(offset=offset+i, data=tail[i:i+262144])))
                messages.append(dict(part_digest=dict(offset=offset, length=len(tail),
                                                      sha256=bytes.fromhex(checksum(tail)))))
                # Wait for the server to own this part before revoking its login over HTTPS.
                release = threading.Event()

                def delayed():
                    yield from messages[:2]
                    assert release.wait(8)
                    yield from messages[2:]

                with ThreadPoolExecutor(1) as pool:
                    writing = pool.submit(call, "WriteUpload", delayed())
                    try:
                        control = http(f.connect, after)
                        until = time.monotonic() + 5
                        while control("status", ref)["state"] != "WRITING":
                            assert time.monotonic() < until and not writing.done()
                            time.sleep(.02)
                        assert logout(after) == 1
                    finally:
                        release.set()
                    assert writing.result().state == "READY"
                call("CommitUpload", dict(upload_id=key_bytes), grpc.StatusCode.UNAUTHENTICATED)
            after = f.login()
            print("PASS HTTPS logout during gRPC write and rejection of subsequent gRPC commit")
        else:
            part(http(f.connect, after), ref, len(head), tail)
        receipt = http(f.connect, after)("commit", dict(ref, sha256=checksum(data)))
        assert receipt["sha256"] == checksum(data) == checksum((f.destination / "resume.bin").read_bytes())
        assert logout(after) == 1
        assert http(f.connect, f.login())("commit", dict(ref, sha256=checksum(data))) == receipt
        print("PASS active checkpoint, reauthentication, committed receipt replay and SHA-256")
        if args.browser:
            script = Path(__file__).resolve().parents[1] / "frontend/tests/session-logout.mjs"
            source = f.root / "session-retry.bin"
            source.write_bytes(data)
            subprocess.run(["node", script, f.origin, f.destination, source], check=True, timeout=170,
                           env={**os.environ, "NETDISK_TEST_PASSWORD": f.secret})
            assert checksum((f.destination / source.name).read_bytes()) == checksum(data)

    if args.lifecycle:
        with process([args.lifecycle.resolve()], f.root) as app:
            assert command(app, f"{f.origin.rsplit(':',1)[1]} 0 3") == "ready"
            login = f.login()
            with websocket(f.connect, ws_cookie(login), "/websocket") as channel:
                channel.message(False)
                with ThreadPoolExecutor(1) as pool:
                    task = pool.submit(logout, login)
                    assert channel.receive(8)[:2] == b"\x03\xe9"
                    app.stdin.write("stop\n")
                    app.stdin.flush()
                    assert task.result() == 1
                    assert app.wait(timeout=8) == 0
        print("PASS shutdown with logout close in progress")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--short-token", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="session-") as directory:
        exe = args.exe.resolve()
        exercise(Fixture(Path(directory), exe, exe, args.grpc), args)
