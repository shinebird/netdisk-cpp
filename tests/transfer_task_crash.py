"""Generate isolated sender fault points and check restart on an unmodified server."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time
from unittest.mock import patch

from archive_receipt_recovery import Record, grpc_peer, https_peer
from native_transfer_tasks import Tasks
from server import HOST, process, request
from server_archive_grpc import post
from server_archive_https import job
from server_archive_pull import wait


def prepare(folder):
    root = Path(__file__).resolve().parents[1]
    folder.mkdir(parents=True, exist_ok=False)
    gate = """
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>
namespace {
void pauseTask(std::string_view phase)
{
    if (auto* name = std::getenv("P24_PAUSE"); name && name == phase)
    {
        if (auto* f = std::fopen("p24-hit", "wb")) std::fclose(f);
        std::this_thread::sleep_for(std::chrono::seconds(60));
        std::abort();
    }
}
}
"""
    def overlay(path, edits):
        text = (root / path).read_text(encoding="utf8")
        for needle, value in edits:
            if text.count(needle) != 1:
                raise ValueError(f"Ambiguous test point: {path} {needle}")
            text = text.replace(needle, value)
        (folder / Path(path).name).write_text(gate + text, encoding="utf8")

    overlay("lib/repository/sqlite/TransferTaskRepository.cpp", [
        ("row.sequence_ = db.getLastInsertRowid();",
         'row.sequence_ = db.getLastInsertRowid(); pauseTask("registering");'),
        ("tx.commit();\n        std::lock_guard lock(mutex_);\n        expire(info.created_);",
         'tx.commit(); pauseTask("registered"); std::lock_guard lock(mutex_); expire(info.created_);'),
        ("tx.commit();\n        ++row.revision_;", """
        if (row.phase_==TaskPhase::finished) {
            if (row.info_.recovered_) pauseTask("verifying");
            pauseTask("finishing");
        }
        tx.commit();
        if (row.phase_==TaskPhase::executing) pauseTask("running");
        if (row.phase_==TaskPhase::commit_ready) pauseTask("ready");
        if (row.phase_==TaskPhase::finished) pauseTask("finished");
        ++row.revision_;""")])
    overlay("lib/service/generic/transfer/TransferTaskService.cpp", [
        ("auto permit = co_await workers_.acquire(kind", 'pauseTask("queued"); auto permit = co_await workers_.acquire(kind'),
        ("co_await op(session, permit);", 'co_await op(session, permit); pauseTask("confirmed");')])
    overlay("lib/service/generic/transfer/ArchiveUploadTask.cpp", [
        ("sent_ += count;", 'sent_ += count; pauseTask("body");'),
        ("eof_ = true;", 'eof_ = true; pauseTask("eof");')])


def run(f, diagnostic, grpc):
    probe = f.root / "bin" / "probe.exe"
    shutil.copy2(diagnostic, probe)
    src = f.root / "test.bin"
    src.write_bytes(os.urandom(377))
    marker = f.root / "p24-hit"
    cert = Path(f.env["SSL_CERT_FILE"])
    key = f.root / "grpc-test-key.pem"
    cmd = [*f.base, "--task-history", "sqlite", "--tls-ca-file", cert]
    cmd[cmd.index("--threads")+1] = "1"
    record = Record()

    def login(child):
        deadline = time.monotonic() + 12
        while child.poll() is None:
            try:
                code, reply = request(f.connect, password=f.secret)
                assert code == 200, code
                return {"username": "user", "Token": json.loads(reply)["Token"]}
            except ConnectionRefusedError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.05)
        raise AssertionError((wire, phase, child.returncode, child.stderr.read()[-400:]))

    # Deliberately killing a sender can reset the test peer's connection mid-request.
    report = ThreadingHTTPServer.handle_error
    def handle_error(server, conn, address):
        if not isinstance(sys.exception(), ConnectionResetError):
            report(server, conn, address)
    with ExitStack() as stack:
        stack.enter_context(patch.object(ThreadingHTTPServer, "handle_error", handle_error))
        number = stack.enter_context(https_peer(record, cert, key))
        if grpc:
            server, rpc = grpc_peer(record, f, cert, key)
            stack.callback(lambda: server.stop(0).wait(5))
        for wire in (["http", "grpc"] if grpc else ["http"]):
            for phase in ("registering", "registered", "queued", "running", "body", "eof",
                          "ready", "submitted", "confirmed", "finishing", "finished", "verifying"):
                marker.unlink(missing_ok=True)
                data = job(src, f.destination, number, "initial")
                if wire == "grpc":
                    del data["verifiedHttpsTarget"]
                    data["grpcTarget"] = dict(host=HOST, port=rpc)
                ref = dict(taskId=data["taskId"])
                count = len(record.sent)
                record.mode = {"submitted": "hold", "verifying": "expired"}.get(phase, "ok")
                record.entered.clear()
                record.release.clear()
                with patch.dict(os.environ, P24_PAUSE=phase), ThreadPoolExecutor(1) as pool:
                    with process([probe, *cmd[1:]], f.root) as child:
                        auth = login(child)
                        pending = pool.submit(post, f, auth, data)
                        if phase == "verifying":
                            pending.result(timeout=10)
                            row = wait(f, auth, ref["taskId"], "UNCERTAIN")
                            record.mode = "ok"
                            verify = dict(ref, receiptId=row["receiptId"], username="user",
                                          host=f"{HOST}:{number}", token="refreshed")
                            pending = pool.submit(post, f, auth, verify, 200, "verify")
                        if phase == "submitted":
                            assert record.entered.wait(10)
                        else:
                            for _ in range(500):
                                if marker.exists():
                                    break
                                assert child.poll() is None, phase
                                time.sleep(.02)
                            assert marker.exists(), phase
                        if phase == "registering":
                            # One network thread remains responsive with a blocked SQLite transaction.
                            assert request(f.connect, auth["Token"])[0] == 200
                            post(f, auth, ref, 404, "status")
                            post(f, auth, data, 409)
                        child.kill()
                        child.wait(5)
                        record.release.set()
                record.mode = "ok"
                with process(cmd, f.root) as child:
                    auth = login(child)
                    if phase == "registering":
                        post(f, auth, ref, 404, "status")
                        state = "ABSENT"
                    else:
                        state = ("SUCCEEDED" if phase == "finished" else "UNCERTAIN" if phase in
                                 ("ready", "submitted", "confirmed", "finishing", "verifying") else "STOPPED")
                        row = wait(f, auth, ref["taskId"], state)
                        assert row["restored"] and row.get("progressIncomplete", False) == (
                            phase in ("running", "body", "eof"))
                        post(f, auth, data, 409)
                        if state == "UNCERTAIN":
                            assert row["canVerify"]
                            if phase != "ready":
                                check = dict(ref, receiptId=row["receiptId"], username="user",
                                             host=f"{HOST}:{number}", token="refreshed")
                                result = post(f, auth, check, 200, "verify")
                                assert result["state"] == "SUCCEEDED" and result["receiptRecovered"]
                    assert len(record.sent) == count + (phase in (
                        "submitted", "confirmed", "finishing", "finished", "verifying"))
                    print("PASS", wire, phase, state, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path, nargs="?")
    parser.add_argument("--grpc", action="store_true")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--prepare", type=Path)
    group.add_argument("--diagnostic", type=Path)
    args = parser.parse_args()
    if args.prepare:
        prepare(args.prepare)
    else:
        with tempfile.TemporaryDirectory() as home:
            exe = args.exe.resolve()
            f = Tasks(Path(home), exe, exe, args.grpc)
            with patch.dict(os.environ, f.env):
                run(f, args.diagnostic.resolve(), args.grpc)
