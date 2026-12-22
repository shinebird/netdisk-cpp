"""Task names on local TLS servers with independent accounts and temporary storage."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import tempfile
from unittest.mock import patch

from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, process, request
from server_archive_pull import wait
from transfer_task_list_watch import cli, frame, PATH, post, SUB, websocket
from transfer_task_management import manage, ref


def edit(row, name):
    return dict(**ref(row), expectedNameVersion=row["nameVersion"], displayName=name)


def lost_rpc(f):
    """An unavailable reply after dispatch must not replay a rename."""
    import grpc
    from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

    schema = descriptor_pb2.FileDescriptorSet.FromString((f.root / "transfer.pb").read_bytes())
    service = descriptor_pool.DescriptorPool().Add(schema.file[0]).services_by_name["Transfer"]
    caps = message_factory.GetMessageClass(service.methods_by_name["GetCapabilities"].output_type)
    reply = caps(version=1, transfer_tasks=True,
                 task_naming=dict(version=1, rename=True, max_code_points=64, max_bytes=256))
    calls = []

    def lose(_, context):
        calls.append(1)
        context.abort(grpc.StatusCode.UNAVAILABLE, "test")

    handlers = {"GetCapabilities": grpc.unary_unary_rpc_method_handler(lambda *_: reply.SerializeToString()),
                "RenameTransferTask": grpc.unary_unary_rpc_method_handler(lose)}
    pair = ((f.root / "grpc-test-key.pem").read_bytes(), Path(f.env["SSL_CERT_FILE"]).read_bytes())
    with ThreadPoolExecutor(2) as pool:
        server = grpc.server(pool)
        server.add_generic_rpc_handlers((grpc.method_handlers_generic_handler(service.full_name, handlers),))
        number = server.add_secure_port(HOST + ":0", grpc.ssl_server_credentials((pair,)))
        server.start()
        try:
            with patch.object(f, "rpc", number):
                f.invoke("rename", "--task", secrets.token_hex(16), "--instance", secrets.token_hex(16),
                         "--name-version", "0", "--name", "test", protocol="grpc", code=2)
            assert len(calls) == 1
        finally:
            server.stop(0).wait(5)
    print("PASS gRPC dispatched rename has no automatic replay")


def exercise(f, args, history):
    rpc = protocol(f.root) if args.grpc else None
    transport = "grpc" if rpc else "http"
    command = [*f.base, "--task-history", history]
    db_path = f.root / "bin" / "uploads.db"
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
    job = dict(taskId=secrets.token_hex(16), source=str(f.root/"missing"), destination=str(f.destination))
    if args.previous:
        previous = f.root / "bin" / "previous.exe"
        shutil.copy2(args.previous, previous)
        with process([previous, *command[1:]], f.root):
            f.login()
            f.invoke("extract", "--source", job["source"], "--directory", f.destination,
                     "--name", "new", protocol=transport, code=1)
            f.invoke("rename", "--task", job["taskId"], "--name", "new", code=1)
            assert not f.invoke("list")
            if history == "sqlite":
                old, = f.invoke("extract", "--source", job["source"], "--directory", f.destination)
                wait(f, f.login(), old["taskId"], "FAILED")

    with process(command, f.root):
        auth = f.login()
        caps = json.loads(request(f.connect, auth["Token"])[1])
        assert caps["taskNaming"] == dict(version=1, maxCodePoints=64, maxBytes=256, rename=True)
        if args.previous and history == "sqlite":
            row = wait(f, auth, old["taskId"], "FAILED")
            assert row["displayName"] == "" and row["nameVersion"] == 0
            post(f, auth, "rename", edit(row, "旧任务"))
        for bad in ["a"*65, "😀"*65, "x\n", "\0", "\t", "a\u0085b", "\u2028", None, 45]:
            post(f, auth, "extract", dict(job, displayName=bad), 400)
        with closing(f.connect()) as conn:
            invalid = json.dumps(dict(job, displayName="invalid-text")).encode().replace(b"invalid-text", b"\xc3\x28")
            conn.request("POST", "/service/transfer/extract", invalid, {"Content-Type": "application/json", **auth})
            assert conn.getresponse().status == 400
        post(f, auth, "extract", dict(job, displayName="　"+"😀"*64+" "), 202)
        task_id = job["taskId"]
        row = wait(f, auth, task_id, "FAILED")
        assert row["displayName"] == "😀"*64 and row["nameVersion"] == 1
        other = dict(username="other", Token=json.loads(request(
            f.connect, username="other", password=f.secret)[1])["Token"])
        body = edit(row, "hidden")
        post(f, other, "rename", body, 404)
        for key in body:
            post(f, auth, "rename", {k: v for k, v in body.items() if k != key}, 400)
        for bad in [-1, 2**32, True, 1.0, None, "1"]:
            post(f, auth, "rename", dict(body, expectedNameVersion=bad), 400)
        post(f, auth, "rename", dict(body, instanceId=secrets.token_hex(16)), 409)
        post(f, auth, "rename", dict(body, displayName="bad\rname"), 400)
        post(f, auth, "rename", dict(body, owner=1), 400)
        assert post(f, auth, "rename", edit(row, row["displayName"])) == row
        print("PASS UTF-8, control characters, no-op, owner and reference checks", history)

        def rename(name):
            with closing(f.connect()) as conn:
                conn.request("POST", "/service/transfer/rename", json.dumps(edit(row, name)),
                             {"Content-Type": "application/json", **auth})
                reply = conn.getresponse()
                reply.read()
                return reply.status

        with websocket(f.connect, auth, PATH, absolute=True) as ws:
            ws.command(SUB, False)
            assert frame(ws)["tasks"][0] == row
            with ThreadPoolExecutor(6) as pool:
                assert sorted(pool.map(rename, list("abcdef"))) == [200]+[409]*5
            delta = frame(ws)
            row, = delta["upsert"]
            assert not delta["removed"] and "order" not in delta and row["nameVersion"] == 2
            assert row == wait(f, auth, task_id, "FAILED")
        assert manage(f, auth, "hide", [row]) == ["HIDDEN"]
        if rpc:
            import grpc
            with rpc(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
                assert call("GetCapabilities", {}).task_naming.max_code_points == 64
                data = dict(task=dict(task_id=bytes.fromhex(task_id), instance_id=bytes.fromhex(row["instanceId"])))
                call("RenameTransferTask", data, grpc.StatusCode.INVALID_ARGUMENT)
                data.update(expected_name_version=2)
                call("RenameTransferTask", data, grpc.StatusCode.INVALID_ARGUMENT)
                call("RenameTransferTask", dict(data, display_name="x"*65), grpc.StatusCode.INVALID_ARGUMENT)
                call("RenameTransferTask", dict(data, display_name="line\nbreak"), grpc.StatusCode.INVALID_ARGUMENT)
                call("RenameTransferTask", dict(data, task=dict(data["task"], instance_id=bytes(16)),
                     display_name="x"), grpc.StatusCode.ABORTED)
                data.update(display_name="")
                result = call("RenameTransferTask", data)
                assert result.name_version == 3 and result.hidden and not result.display_name
                call("RenameTransferTask", data, grpc.StatusCode.ABORTED)
        else:
            post(f, auth, "rename", edit(row, ""))
        row = wait(f, auth, task_id, "FAILED")
        assert row["nameVersion"] == 3 and not row["displayName"] and row["hidden"]
        print("PASS concurrent edits, single delta, hidden task and explicit clear", transport)

        cmd = ("rename", "--task", task_id)
        guarded = ("--instance", row["instanceId"], "--name-version", "3")
        f.invoke(*cmd, "--name", " ", code=1)
        f.invoke(*cmd, "--name", "bad", "--clear", code=1)
        f.invoke(*cmd, "--name", "bad", "--name-version", "-1", code=1)
        f.invoke(*cmd, "--name", "bad", "--instance", row["instanceId"], code=1)
        with cli(f, transport, "wss", search="备份a") as view, cli(
                f, "http", "poll", visibility="hidden", search="备份a") as poll:
            assert not view.items and not poll.items
            first, = f.invoke(*cmd, *guarded, "--name", " 备份A ", protocol=transport)
            for v in (view, poll):
                v.update()
                assert v.items == {task_id: first}
            assert f.invoke("list", "--search", task_id.upper()) == [first]
            assert not f.invoke("list", "--visibility", "visible", "--search", "备份")
            f.invoke(*cmd, *guarded, "--name", "old", code=1, protocol=transport)
            post(f, auth, "rename", edit(first, "备份ABC"))
            for v in (view, poll):
                v.update()
                assert v.items[task_id]["nameVersion"] == 5
            cleared, = f.invoke(*cmd, "--clear", protocol=transport)
            assert not cleared["displayName"] and cleared["nameVersion"] == 6
            for v in (view, poll):
                v.update()
                assert not v.items
        assert manage(f, auth, "show", [row]) == ["RESTORED"]
        if rpc:
            if history == "memory":
                lost_rpc(f)
            remote, = f.invoke("extract", "--source", job["source"], "--directory", f.destination,
                               "--name", "gRPC 创建", protocol="grpc")
            remote = wait(f, auth, remote["taskId"], "FAILED")
            assert remote["displayName"] == "gRPC 创建"
            other_way = post(f, auth, "rename", edit(remote, "HTTPS 重命名"))
            assert f.invoke("status", "--task", remote["taskId"], protocol="grpc") == [other_way]
        print("PASS filtered WSS and polling, CLI clear, explicit version and local ID search")
        if args.browser:
            if history == "memory":
                count = len(post(f, auth, "list", {})["tasks"])
                for index in range(count, 100):
                    new = secrets.token_hex(16)
                    post(f, auth, "extract", dict(job, taskId=new, displayName="重复名称"), 202)
                    wait(f, auth, new, "FAILED")
                assert len(f.invoke("list", "--search", "重复名称")) == 100-count
            script = Path(__file__).resolve().parents[1] / "frontend/tests/transfer-task-naming.mjs"
            subprocess.run(["node", script, f.origin, task_id], check=True, timeout=85,
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_TEST_DEST": str(f.destination)})
        auth = f.login()
        if history == "memory":
            if args.browser:
                # The browser just created the 101st task. Edits must not protect
                # the oldest task from normal history eviction.
                wait(f, auth, post(f, auth, "list", {})["tasks"][0]["taskId"], "FAILED")
                post(f, auth, "status", dict(taskId=task_id), 404)
                assert len(post(f, auth, "list", {})["tasks"]) == 100
            assert not db_path.exists()
            return
        saved, = f.invoke(*cmd, "--name", "保留名称")

    if args.previous:
        with process([previous, *command[1:]], f.root):
            old = wait(f, f.login(), task_id, "FAILED")
            assert "displayName" not in old
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("""CREATE TRIGGER no_rename BEFORE UPDATE ON transfer_task_names
                      BEGIN SELECT RAISE(ABORT, 'test'); END""")
        db.execute("""CREATE TRIGGER no_create BEFORE INSERT ON transfer_task_names
                      BEGIN SELECT RAISE(ABORT, 'test'); END""")
    with process(command, f.root):
        auth = f.login()
        current = wait(f, auth, task_id, "FAILED")
        assert current["displayName"] == saved["displayName"] and current["nameVersion"] == saved["nameVersion"]
        post(f, auth, "rename", edit(saved, "stale"), 409)
        post(f, auth, "rename", edit(current, "change"), 503)
        assert post(f, auth, "rename", edit(current, "保留名称")) == current
        bad = secrets.token_hex(16)
        post(f, auth, "extract", dict(job, taskId=bad, displayName="new"), 503)
        post(f, auth, "status", dict(taskId=bad), 404)
        assert current == wait(f, auth, task_id, "FAILED")
    with closing(sqlite3.connect(db_path)) as db, db:
        assert db.execute("SELECT count(*) FROM transfer_tasks WHERE task_id=?", (bad,)).fetchone() == (0,)
        db.execute("UPDATE transfer_tasks SET finished=1,expires=2")
    with process(command, f.root):
        assert not post(f, f.login(), "list", {})["tasks"]
    with closing(sqlite3.connect(db_path)) as db:
        assert db.execute("SELECT count(*) FROM transfer_task_names").fetchone() == (0,)
    print("PASS SQL rollback, same-name no write, restart, stale instance, expiry and cascade")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    args = parser.parse_args()
    for history in ["memory", "sqlite"]:
        with tempfile.TemporaryDirectory(prefix="naming-") as tmp:
            exe = args.exe.resolve()
            fixture = Tasks(Path(tmp), exe, exe, args.grpc)
            with patch.dict(os.environ, fixture.env):
                exercise(fixture, args, history)
