"""Exercise the native uploader against an isolated server over verified loopback TLS."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import sqlite3
import subprocess
import tempfile
import time

from resumable_upload import begin, checksum, http, part, stalled
from server import HOST, port, process
from work_modes import setup


class Fixture:
    def __init__(self, root, server, cli, grpc):
        self.root = root
        self.cli = cli
        self.state = root / "tasks"
        self.destination = root / "目标"
        self.destination.mkdir()
        home = root / "bin"
        home.mkdir()
        for item in [server, *server.parent.glob("*.dll")]:
            shutil.copy2(item, home)
        number, cert, key, self.connect, self.login = setup(root)
        with closing(sqlite3.connect(root / "users.db")) as db:
            self.secret = db.execute("SELECT password FROM users WHERE id=1").fetchone()[0]
        self.env = dict(os.environ, SSL_CERT_FILE=str(cert), SSL_CERT_DIR=str(root),
                        GRPC_DEFAULT_SSL_ROOTS_FILE_PATH=str(cert), no_proxy=HOST, NO_PROXY=HOST)
        self.origin = f"https://{HOST}:{number}"
        self.base = [home / server.name, "--http-port", str(number), "--listen-address", HOST,
                     "--database-path", "users.db", "--tls-cert-chain", cert,
                     "--tls-private-key", key, "--threads", "3"]
        self.rpc = port()
        while self.rpc == number:
            self.rpc = port()
        if grpc:
            self.base.extend(["--grpc-port", str(self.rpc)])
        self.enabled = [*self.base, "--resumable-upload", "both" if grpc else "http"]

    def args(self, op, *args, protocol=None):
        cmd = [self.cli]
        if self.cli.stem.lower() != "netdisk-upload":
            cmd.append("upload")
            if op != "upload":
                cmd.append(op)
        else:
            cmd.append(op)
        cmd.extend(["--state-dir", self.state])
        if op != "list":
            cmd.append("--password-stdin")
            if "--task" not in args:
                cmd.extend(["--server", self.origin, "--username", "user"])
            if protocol:
                cmd.extend(["--protocol", protocol])
            if protocol == "grpc":
                cmd.extend(["--grpc-port", str(self.rpc)])
            if op == "upload":
                cmd.extend(["--destination", self.destination])
        return [*cmd, *args]

    def call(self, *args, protocol=None, error=False, secret=None, env=None):
        cmd = self.args(*args, protocol=protocol)
        proc = subprocess.run(cmd, input=(secret or self.secret) + "\n", cwd=self.root,
                              env=env or self.env, text=True, encoding="utf-8", errors="replace",
                              capture_output=True, timeout=45)
        assert self.secret not in proc.stderr + proc.stdout
        assert proc.returncode == int(error), (cmd, proc.returncode, proc.stderr[-850:], proc.stdout)
        if error:
            return proc.stderr
        return [json.loads(line) for line in proc.stdout.splitlines()]

    def service(self):
        return http(self.connect, self.login())


def check_dispatch(f):
    def invoke(executable, *args, expected=0):
        r = subprocess.run([executable, *args], cwd=f.root, env=f.env, capture_output=True, timeout=10)
        assert r.returncode == expected, (args, r.returncode, r.stderr[-300:])
        return r.stdout

    assert b"netdisk upload" in invoke(f.cli, "--help")
    assert b"--database-path" in invoke(f.cli, "serve", "--help")
    assert b"--source" in invoke(f.cli, "upload", "--help")
    assert b"--task" in invoke(f.cli, "upload", "resume", "--help")
    invoke(f.cli, "unknown", expected=1)
    assert not f.call("list")
    assert not (f.root / "log.txt").exists() and not (f.root / "uploads.db").exists()
    # The same image under its legacy basename dispatches directly to the client.
    alias = f.root / "bin" / ("netdisk-upload" + f.cli.suffix)
    shutil.copy2(f.cli, alias)
    assert b"--source" in invoke(alias, "upload", "--help")
    assert not invoke(alias, "list", "--state-dir", f.state)
    with process([f.base[0], "serve", *f.base[1:]], f.root):
        f.login()
        source = f.root / "alias.dat"
        source.write_bytes(secrets.token_bytes(377))
        old = f.cli
        f.cli = alias
        try:
            f.call("upload", "--source", source)
        finally:
            f.cli = old
        assert (f.destination / source.name).read_bytes() == source.read_bytes()
    print("PASS entry selection, legacy alias, explicit serve and client-only list")


def run(f, grpc, signals):
    protocols = ["http", "grpc"] if grpc else ["http"]
    source = f.root / "原始 文件.bin"
    empty = f.root / "empty.dat"
    empty.touch()
    data = secrets.token_bytes(16 * 1024 * 1024 + 377)
    source.write_bytes(data)
    target = f.destination / source.name
    files = ["--source", source, "--source", empty]
    with process(f.base, f.root):
        f.login()
        if not grpc:
            assert "without gRPC" in f.call("upload", *files, protocol="grpc", error=True)
        f.call("upload", *files, secret="wrong", error=True)
        f.call("upload", *files, env={**f.env, "SSL_CERT_FILE": str(f.root / "untrusted.pem")},
               error=True)
        f.call("upload", "--source", f.root, error=True)
        assert not target.exists()
        for p in protocols:
            f.call("upload", *files, "--resume-mode", "required", protocol=p, error=True)
            results = f.call("upload", *files, protocol=p)
            assert [r["state"] for r in results] == ["UPLOADED", "UPLOADED"], results
            assert target.read_bytes() == data and not (f.destination / empty.name).stat().st_size
            f.call("upload", *files, protocol=p, error=True)
            target.unlink()
            (f.destination / empty.name).unlink()
        assert not f.call("list")
    print("PASS login, disabled service, ordinary fallback, multi-file, conflict", protocols)
    with process(f.enabled, f.root):
        f.login()
        for p in protocols:
            results = f.call("upload", *files, "--resume-mode", "required", protocol=p)
            for r, original in zip(results, [data, b""]):
                assert r["state"] == "COMMITTED" and r["sha256"] == checksum(original), r
                assert int(r["committedOffset"]) == len(original)
                assert (f.destination / r["fileName"]).read_bytes() == original
                status, = f.call("status", "--upload-id", r["uploadId"], protocol=protocols[-1])
                assert status["sha256"] == r["sha256"] and status["committedAtMs"] == r["committedAtMs"]
            f.call("upload", *files, protocol=p, error=True)
            assert target.read_bytes() == data and not f.call("list")
            target.write_bytes(b"old")
            f.call("upload", *files, "--confirmed", protocol=p)
            assert target.read_bytes() == data
            f.call("upload", *files, "--confirmed", "--resume-mode", "off", protocol=p)
            assert target.read_bytes() == data
            target.unlink()
            (f.destination / empty.name).unlink()
            print("PASS STREAMING receipts, empty, two checkpoints + 377, explicit replacement", p)
    for p, other in zip(protocols, reversed(protocols)):
        recover(f, source, data, p, other, signals)


def interrupted(f, source, protocol, graceful=False):
    cmd = f.args("upload", "--source", source, protocol=protocol)
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if graceful and os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          encoding="utf-8", errors="replace", creationflags=flags) as child:
        child.stdin.write(f.secret + "\n")
        child.stdin.close()
        for line in child.stderr:
            if line.startswith("{"):
                step = json.loads(line)
                if step["phase"] == "confirmed":
                    if graceful:
                        try:
                            child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                            assert child.wait(timeout=15) == 130
                        finally:
                            if child.poll() is None:
                                child.kill()
                        print("PASS pause signal and controlled exit", protocol)
                    else:
                        child.kill()
                        child.wait(timeout=5)
                    assert step["confirmed"] == 8 * 1024 * 1024
                    return step["task"]
    raise AssertionError("No checkpoint reached")


def recover(f, source, data, p, other, signals):
    target = f.destination / source.name
    with process(f.enabled, f.root):
        f.login()
        key = interrupted(f, source, p)
        record = f.state / (key + ".active.json")
        initial = f.state / (key + ".json")
        assert not json.loads(initial.read_text(encoding="utf-8"))["uploadId"]
        raw = record.read_text(encoding="utf-8")
        task = json.loads(raw)
        assert f.secret not in raw and "token" not in raw.lower() and "password" not in raw.lower()
        assert task["protocol"] == p and task["digestMode"] == "STREAMING"
        assert not target.exists()
        listed, = f.call("list")
        assert listed["task"] == key and listed["uploadId"] == task["uploadId"]
        # Corruption of a later snapshot must never roll back to Begin.
        ready = f.state / (key + ".ready.json")
        ready.write_text(raw, encoding="utf-8")
        f.call("resume", "--task", key, error=True)
        ready.unlink()
        # Exercise loading a P5.8 single-file task before switching protocols.
        initial.write_text(raw, encoding="utf-8")
        record.unlink()
    with process(f.enabled, f.root):
        f.login()
        status, = f.call("status", "--task", key)
        assert status["state"] == "OPEN" and int(status["committedOffset"]) >= 8 * 1024 * 1024
        assert status["uploadId"] == task["uploadId"]
        f.call("resume", "--task", key, "--username", "admin", error=True)
        result, = f.call("resume", "--task", key, protocol=other)
        assert result["sha256"] == checksum(data) and result["uploadId"] == task["uploadId"]
        assert not list(f.state.glob(key + "*.json")) and target.read_bytes() == data
        print("PASS process loss, server restart and resume", p, "->", other)
        # Recreate durable client state after Commit reached the server but its reply was lost.
        initial.write_text(raw, encoding="utf-8")
        record.write_text(raw, encoding="utf-8")
        task["sha256"] = checksum(data)
        ready.write_text(json.dumps(task), encoding="utf-8")
        assert len(f.call("list")) == 1
        stamp = target.stat().st_mtime_ns
        receipt, = f.call("resume", "--task", key)
        assert receipt == result and not list(f.state.glob(key + "*.json"))
        assert target.stat().st_mtime_ns == stamp
        target.unlink()
        key = interrupted(f, source, p, graceful=signals)
        source.write_bytes(bytes([data[0] ^ 1]) + data[1:])
        assert "changed" in f.call("resume", "--task", key, protocol=other, error=True)
        assert not target.exists()
        aborted, = f.call("abort", "--task", key, protocol=other)
        assert aborted["state"] == "ABORTED" and not list(f.state.glob(key + "*.json"))
        source.write_bytes(data)
        print("PASS stored receipt replay, changed file refusal and abort", p)
        call = f.service()
        ref = call("begin", begin(f.destination, source.name, data))
        part(call, ref, 0, data[:4096])
        args = ["resume", "--upload-id", ref["uploadId"], "--source", source]
        source.write_bytes(bytes([data[0] ^ 1]) + data[1:])
        assert "prefix" in f.call(*args, protocol=other, error=True)
        source.write_bytes(data)
        r, = f.call(*args, protocol=other)
        assert r["sha256"] == checksum(data) and target.read_bytes() == data
        target.unlink()
        print("PASS external session, prefix refusal and byte-offset continuation", other)
        slow = f.service()
        ref = slow("begin", begin(f.destination, "slow.dat", data))
        with closing(stalled(f.connect, f.login(), ref, data[:4096])):
            r, = f.call("upload", "--source", source, protocol=p)
            assert r["sha256"] == checksum(data) and target.read_bytes() == data
            target.unlink()
        for _ in range(80):
            if f.service()("status", {"uploadId": ref["uploadId"]})["state"] == "OPEN":
                break
            time.sleep(.05)
        r, = f.call("abort", "--upload-id", ref["uploadId"], protocol=other)
        assert r["state"] == "ABORTED"
        print("PASS another slow sender and remote cancellation", p)
        huge = begin(f.destination, "huge.dat", b"")
        huge["fileSize"] = str(2 ** 32 + 377)
        ref = f.service()("begin", huge)
        r, = f.call("status", "--upload-id", ref["uploadId"], protocol=p)
        assert r["fileSize"] == huge["fileSize"]
        f.call("abort", "--upload-id", ref["uploadId"], protocol=p)
        assert not f.call("list")
        # Reproduce a crash between Begin and recording its uploadId.
        key = interrupted(f, source, p)
        record = f.state / (key + ".active.json")
        prior = json.loads(record.read_text(encoding="utf-8"))["uploadId"]
        record.unlink()
        pending, = f.call("status", "--task", key)
        assert pending["state"] == "BEGIN_PENDING"
        result, = f.call("resume", "--task", key, protocol=other)
        assert result["uploadId"] == prior and target.read_bytes() == data
        target.unlink()
        assert not f.call("list")
        print("PASS 64-bit metadata, Begin replay and task cleanup", other)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("server", type=Path)
    parser.add_argument("cli", type=Path, nargs="?", help="optional legacy netdisk-upload executable")
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--signals", action="store_true",
                        help="also test controlled pause (requires a console on Windows)")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        f = Fixture(Path(temp), args.server.resolve(), (args.cli or args.server).resolve(), args.grpc)
        if not args.cli:
            check_dispatch(f)
        run(f, args.grpc, args.signals)
