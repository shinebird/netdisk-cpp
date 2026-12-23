"""Whole-member archive checkpoints. Exercise real TLS, both directions and process restart."""

import argparse
import json
import os
import signal
import sqlite3
import subprocess
import tempfile
import time
from contextlib import closing
from pathlib import Path

from archive_delta import verify as verify_patch
from archive_links import Client, issue, process, sha
from native_download import Downloads
from resumable_upload import protocol as rpc
from server import request


def task(f, direction, action, key, *flags, protocol="http", fail=False):
    api = f if direction == "upload" else Downloads
    args = (action, "--archive", "--task", key, *flags)
    cmd = f.args(*args, protocol=protocol) if api is f else api.args(f, *args, protocol=protocol)
    p = subprocess.run(
        cmd,
        input=(f.secret + "\n").encode(),
        cwd=f.root,
        env=f.env,
        capture_output=True,
        check=False,
        timeout=60,
    )
    assert bool(p.returncode) == fail, (cmd, p.stderr[-900:], p.stdout[-500:])
    if not fail:
        return json.loads(p.stdout)


def check_controls(f, key, report, grpc):
    auth = f.login()

    def invoke(action, headers):
        with closing(f.connect()) as conn:
            conn.request(
                "POST",
                "/service/file/archive/resume/" + action,
                json.dumps({"version": 1, "sequence": 0, "resumeId": key}).encode(),
                {**headers, "Content-Type": "application/json"},
            )
            response = conn.getresponse()
            body = response.read()
            assert response.status == 200, (response.status, body[:120])
            return json.loads(body)

    status, body = request(f.connect, username="other", password=f.secret)
    assert status == 200
    other = {"username": "other", "Token": json.loads(body)["Token"]}
    for action in ("status", "abort", "checkpoints"):
        assert invoke(action, other)["resumeState"] == "NOT_FOUND"
    page = invoke("checkpoints", auth)
    assert page["lastPage"] and len(page["entries"]) == int(report["retainedFiles"]), page
    assert ".part" not in json.dumps(page)
    if grpc:
        with rpc(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as remote:
            caps = remote("GetCapabilities", {}).archive_resume
            assert caps.version == 1 and caps.upload and caps.download and caps.peer
            result = remote("ListArchiveCheckpoints", {"version": 1, "resume_id": key})
            assert result.last_page and len(result.entries) == len(page["entries"])
    print("PASS owner isolation and checkpoint listing", flush=True)


def pause(f, direction, src, mode):
    flags = ("--extract",) if direction == "download" else ()
    cmd = f.args(
        direction,
        "--archive",
        "--method",
        "tar",
        "--source",
        src,
        "--resume-mode",
        "required",
        *flags,
        protocol=mode,
    )
    group = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with subprocess.Popen(
        cmd,
        cwd=f.root,
        env=f.env,
        stdin=subprocess.PIPE,
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        creationflags=group,
    ) as p:
        p.stdin.write((f.secret + "\n").encode())
        p.stdin.close()
        try:
            limit = time.monotonic() + 35
            while len(list(f.destination.rglob("*.part"))) < 4:
                assert p.poll() is None, (p.stderr.read()[-850:], p.stdout.read()[-300:])
                assert time.monotonic() < limit
                time.sleep(0.004)
            p.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            assert p.wait(timeout=20) != 0
            line = next(x for x in p.stderr.read().splitlines() if x.startswith(b"Archive task: "))
            key = line.split()[-1].decode()
        finally:
            if p.poll() is None:
                p.kill()
    for _ in range(60):
        report = task(f, direction, "status", key)
        if report["state"] == "PAUSED":
            break
        time.sleep(0.1)
    assert report["state"] == "PAUSED" and int(report["retainedFiles"]) > 0, report
    assert not [p for p in f.destination.rglob("*") if p.is_file() and p.suffix != ".part"]
    assert len(list(f.destination.rglob("*.part"))) == int(report["retainedFiles"])
    return key, report


def stop_peer(f, peer, roots, source, grpc):
    dest = f.output("peer-resume")
    args = (
        "extract",
        "--peer",
        peer.origin,
        "--peer-username",
        "user",
        "--tls-ca-file",
        roots,
        "--directory",
        dest,
        "--source",
        source,
        "--method",
        "zstd",
        "--level",
        "10",
        "--on-conflict",
        "skip-identical",
        "--resume-mode",
        "required",
    )
    (initial,) = f.invoke(*args, lines=(peer.secret,))
    key = initial["taskId"]
    limit = time.monotonic() + 60
    while len(list(dest.rglob("*.part"))) < 2:
        assert time.monotonic() < limit, initial
        time.sleep(0.01)
    f.invoke("stop", "--task", key)
    while True:
        (row,) = f.invoke("status", "--task", key)
        if row["state"] not in ("QUEUED", "RUNNING", "STOPPING"):
            break
        assert time.monotonic() < limit
    assert row["archiveResume"]["canResume"] and row["state"] == "STOPPED", row
    prev = ("--previous-task", key)
    flags = ("--peer-protocol", "grpc", "--peer-grpc-port", str(peer.rpc)) if grpc else ()
    (item,) = f.invoke(*args, *prev, *flags, "--wait", lines=(peer.secret,))
    assert item["taskId"] != key and item["archiveResume"]["previousTask"] == key
    assert item["archiveResume"]["id"] == row["archiveResume"]["id"]
    assert not list(dest.rglob("*.part")) and item["state"] == "SUCCEEDED"
    for src in source.iterdir():
        if src.is_file():
            assert sha(src) == sha(dest / source.name / src.name)
    print("PASS pause and restart task", flush=True)


def crash(f, source, mode):
    dest = f.output("killed")
    cmd = f.args(
        "download",
        "--archive",
        "--extract",
        "--resume-mode",
        "required",
        "--source",
        source,
        "--method",
        "tar",
        protocol=mode,
    )
    with subprocess.Popen(
        cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    ) as child:
        child.stdin.write((f.secret + "\n").encode())
        child.stdin.close()
        try:
            deadline = time.monotonic() + 60
            while len(list(dest.rglob("*.part"))) < 5:
                assert child.poll() is None and time.monotonic() < deadline
                time.sleep(0.003)
        finally:
            child.kill()
        child.wait(timeout=15)
        key = (
            next(l for l in child.stderr.read().splitlines() if l.startswith(b"Archive task: "))
            .split()[-1]
            .decode()
        )
    assert list(dest.rglob("*.part"))
    task(f, "download", "resume", key)
    assert not list(dest.rglob("*.part")), [(p.name, p.stat().st_size) for p in dest.rglob("*.part")]
    assert all(sha(p) == sha(dest / source.name / p.name) for p in source.iterdir() if p.is_file())
    print("PASS hard interruption cleanup", flush=True)


def delta(f, mode):
    file = f.root / "basis"
    old = os.urandom(4 * 1024 * 1024 + 377)
    new = b"x" + old
    file.write_bytes(new)
    for op in ("upload", "download"):
        dest = f.output("delta-" + op) / file.name
        dest.write_bytes(old)
        flags = ("--extract",) if op == "download" else ()
        (entry,) = f.call(
            op,
            "--archive",
            "--method",
            "tar",
            "--source",
            file,
            "--delta",
            "--on-conflict",
            "overwrite-if-different",
            "--resume-mode",
            "required",
            *flags,
            protocol=mode,
        )
        verify_patch(entry, dest, new, 1)
    print("PASS checkpointed delta", flush=True)


def peers(f, server, source, grpc, args_browser):
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, grpc)
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots = f.root / "roots.pem"
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    remote = [
        *peer.base,
        "--archive-resume",
        "sqlite",
        "--archive-receipts",
        "sqlite",
        "--task-history",
        "sqlite",
    ]
    local = [*server, "--tls-ca-file", roots]
    with process(remote, home), process(local, f.root):
        f.login()
        if args_browser:
            from archive_conflicts import contents

            source_dir = f.root / "browser-source"
            files = contents(source_dir)
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(
                [
                    "node",
                    script,
                    f.origin,
                    peer.origin[8:],
                    f.root,
                    source_dir,
                    files[0],
                    files[1],
                    f.root / "browser",
                    "resume",
                ],
                env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                timeout=100,
                check=True,
            )

        for mode in ("http", "grpc") if grpc else ("http",):
            for op in ("upload", "extract"):
                dest = f.output("task-" + op + mode)
                flags = (
                    ["--peer-grpc-port", str(peer.rpc)]
                    if mode == "grpc"
                    else (["--https-mode", "verified"] if op == "upload" else [])
                )
                args = (
                    op,
                    "--peer",
                    peer.origin,
                    "--peer-username",
                    "user",
                    "--tls-ca-file",
                    roots,
                    "--directory",
                    dest,
                    "--source",
                    source,
                    "--method",
                    "tar",
                    "--peer-protocol",
                    mode,
                    *flags,
                    "--on-conflict",
                    "overwrite-if-different",
                    "--resume-mode",
                    "required",
                )
                control = "grpc" if grpc and mode == "http" else "http"
                f.invoke(*args, "--preflight", lines=(peer.secret,), protocol=control)
                assert not list(dest.iterdir())
                (item,) = f.invoke(*args, "--wait", lines=(peer.secret,), protocol=control)
                assert item["state"] == "SUCCEEDED" and len(item["archiveResume"]["id"]) == 32, item
                assert sha(dest / source.name / "short") == sha(source / "short")
                f.invoke(
                    *args, "--previous-task", item["taskId"], lines=(peer.secret,), protocol=control, code=1
                )
                print("PASS peer", mode, op, flush=True)
        stop_peer(f, peer, roots, source, grpc)
    with process(local, f.root):
        f.login()
        (after,) = f.invoke("status", "--task", item["taskId"])
        assert after["archiveResume"]["id"] == item["archiveResume"]["id"]


def run(f, grpc, browser):
    source = f.root / "目录"
    source.mkdir()
    (source / "zero").touch()
    (source / "empty").mkdir()
    (source / "short").write_bytes(os.urandom(377))
    server = [
        *f.base,
        "--archive-resume",
        "sqlite",
        "--archive-receipts",
        "sqlite",
        "--task-history",
        "sqlite",
    ]
    modes = ("http", "grpc") if grpc else ("http",)
    with closing(sqlite3.connect(f.root / "users.db")) as users:
        users.execute("INSERT INTO users VALUES(2, 'other', ?, 0)", (f.secret,))
        users.commit()
    with process(f.base, f.root):
        f.login()
        f.call(
            "upload",
            "--archive",
            "--method",
            "tar",
            "--resume-mode",
            "required",
            "--source",
            source,
            protocol="http",
            error=True,
        )
        assert not list(f.destination.iterdir())
    with process(server, f.root):
        f.login()
        for mode in modes:
            for op in ("upload", "download"):
                dest = f.output(mode + op)
                args = ["--archive", "--method", "tar", "--source", source, "--resume-mode", "required"]
                if op == "download":
                    args.append("--extract")
                f.call(op, *args, protocol=mode)
                assert (dest / source.name / "short").read_bytes() == (source / "short").read_bytes()
                assert not list(dest.rglob("*.part"))
                print("PASS", mode, op, flush=True)
        for i in range(24):
            (source / f"{i:02d}").write_bytes(os.urandom(2 * 1024 * 1024 + 377))
        pending = []
        for op in ("download", "upload"):
            dest = f.output("paused-" + op)
            key, report = pause(f, op, source, modes[0])
            pending.append((op, dest, key, report))
            if op == "upload":
                check_controls(f, key, report, grpc)
            print("PAUSE", op, report, flush=True)
    with process(server, f.root):
        f.login()
        for op, dest, key, report in pending:
            f.destination = dest
            before = list(dest.rglob("*.part"))
            if op == "download":
                # Truncate a stage without replacing the file identity.
                before[0].write_bytes(b"broken")
            estimate = task(f, op, "resume", key, "--preflight", protocol=modes[-1])
            expected = int(report["retainedFiles"]) - int(op == "download")
            assert int(estimate["delta"]["reusedFiles"]) == expected, estimate
            assert int(estimate["retainedFiles"]) == expected, estimate
            assert int(estimate["retainedBytes"]) <= int(report["retainedBytes"])
            assert before == list(dest.rglob("*.part"))
            result = task(f, op, "resume", key, protocol=modes[-1])
            assert int(result["fileCount"]) < len(list(source.iterdir())) - 1, result
            assert task(f, op, "status", key)["state"] == "COMMITTED"
            assert not list(dest.rglob("*.part"))
            for item in source.iterdir():
                if item.is_file():
                    assert sha(item) == sha(dest / source.name / item.name)
            print("PASS restarted", op, flush=True)
        crash(f, source, modes[-1])
        delta(f, modes[-1])
        dest = f.output("abort")
        key, _ = pause(f, "upload", source, modes[-1])
        (source / "short").write_bytes(b"changed")
        task(f, "upload", "resume", key, fail=True)
        assert task(f, "upload", "abort", key)["state"] == "ABORTED"
        assert not list(dest.rglob("*.part"))
        print("PASS changed source and abort", flush=True)
        with closing(sqlite3.connect(f.state / "downloads.db")) as db:
            for (recipe,) in db.execute("SELECT recipe FROM archive_resume_sessions"):
                assert f.secret not in recipe and "Token" not in recipe

    peers(f, server, source, grpc, browser)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="p46-") as root:
        run(Client(Path(root), exe, exe, args.grpc), args.grpc, args.browser)
