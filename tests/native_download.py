"""Native download and crash recovery using disposable files and verified loopback TLS."""
import argparse
import base64
from contextlib import closing
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import secrets
import signal
import sqlite3
import ssl
import subprocess
import tempfile
import threading
from urllib.parse import quote, urlencode

from native_upload import Fixture
from server import process

MIB = 1024 * 1024
CHECKPOINT = 8 * MIB


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Downloads(Fixture):
    def args(self, op, *args, protocol=None):
        cmd = [self.cli, "download"]
        if op != "download":
            cmd.append(op)
        cmd.extend(["--state-dir", self.state])
        if op in ("download", "resume"):
            cmd.append("--password-stdin")
            if protocol:
                cmd.extend(["--protocol", protocol])
            if protocol == "grpc":
                cmd.extend(["--grpc-port", str(self.rpc)])
            if op == "download":
                cmd.extend(["--server", self.origin, "--username", "user", "--destination", self.destination])
        return [*cmd, *args]

    def stage(self, task):
        return self.destination / f".netdisk-download-{task}.part"

    def check_empty(self):
        assert not self.call("list")
        assert not list(self.destination.glob(".netdisk-download-*"))


def headers(f, source):
    login = f.login()
    path = base64.b64encode(quote(str(source), safe="").encode()).decode()
    url = "/service/file/download?" + urlencode({"path": path})

    def get(expected, **headers):
        with closing(f.connect()) as c:
            c.request("GET", url, headers={**login, **headers})
            response = c.getresponse()
            assert response.status == expected, response.status
            return response.getheader("Netdisk-File-Version"), response.read()

    with closing(f.connect()) as c:
        c.request("GET", "/service/capabilities", headers=login)
        response = c.getresponse()
        assert response.status == 200 and json.loads(response.read())["versionedDownload"] is True
    get(400, **{"Netdisk-Download": "unknown"})
    get(400, **{"Netdisk-If-Version": "0" * 64})
    data = source.read_bytes()
    assert get(200) == (None, data)
    opts = {"Netdisk-Download": "file-v1"}
    version, plain = get(200, **opts)
    assert len(version) == 64 and data == plain
    opts["Netdisk-If-Version"] = version
    assert get(206, Range="bytes=2-", **opts) == (version, data[2:])
    get(416, Range="bytes=999999-", **opts)
    opts["Netdisk-If-Version"] = "0" * 64
    get(412, Range="bytes=2-", **opts)
    print("PASS opt-in file version, legacy GET, Range and precondition")


def regular(f, protocols):
    small = f.root / "短尾+ %.dat"
    small.write_bytes(secrets.token_bytes(377))
    src = f.root / "测试 空格+!.bin"
    empty = f.root / "empty.dat"
    empty.touch()
    data = secrets.token_bytes(2 * CHECKPOINT + 377)
    src.write_bytes(data)
    target = f.destination / src.name
    f.check_empty()
    with process(f.base, f.root):
        f.login()
        headers(f, small)
        if "grpc" not in protocols:
            assert "without gRPC" in f.call("download", "--source", src, protocol="grpc", error=True)
        f.call("download", "--source", src, error=True, secret="wrong")
        f.call("download", "--source", src.name, error=True)
        f.call("download", "--source", src, "--sha256", "invalid", error=True)
        f.call("download", "--source", small, "--source", src, "--sha256", digest(data), error=True)
        for p in protocols:
            def fetch(*args, error=False):
                return f.call("download", "--source", src, *args, protocol=p, error=error)

            f.call("download", "--source", f.destination, protocol=p, error=True)
            f.call("download", "--source", f.root / "not-found", "--source", empty, protocol=p, error=True)
            assert not (f.destination / empty.name).exists()
            row, = fetch("--resume-mode", "off")
            assert row["sha256"] == digest(data) and not row["task"] and target.read_bytes() == data
            target.write_bytes(b"old")
            fetch(error=True)
            assert target.read_bytes() == b"old"
            row, = fetch("--confirmed", "--sha256", digest(data).upper(), "--resume-mode", "required")
            assert row["state"] == "DOWNLOADED" and row["version"] and row["sha256"] == digest(data)
            assert int(row["confirmedOffset"]) == len(data) and target.read_bytes() == data
            target.unlink()
            rows = fetch("--source", empty, "--source", small)
            assert [r["source"] for r in rows] == list(map(str, [src, empty, small]))
            for r, file in zip(rows, [src, empty, small]):
                dest = f.destination / file.name
                assert r["sha256"] == digest(file.read_bytes()) and dest.read_bytes() == file.read_bytes()
                dest.unlink()
            fetch("--sha256", "a" * 64, error=True)
            bad, = f.call("list")
            assert bad["state"] == "FAILED" and not target.exists()
            f.call("resume", "--task", bad["task"], error=True)
            f.call("abort", "--task", bad["task"])
            f.check_empty()
            print("PASS authentication, multi-file, empty, two checkpoints + 377, overwrite and SHA-256", p)


def interrupt(f, src, protocol, graceful=False):
    cmd = f.args("download", "--source", src, protocol=protocol)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if graceful and os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
                          creationflags=flags) as child:
        child.stdin.write(f.secret + "\n")
        child.stdin.close()
        try:
            for line in child.stderr:
                if not line.startswith("{"):
                    continue
                step = json.loads(line)
                if step["confirmed"] < CHECKPOINT:
                    continue
                if graceful:
                    child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                    assert child.wait(timeout=15) == 130
                else:
                    child.kill()
                    child.wait(timeout=10)
                return step["task"]
        finally:
            if child.poll() is None:
                child.kill()
    raise AssertionError("No checkpoint reached")


def compatibility(root, executable, previous, protocols):
    for number, (old, new) in enumerate([(previous, executable), (executable, previous)]):
        folder = root / str(number)
        folder.mkdir()
        f = Downloads(folder, executable, old, len(protocols) > 1)
        source = folder / "previous.bin"
        data = secrets.token_bytes(5 * CHECKPOINT + 377)
        source.write_bytes(data)
        with process(f.base, f.root):
            f.login()
            task = interrupt(f, source, protocols[number % len(protocols)])
            original, = f.call("status", "--task", task)
            f.cli = new
            assert f.call("list") == [original]
            row, = f.call("resume", "--task", task, protocol=protocols[(number + 1) % len(protocols)])
            assert row["sha256"] == digest(data)
            assert (f.destination / source.name).read_bytes() == data
            f.check_empty()
        print("PASS downloads.db", "upgrade" if not number else "downgrade")


def recovery(f, protocols, signals):
    src = f.root / "恢复.bin"
    data = secrets.token_bytes(5 * CHECKPOINT + 377)
    target = f.destination / src.name
    db = f.state / "downloads.db"
    src.write_bytes(data)
    for p in protocols:
        for q in protocols:
            with process(f.base, f.root):
                f.login()
                task = interrupt(f, src, p, signals and p == q)
            args = ["--task", task]
            row, = f.call("status", *args)
            confirmed = int(row["confirmedOffset"])
            assert confirmed % CHECKPOINT == 0 and CHECKPOINT <= confirmed < len(data)
            if signals and p == q:
                assert row["state"] == "PAUSED", row
            assert row["protocol"] == p and row["version"] and not target.exists()
            assert f.call("list") == [row] and f.secret.encode() not in db.read_bytes()
            stage = f.stage(task)
            assert stage.read_bytes()[:confirmed] == data[:confirmed]
            with stage.open("ab") as tail:
                tail.write(b"unconfirmed")
            with process(f.base, f.root):
                f.login()
                f.call("resume", *args, "--username", "other", error=True)
                f.call("resume", *args, "--confirmed", error=True)
                result, = f.call("resume", *args, protocol=q)
            assert result["protocol"] == q and result["sha256"] == digest(data)
            assert result["version"] == row["version"] and target.read_bytes() == data
            target.unlink()
            f.check_empty()
            print("PASS restart, offline status, tail rollback and resume", p, "->", q, confirmed)

        with process(f.base, f.root):
            f.login()
            task = interrupt(f, src, p)
            args = ["--task", task]
            stage = f.stage(task)
            with stage.open("r+b") as partial:
                partial.write(bytes([data[0] ^ 1]))
            assert "prefix" in f.call("resume", *args, error=True)
            assert not target.exists()
            with stage.open("r+b") as partial:
                partial.truncate(1)
            assert "too short" in f.call("resume", *args, error=True)
            backup = f.root / "moved.part"
            stage.rename(backup)
            stage.write_bytes(b"unrelated")
            f.call("abort", *args, error=True)
            assert stage.read_bytes() == b"unrelated"
            stage.unlink()
            backup.rename(stage)
            f.call("abort", *args)
            f.check_empty()
            task = interrupt(f, src, p)
            with src.open("ab") as changed:
                changed.write(b"x")
            f.call("resume", "--task", task, error=True)
            stale, = f.call("status", "--task", task)
            assert stale["state"] == "STALE" and not target.exists()
        f.call("abort", "--task", task)
        f.check_empty()
        src.write_bytes(data)
        print("PASS local tampering, truncated prefix, replaced stage, stale remote, offline abort", p)

    # Recreate both sides of the local atomic rename, using the original stage identity.
    for published in [False, True]:
        with process(f.base, f.root):
            f.login()
            task = interrupt(f, src, "http")
            stage = f.stage(task)
            stage.write_bytes(data)
            sha = hashlib.sha256(data).digest()
            with closing(sqlite3.connect(db)) as conn, conn:
                conn.execute("UPDATE download_task SET state=?,confirmed_bytes=?,prefix_sha256=?,"
                             "final_sha256=? WHERE task_id=?",
                             ("PUBLISHING" if published else "READY", len(data), sha, sha, task))
            if published:
                stage.rename(target)
                # A different file with exactly the expected bytes must not be mistaken for ours.
                backup = f.root / "published.bin"
                target.rename(backup)
                target.write_bytes(data)
                f.call("resume", "--task", task, error=True)
                assert target.read_bytes() == data and f.call("list")[0]["state"] == "PUBLISHING"
                target.unlink()
                backup.rename(target)
            src.unlink()
            result, = f.call("resume", "--task", task)
            assert result["sha256"] == digest(data) and target.read_bytes() == data
            target.unlink()
            src.write_bytes(data)
            f.check_empty()
    print("PASS READY and PUBLISHING replay without retransmission")


def https_faults(f):
    """Control the exact response boundary and inspect the client's conditional request."""
    data = secrets.token_bytes(CHECKPOINT + MIB + 377)
    source = f.root / "fault.bin"
    target = f.destination / source.name
    calls = []
    version = digest(b"fixture metadata")
    release = threading.Event()
    alias = "netdisk-file"

    class Peer(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            login = b'{"loginStatus":"success","Token":"test-token"}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(login)))
            self.end_headers()
            self.wfile.write(login)

        def do_GET(self):
            calls.append((self.headers.get("Range"), self.headers.get("Netdisk-If-Version")))
            if mode in ("legacy", "directory"):
                name = alias if mode == "legacy" else alias + ".7z"
                self.send_response(200)
                self.send_header("Content-Disposition", f"attachment; filename=\"{name}\"; filename*=UTF-8''{name}")
                self.send_header("Content-Length", "377")
                self.end_headers()
                self.wfile.write(data[:377])
                return
            first = len(calls) == 1
            offset = 0 if first or mode == "ignored" else CHECKPOINT
            self.send_response(206 if offset else 200)
            self.send_header("Netdisk-File-Version", version)
            self.send_header("Content-Length", str(len(data) - offset))
            if offset:
                start = offset + (mode == "wrong-range")
                self.send_header("Content-Range", f"bytes {start}-{len(data)-1}/{len(data)}")
            self.end_headers()
            if first:
                self.wfile.write(data[:CHECKPOINT + MIB // 2])
                release.wait(10)
            elif mode == "retry":
                self.wfile.write(data[offset:])

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    old = f.origin
    with HTTPServer(("127.0.0.1", 0), Peer) as server:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        f.origin = f"https://127.0.0.1:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            cmd = f.args("download", "--source", source)
            mode = "retry"
            with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, encoding="utf-8") as child:
                child.stdin.write(f.secret + "\n")
                child.stdin.close()
                try:
                    for line in child.stderr:
                        if line.startswith("{") and json.loads(line)["confirmed"] == CHECKPOINT:
                            key = json.loads(line)["task"]
                            assert "busy" in f.call("abort", "--task", key, error=True)
                            assert f.stage(key).exists() and not target.exists()
                            break
                    else:
                        raise AssertionError("Missing checkpoint")
                finally:
                    release.set()
                assert child.wait(timeout=20) == 0, child.stderr.read()
            expected = [(None, None), (f"bytes={CHECKPOINT}-", version)]
            assert calls == expected and target.read_bytes() == data
            target.unlink()
            f.check_empty()
            for mode in ("ignored", "wrong-range"):
                calls.clear()
                f.call("download", "--source", source, error=True)
                assert calls == expected and not target.exists()
                row, = f.call("list")
                assert int(row["confirmedOffset"]) == CHECKPOINT
                f.call("abort", "--task", row["task"])
            mode = "once"
            calls.clear()
            f.call("download", "--source", source, "--resume-mode", "off", error=True)
            assert calls == [(None, None)] and not target.exists()
            f.check_empty()
            mode = "legacy"
            row, = f.call("download", "--source", source)
            assert not row["task"] and target.read_bytes() == data[:377]
            target.unlink()
            f.call("download", "--source", source, "--resume-mode", "required", error=True)
            mode = "directory"
            f.call("download", "--source", source, error=True)
            assert not target.exists()
            f.check_empty()
        finally:
            release.set()
            f.origin = old
            server.shutdown()
            thread.join(timeout=5)
    print("PASS task lock, short response, conditional retry, ignored/malformed Range and legacy mode")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("server", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path, help="previous netdisk executable")
    parser.add_argument("--signals", action="store_true", help="test SIGINT or Windows Ctrl+Break")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        exe = args.server.resolve()
        f = Downloads(Path(temp), exe, exe, args.grpc)
        protocols = ["http", "grpc"] if args.grpc else ["http"]
        assert not f.call("list") and not (f.state / "downloads.db").exists()
        if args.previous:
            compatibility(Path(temp), exe, args.previous.resolve(), protocols)
        regular(f, protocols)
        recovery(f, protocols, args.signals)
        https_faults(f)
