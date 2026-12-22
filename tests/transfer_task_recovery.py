"""Reattach to uncertain uploads across restarts with refreshed credentials and no replay."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import tempfile
from unittest.mock import patch

from archive_receipt_recovery import Record, grpc_peer, https_peer
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, process
from server_archive_grpc import post
from server_archive_https import job
from server_archive_pull import wait


def exercise(f, args):
    cert = Path(f.env["SSL_CERT_FILE"])
    key = f.root / "grpc-test-key.pem"
    src = f.root / "private-name"
    src.write_bytes(os.urandom(377))
    cmd = [*f.base, "--tls-ca-file", cert, "--task-history", "sqlite"]
    record = Record()
    with ExitStack() as stack:
        number = stack.enter_context(https_peer(record, cert, key))
        host = f"{HOST}:{number}"
        if args.grpc:
            peer, rpc = grpc_peer(record, f, cert, key)
            stack.callback(lambda: peer.stop(0).wait(5))
            client = protocol(f.root)
        tasks = []
        with process(cmd, f.root):
            auth = f.login()
            for mode in ("doubt", "expired", "sha256"):
                record.mode = mode
                body = job(src, f.destination, number, secrets.token_hex(16))
                if args.grpc and mode == "expired":
                    with client(f.rpc, cert, auth["Token"]) as call:
                        target = dict(host=HOST, port=rpc)
                        call("StartBatchUpload", dict(task_id=bytes.fromhex(body["taskId"]),
                             username="user", token=body["token"], paths=body["paths"],
                             destination=body["destination"], method="tar", level=0, grpc_target=target))
                else:
                    post(f, auth, body)
                tasks.append(wait(f, auth, body["taskId"], "UNCERTAIN"))
        doubt, manual, web = tasks
        sent = dict(record.sent)
        assert len(sent) == 3
        queries = len(record.queries)
        if args.http_only and args.grpc:
            alt = f.root / "bin" / "offline.exe"
            shutil.copy2(args.http_only, alt)
            i = cmd.index("--grpc-port")
            with process([alt, *cmd[1:i], *cmd[i+2:]], f.root):
                auth = f.login()
                item = wait(f, auth, manual["taskId"], "UNCERTAIN")
                assert item["restored"] and not item["canVerify"]
        with process(cmd, f.root):
            auth = f.login()
            for task in tasks:
                row = wait(f, auth, task["taskId"], "UNCERTAIN")
                assert row["restored"] and row["canVerify"] and row["receiptId"] == task["receiptId"]
                assert not row["progress"]["currentFile"]
            assert len(record.queries) == queries
            data = dict(taskId=manual["taskId"], receiptId=manual["receiptId"],
                        host=host, username="user", token="refreshed")
            for change in (dict(host="localhost"), dict(username="other"), dict(receiptId="0"*32)):
                post(f, auth, dict(data, **change), 400, "verify")
            assert len(record.queries) == queries
            for field in ("archiveSize", "extractedSize", "fileCount", "directoryCount", "sha256"):
                record.mode = field
                assert post(f, auth, data, 200, "verify")["state"] == "UNCERTAIN"
            current = wait(f, auth, manual["taskId"], "UNCERTAIN")
            record.mode = "hold"
            with ThreadPoolExecutor(1) as pool:
                future = pool.submit(f.invoke, "verify", "--task", manual["taskId"], "--peer", "https://"+host,
                                     "--peer-username", "user", lines=(secrets.token_hex(12),))
                try:
                    assert record.entered.wait(15)
                    named = post(f, auth, dict(taskId=manual["taskId"], instanceId=current["instanceId"],
                                 displayName="核实中", expectedNameVersion=0), 200, "rename")
                    assert named["state"] == "UNCERTAIN"
                finally:
                    record.release.set()
                row, = future.result()
            record.mode = "ok"
            assert row["displayName"] == "核实中" and row["nameVersion"] == 1
            assert row["state"] == "SUCCEEDED" and row["receiptRecovered"] and not row["canVerify"]
            if args.browser:
                script = Path(__file__).resolve().parents[1] / "frontend/tests/archive-receipts.mjs"
                subprocess.run(["node", script, f.origin, host, web["taskId"], web["receiptId"], doubt["taskId"]],
                               env={**f.env, "NETDISK_TEST_PASSWORD": f.secret, "NETDISK_PEER_PASSWORD": secrets.token_hex(12),
                                    "NETDISK_RESTORED": "1"}, check=True, timeout=60)
            else:
                row, = f.invoke("verify", "--task", web["taskId"], "--peer", "https://"+host,
                                "--peer-username", "user", lines=(secrets.token_hex(12),),
                                protocol="grpc" if args.grpc else "http")
                assert row["state"] == "SUCCEEDED"
            record.mode = "partial"
            row, = f.invoke("verify", "--task", doubt["taskId"], "--peer", "https://"+host,
                            "--peer-username", "user", lines=(secrets.token_hex(12),), code=1,
                            protocol="grpc" if args.grpc else "http")
            assert row["errorCode"] == "PARTIAL_PUBLICATION"
        with process(cmd, f.root):
            auth = f.login()
            for task in tasks:
                row = wait(f, auth, task["taskId"], "FAILED" if task == doubt else "SUCCEEDED")
                assert row["restored"] and row["receiptRecovered"] and not row["canVerify"]
                assert row["finishedAtMs"] == task["finishedAtMs"]
                if args.grpc:
                    with client(f.rpc, cert, auth["Token"]) as call:
                        item = call("GetTransferTask", dict(task_id=bytes.fromhex(task["taskId"])))
                        assert item.restored and item.receipt_recovered and not item.can_verify
            assert record.sent == sent
        print("PASS restart, endpoint binding, all five receipt fields, partial results and no replay")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--http-only", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = args.exe.resolve()
        f = Tasks(Path(tmp), exe, exe, args.grpc)
        with patch.dict(os.environ, f.env):
            exercise(f, args)
