"""Task admission, history, downgrade, shared uploads.db and failure paths over loopback TLS."""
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

from archive_receipts import lookup
from native_transfer_tasks import Tasks
from resumable_upload import begin, checksum, http, part, protocol
from server import HOST, process, request
from server_archive_grpc import post
from server_archive_https import job
from server_archive_pull import wait
from work_modes import command


def exercise(f, args):
    home = f.root / "bin"
    cert = Path(f.env["SSL_CERT_FILE"])
    path = home / "uploads.db"
    source = f.root / ("private-" + secrets.token_hex(8))
    source.write_bytes(os.urandom(1024 * 1024 + 377))
    addr = int(f.base[2])
    opt = ["--task-history", "sqlite"]
    full = [*f.enabled, "--archive-receipts", "sqlite", *opt, "--tls-ca-file", cert]
    rpc = protocol(f.root) if args.grpc else None
    with closing(sqlite3.connect(f.root / "users.db")) as db, db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret+"A",))

    def reject(cmd, reason):
        child = subprocess.run(cmd, cwd=f.root, timeout=12, capture_output=True)
        assert child.returncode == 1 and reason in child.stderr, (child.returncode, child.stderr[-400:])

    reject([*f.base, "--task-history", "bogus"], b"--task-history")
    with process(f.base, f.root):
        caps = json.loads(request(f.connect, f.login()["Token"])[1])
        assert not caps["taskHistory"]["persistent"] and not path.exists()
    with process([*f.base, *opt], f.root):
        auth = f.login()
        assert path.exists()
        assert not post(f, auth, {}, 200, "list")["tasks"]
    with closing(sqlite3.connect(path)) as db:
        assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='archive_meta'").fetchone()
    shutil.copyfile(f.root / "users.db", f.root / "changed.db")
    reject(["changed.db" if x == "users.db" else x for x in full], b"Incompatible uploads.db")
    with process(full, f.root):
        auth = f.login()
        caps = json.loads(request(f.connect, auth["Token"])[1])
        assert caps["taskHistory"] == dict(retentionSeconds=86400, persistent=True,
                                           maxTotal=1000, maxPerUser=100)
        call = http(f.connect, auth)
        payload = os.urandom(377)
        ref = dict(uploadId=call("begin", begin(f.destination, "ordinary", payload))["uploadId"])
        data = job(source, f.destination, addr, auth["Token"])
        data["displayName"] = "上传"
        with ThreadPoolExecutor(4) as pool:
            a = pool.submit(part, call, ref, 0, payload)
            post(f, auth, data)
            post(f, auth, data, 409)
            a.result()
            ordinary = call("commit", dict(ref, sha256=checksum(payload)))
        success = wait(f, auth, data["taskId"])
        assert success["displayName"] == "上传"
        assert success["verifiedHttpsUpload"]["receipt"]["fileCount"] == "1"
        assert (f.destination / source.name).read_bytes() == source.read_bytes()
        target = f.root / "pulled"
        pull = dict(taskId=secrets.token_hex(16), destination=str(target),
                    peerArchive=dict(protocol="http", host=HOST, port=addr, username="user",
                                     token=auth["Token"], paths=[str(source)], method="tar"))
        pull["displayName"] = "拉取"
        post(f, auth, pull, 202, "extract")
        pulled = wait(f, auth, pull["taskId"])
        assert (target / source.name).read_bytes() == source.read_bytes()
        bad = dict(taskId=secrets.token_hex(16), source=str(f.root / "missing"), destination=str(target))
        post(f, auth, bad, 202, "extract")
        wait(f, auth, bad["taskId"], "FAILED")
        saved = post(f, auth, {}, 200, "list")["tasks"]
    with closing(sqlite3.connect(path)) as db:
        assert db.execute("SELECT count(*) FROM transfer_tasks").fetchone() == (3,)
        assert db.execute("SELECT count(*) FROM transfer_task_checks").fetchone() == (0,)
        text = "\n".join(line for line in db.iterdump() if "transfer_task" in line)
        for secret in (auth["Token"], f.secret, source.name, str(f.destination), str(target)):
            assert secret not in text
    for previous in args.previous:
        older = home / "previous.exe"
        shutil.copy2(previous, older)
        with process([older, *f.enabled[1:], "--archive-receipts", "sqlite"], f.root):
            old = f.login()
            assert http(f.connect, old)("commit", dict(ref, sha256=checksum(payload))) == ordinary
            assert lookup(f, old, success["receiptId"])["state"] == "COMMITTED"
    with process(f.base, f.root):
        assert not post(f, f.login(), {}, 200, "list")["tasks"]
    with process(full, f.root):
        auth = f.login()
        current = post(f, auth, {}, 200, "list")["tasks"]
        assert [r["taskId"] for r in current] == [r["taskId"] for r in saved]
        for old, row in zip(saved, current):
            assert row["restored"] and not row["progress"]["currentFile"]
            assert not row["canVerify"]
            assert row["instanceId"] != old["instanceId"]
            for key in old.keys() - {"progress", "instanceId"}:
                assert row[key] == old[key], key
            assert post(f, auth, dict(taskId=row["taskId"]), 200, "stop") == row
        post(f, auth, bad, 409, "extract")
        other = dict(username="other", Token=json.loads(request(f.connect, username="other",
                     password=f.secret+"A")[1])["Token"])
        assert not post(f, other, {}, 200, "list")["tasks"]
        post(f, other, dict(taskId=bad["taskId"]), 404, "status")
        post(f, other, bad, 202, "extract")
        wait(f, other, bad["taskId"], "FAILED")
        if rpc:
            import grpc
            with rpc(f.rpc, cert, auth["Token"]) as call:
                caps = call("GetCapabilities", {}).task_history
                assert caps.persistent and caps.retention_seconds == 86400 and caps.max_per_user == 100
                assert caps.max_total == 1000
                assert all(row.restored for row in call("ListTransferTasks", {}).tasks)
                call("StartDownloadAndExtract", dict(task_id=bytes.fromhex(data["taskId"]),
                     source=bad["source"], destination=str(target)),
                     grpc.StatusCode.ALREADY_EXISTS)
        assert f.invoke("status", "--task", pulled["taskId"])[0]["archivePull"] == pulled["archivePull"]
    print("PASS independent options, account isolation, stable order, ordinary/receipt coexistence and downgrade")
    if args.lifecycle:
        driver = home / args.lifecycle.name
        shutil.copy2(args.lifecycle, driver)
        with process([driver, "--task-history"], f.root) as child:
            assert command(child, f"{addr} {f.rpc if rpc else 0} 1") == "ready"
            assert len(post(f, f.login(), {}, 200, "list")["tasks"]) == 3
            child.stdin.write("stop\n")
            child.stdin.flush()
            assert child.wait(timeout=12) == 0
    for phase in ("ACCEPTED", "COMMIT_READY", "FINISHED"):
        with closing(sqlite3.connect(path)) as db, db:
            action = "INSERT" if phase == "ACCEPTED" else "UPDATE"
            db.execute(f"""CREATE TRIGGER fail_history BEFORE {action} ON transfer_tasks
                          WHEN NEW.phase='{phase}' BEGIN SELECT RAISE(ABORT,'test'); END""")
        dest = f.root / phase
        with process(full, f.root):
            auth = f.login()
            data = job(source, dest, addr, auth["Token"])
            post(f, auth, data, 503 if phase == "ACCEPTED" else 202)
            if phase == "ACCEPTED":
                post(f, auth, dict(taskId=data["taskId"]), 404, "status")
            else:
                state = "UNCERTAIN" if phase == "FINISHED" else "FAILED"
                row = wait(f, auth, data["taskId"], state)
                assert row["errorCode"] == "HISTORY_UNAVAILABLE"
            assert (dest / source.name).exists() == (phase == "FINISHED")
            if phase == "FINISHED":
                post(f, auth, job(source, dest, addr, auth["Token"]), 503)
        with closing(sqlite3.connect(path)) as db, db:
            db.execute("DROP TRIGGER fail_history")
    with process(full, f.root):
        auth = f.login()
        row = wait(f, auth, data["taskId"], "UNCERTAIN")
        assert row["canVerify"] and row["restored"]
        rejected = post(f, auth, dict(action="hide", tasks=[dict(taskId=row["taskId"],
                        instanceId=row["instanceId"])]), 200, "manage")
        assert rejected["results"][0]["result"] == "INVALID_STATE"
        reply = post(f, auth, dict(taskId=row["taskId"], receiptId=row["receiptId"],
                     host=f"{HOST}:{addr}", username="user", token=auth["Token"]), 200, "verify")
        assert reply["state"] == "SUCCEEDED" and reply["receiptRecovered"]
    print("PASS rejected admission, blocked final send and recovered post-publication write failure")
    with closing(sqlite3.connect(path)) as db, db:
        db.execute("UPDATE task_meta SET version=2")
        db.execute("UPDATE transfer_tasks SET finished=1,expires=2 WHERE phase='FINISHED'")
    reject(full, b"Incompatible transfer task schema")
    with closing(sqlite3.connect(path)) as db, db:
        db.execute("UPDATE task_meta SET version=1")
    with process(full, f.root):
        assert not post(f, f.login(), {}, 200, "list")["tasks"]
    print("PASS unsupported schema and expiry")

    # Model persisted phases of operations without a queryable peer receipt.
    cases = [
        ("ACCEPTED", 0, None, 0, "STOPPED"),
        ("EXECUTING", 0, None, 0, "STOPPED"),
        ("EXECUTING", 1, 0, 0, "UNCERTAIN"),
        ("COMMIT_READY", 1, 0, 1, "UNCERTAIN"),
    ]
    ids = [secrets.token_hex(16) for _ in cases]
    with closing(sqlite3.connect(path)) as db, db:
        for ident, (phase, kind, peer, verified, _) in zip(ids, cases):
            state = "QUEUED" if phase == "ACCEPTED" else "RUNNING"
            db.execute("""INSERT INTO transfer_tasks(owner,task_id,kind,phase,state,created,
                          peer_protocol,verified_https,confirmed) VALUES(1,?,?,?,?,1,?,?,0)""",
                       (ident, kind, phase, state, peer, verified))
    with process(full, f.root):
        auth = f.login()
        for ident, (phase, _, _, _, state) in zip(ids, cases):
            row = wait(f, auth, ident, state)
            assert row["restored"] and not row["canVerify"] and not row.get("receiptId")
            assert row.get("progressIncomplete", False) == (phase == "EXECUTING")
            assert row["errorCode"] == ("SERVER_RESTARTED" if state == "STOPPED" else "RECEIPT_UNKNOWN")
    with closing(sqlite3.connect(path)) as db, db:
        db.execute("UPDATE transfer_tasks SET receipt_id=zeroblob(16) WHERE task_id=?", (ids[-1],))
    reject(full, b"Inconsistent transfer task receipt")
    print("PASS interrupted extraction, legacy and non-queryable upload, inconsistent receipt rejection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--previous", action="append", type=Path, default=[])
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = args.exe.resolve()
        f = Tasks(Path(tmp), exe, exe, args.grpc)
        with patch.dict(os.environ, f.env):
            exercise(f, args)
