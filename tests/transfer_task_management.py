"""Exercise bulk controls with loopback TLS, disposable users and local archives."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import tarfile
import tempfile
import threading
import time

from batch_upload_websocket import websocket
from unittest.mock import patch

from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, process, request
from server_archive_pull import wait
from transfer_socks5 import serving
from transfer_task_list_watch import PATH, SUB, cli, frame, post


def ref(task):
    return {key: task[key] for key in ("taskId", "instanceId")}


def manage(f, auth, action, rows, status=200):
    refs = [ref(t) for t in rows]
    reply = post(f, auth, "manage", dict(action=action, tasks=refs), status)
    if reply:
        assert [ref(item) for item in reply["results"]] == refs
        return [item["result"] for item in reply["results"]]


def execute(f, args, history):
    rpc = protocol(f.root) if args.grpc else None
    transport = "grpc" if rpc else "http"
    command = [*f.base, "--task-history", history]
    db_path = f.root / "bin" / "uploads.db"
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
    payload = os.urandom(65536 + 377)
    src = f.root / "sample.tar"
    with tarfile.open(src, "w") as archive:
        info = tarfile.TarInfo("中文.bin")
        info.size = len(payload)
        archive.addfile(info, io.BytesIO(payload))
    data = dict(taskId=secrets.token_hex(16), source=str(src), destination=str(f.destination))
    if args.previous:
        old = f.root / "bin" / "previous.exe"
        shutil.copy2(args.previous, old)
        with process([old, *command[1:]], f.root):
            auth = f.login()
            f.invoke("manage", "--action", "hide", "--all", code=1, protocol=transport)
            assert not f.invoke("list", protocol=transport)
            if history == "sqlite":
                post(f, auth, "extract", data, 202)
                wait(f, auth, data["taskId"])
        print("PASS previous server, capability guard, no automatic changes")

    with process(command, f.root):
        auth = f.login()
        status, caps = request(f.connect, auth["Token"])
        assert status == 200 and json.loads(caps)["taskManagement"] == dict(
            version=1, maxItems=100, batchStop=True, historyVisibility=True)
        if not args.previous or history != "sqlite":
            post(f, auth, "extract", data, 202)
        first = wait(f, auth, data["taskId"])
        assert not first["hidden"] and len(first["instanceId"]) == 32
        assert (f.destination / "中文.bin").read_bytes() == payload
        failed, = f.invoke("extract", "--source", f.root / "missing", "--directory", f.destination,
                           protocol=transport)
        second = wait(f, auth, failed["taskId"], "FAILED")
        both = [first, second]
        other = dict(username="other", Token=json.loads(request(
            f.connect, username="other", password=f.secret)[1])["Token"])
        assert manage(f, other, "hide", both) == ["NOT_FOUND"] * 2
        for items in ([], [first, first], [first, dict(second, instanceId="")],
                      [dict(first, taskId=secrets.token_hex(16)) for _ in range(101)]):
            manage(f, auth, "hide", items, 400)
        manage(f, auth, "HIDE", both, 400)
        post(f, auth, "manage", dict(action="hide", tasks=[ref(first)], owner=1), 400)
        assert not any(t["hidden"] for t in post(f, auth, "list", {})["tasks"])
        stale = dict(second, instanceId=secrets.token_hex(16))
        assert manage(f, auth, "hide", [first, stale]) == ["HIDDEN", "STALE_INSTANCE"]
        assert manage(f, auth, "hide", both) == ["ALREADY_HIDDEN", "HIDDEN"]
        post(f, auth, "extract", data, 409)
        assert manage(f, auth, "show", both) == ["RESTORED"] * 2
        assert manage(f, auth, "stop", both) == ["ALREADY_FINISHED"] * 2
        with ThreadPoolExecutor(4) as pool:
            outcomes = list(pool.map(lambda _: manage(f, auth, "hide", both), range(4)))
        assert outcomes.count(["HIDDEN"] * 2) == 1 and outcomes.count(["ALREADY_HIDDEN"] * 2) == 3
        manage(f, auth, "show", both)
        print("PASS account isolation, pre-validation, partial results, concurrency and deduplication", history)

        if rpc:
            import grpc
            with rpc(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
                assert call("GetCapabilities", {}).task_management.max_items == 100
                refs = [dict(task_id=bytes.fromhex(row["taskId"]), instance_id=bytes.fromhex(row["instanceId"]))
                        for row in both]
                for action, items in [(0, refs), (257, refs), (2, []), (2, refs * 2),
                                      (2, [refs[0], dict(refs[1], instance_id=b"bad")])]:
                    call("ManageTransferTasks", dict(action=action, tasks=items), grpc.StatusCode.INVALID_ARGUMENT)
                result = call("ManageTransferTasks", dict(action=2, tasks=refs))
                assert [r.result for r in result.results] == [4, 4]
                assert manage(f, auth, "show", both) == ["RESTORED"] * 2
            print("PASS gRPC validation and HTTP visibility parity")

        def command_line(action, *flags, code=0):
            return f.invoke("manage", "--action", action, *flags, protocol=transport, code=code)

        preview = command_line("hide", "--all", "--dry-run")
        assert [item["taskId"] for item in preview] == [first["taskId"]]
        assert preview[0]["result"] == "DRY_RUN"
        command_line("stop", "--all", code=1)
        command_line("stop", "--task", first["taskId"], "--task", first["taskId"], code=1)
        auth = f.login()
        with cli(f, transport, "wss", visibility="hidden") as hidden, cli(
                f, transport, "poll", visibility="visible") as visible:
            assert not hidden.items and len(visible.items) == 2
            for _ in range(2):
                assert manage(f, auth, "hide", both) == ["HIDDEN"] * 2
                hidden.update()
                visible.update()
                assert list(hidden.items) == [second["taskId"], first["taskId"]] and not visible.items
                assert manage(f, auth, "show", both) == ["RESTORED"] * 2
                visible.update()
                hidden.update()
                assert not hidden.items and len(visible.items) == 2
        outcome = command_line("hide", "--task", first["taskId"], "--task", secrets.token_hex(16), code=3)
        assert [item["result"] for item in outcome] == ["HIDDEN", "NOT_FOUND"]
        assert [t["taskId"] for t in f.invoke("list", "--visibility", "hidden", protocol=transport)] == [first["taskId"]]
        assert command_line("show", "--all")[0]["result"] == "RESTORED"
        print("PASS CLI selection, dry run, partial exit, filtered WSS and poll deltas")

        release = threading.Event()
        arrived = threading.Event()

        class Peer(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", "131072")
                self.end_headers()
                self.wfile.write(b"x")
                arrived.set()
                release.wait(30)

        auth = f.login()
        with serving(ThreadingHTTPServer((HOST, 0), Peer)) as port:
            try:
                items = [post(f, auth, "extract", dict(taskId=secrets.token_hex(16),
                         source=f"http://{HOST}:{port}/hold", destination=str(f.root / str(i))), 202)
                         for i in range(4)]
                assert arrived.wait(10)
                for i, item in enumerate(items):
                    renamed = post(f, auth, "rename", dict(**ref(item), displayName=str(i), expectedNameVersion=0))
                    assert renamed["displayName"] == str(i)
                assert manage(f, auth, "hide", items) == ["INVALID_STATE"] * len(items)
                outcomes = command_line("stop", "--all", "--yes")
                assert len(outcomes) == len(items) and all(t["result"] == "STOP_REQUESTED" for t in outcomes)
                for t in items:
                    assert wait(f, auth, t["taskId"], "STOPPED")["nameVersion"] == 1
            finally:
                release.set()
        print("PASS cancellation of active and queued tasks")
        if args.browser:
            script = Path(__file__).resolve().parents[1] / "frontend/tests/transfer-task-management.mjs"
            subprocess.run(["node", script, f.origin, first["taskId"], second["taskId"]], check=True,
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret}, timeout=85)
        auth = f.login()
        manage(f, auth, "show", both)
        assert manage(f, auth, "hide", [first]) == ["HIDDEN"]

    if history == "memory":
        assert not db_path.exists()
        return
    if args.previous:
        with process([old, *command[1:]], f.root):
            auth = f.login()
            assert "hidden" not in wait(f, auth, first["taskId"])
            post(f, auth, "extract", data, 409)
    with process(command, f.root):
        auth = f.login()
        restored = wait(f, auth, first["taskId"])
        assert restored["hidden"] and restored["restored"] and restored["instanceId"] != first["instanceId"]
        assert manage(f, auth, "show", [first]) == ["STALE_INSTANCE"]
        assert manage(f, auth, "show", [restored]) == ["RESTORED"]
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("""CREATE TRIGGER rollback_test BEFORE INSERT ON transfer_task_hidden
                      WHEN (SELECT count(*) FROM transfer_task_hidden)>0
                      BEGIN SELECT RAISE(ABORT,'test'); END""")
    with process(command, f.root):
        auth = f.login()
        items = post(f, auth, "list", {})["tasks"]
        manage(f, auth, "hide", items, 503)
        assert not any(t["hidden"] for t in post(f, auth, "list", {})["tasks"])
    with closing(sqlite3.connect(db_path)) as db, db:
        assert db.execute("SELECT count(*) FROM transfer_task_hidden").fetchone() == (0,)
        db.execute("DROP TRIGGER rollback_test")
    print("PASS SQLite upgrade, restart, rollback, stale selection and downgrade")
    if args.limits:
        with process(command, f.root):
            auth = f.login()
            for i in range(100):
                item = post(f, auth, "extract", dict(taskId=secrets.token_hex(16),
                            source=str(f.root / "missing"), destination=str(f.destination)), 202)
                wait(f, auth, item["taskId"], "FAILED")
            rows = post(f, auth, "list", {})["tasks"]
            assert len(rows) == 100 and all(t["state"] == "FAILED" for t in rows)
            with websocket(f.connect, auth, PATH, absolute=True) as ws:
                ws.command(SUB, False)
                assert frame(ws)["tasks"] == rows
                for size in [1, 10, 100]:
                    for action, outcome in [("hide", "HIDDEN"), ("show", "RESTORED")]:
                        start = time.monotonic()
                        assert manage(f, auth, action, rows[:size]) == [outcome] * size
                        change = frame(ws)
                        assert not change["removed"] and "order" not in change
                        assert [ref(r) for r in change["upsert"]] == [ref(t) for t in rows[:size]]
                        assert all(t["hidden"] == (action == "hide") for t in change["upsert"])
                        print("PASS one WSS delta", size, action, round(1000*(time.monotonic()-start), 2), "ms")
            assert manage(f, auth, "hide", rows) == ["HIDDEN"] * 100
            new = post(f, auth, "extract", dict(taskId=secrets.token_hex(16),
                       source=str(f.root / "missing"), destination=str(f.destination)), 202)
            wait(f, auth, new["taskId"], "FAILED")
            assert manage(f, auth, "show", rows[-1:]) == ["NOT_FOUND"]
        with closing(sqlite3.connect(db_path)) as db, db:
            assert db.execute("SELECT count(*) FROM transfer_task_hidden").fetchone() == (99,)
            db.execute("UPDATE transfer_tasks SET finished=1,expires=2")
        with process(command, f.root):
            assert not post(f, f.login(), "list", {})["tasks"]
        with closing(sqlite3.connect(db_path)) as db:
            assert db.execute("SELECT count(*) FROM transfer_task_hidden").fetchone() == (0,)
        print("PASS hidden history still counts towards quota and expires with the task")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--limits", action="store_true")
    parser.add_argument("--history", choices=["memory", "sqlite", "both"], default="both")
    args = parser.parse_args()
    for history in (["memory", "sqlite"] if args.history == "both" else [args.history]):
        with tempfile.TemporaryDirectory(prefix="management-") as root:
            exe = args.exe.resolve()
            fixture = Tasks(Path(root), exe, exe, args.grpc)
            with patch.dict(os.environ, fixture.env):
                execute(fixture, args, history)
