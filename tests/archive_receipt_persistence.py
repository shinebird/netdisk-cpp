"""Check archive receipts, ordinary v1 uploads and failure handling in a private uploads.db."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import tempfile
import time
from unittest.mock import patch

from archive_receipts import cli, lookup
from native_archive_upload import archive, begin, end, send
from native_upload import Fixture
from resumable_upload import begin as ordinary, checksum, http, part
from server import port, process
from work_modes import command


def run(f, args):
    home = f.root / "bin"
    db = home / "uploads.db"
    option = ["--archive-receipts", "sqlite"]
    active = [*f.base, *option]
    data = os.urandom(128 * 1024 + 377)
    body = archive(("a", data), ("b", b"tail"))
    digest = hashlib.sha256(body).digest()

    def reject(cmd, reason):
        proc = subprocess.run(cmd, cwd=f.root, timeout=10, capture_output=True)
        assert proc.returncode == 1 and reason in proc.stderr, (proc.returncode, proc.stderr[-400:])

    def push(key, status=200):
        out = f.destination / key
        out.mkdir()
        with closing(f.connect()) as conn:
            begin(conn, auth, out, **{"Netdisk-Archive-Receipt-Id": key})
            send(conn, body)
            result = end(conn, digest)
            assert result[0] == status, result
        if status == 200:
            assert (out / "a").read_bytes() == data and (out / "b").read_bytes() == b"tail"
            assert lookup(f, auth, key)["sha256"] == digest.hex()

    reject([*f.base, "--archive-receipts", "invalid"], b"--archive-receipts")
    with process(f.base, f.root):
        f.login()
        assert not db.exists()
    legacy = f.enabled
    if args.previous:
        shutil.copy2(args.previous, home / "previous.exe")
        legacy = [home / "previous.exe", *f.enabled[1:]]
    with process(legacy, f.root):
        call = f.service()
        ref = dict(uploadId=call("begin", ordinary(f.destination, "file", data))["uploadId"])
        part(call, ref, 0, data[:377])
    with closing(sqlite3.connect(db)) as c:
        assert not c.execute("SELECT 1 FROM sqlite_master WHERE name='archive_meta'").fetchone()
    keys = [secrets.token_hex(16) for _ in range(4)]
    with process([*f.enabled, *option], f.root):
        auth = f.login()
        call = http(f.connect, auth)
        assert call("status", ref)["committedOffset"] == "377"
        with ThreadPoolExecutor(2) as pool:
            pending = [pool.submit(push, key) for key in keys]
            part(call, ref, 377, data[377:])
            receipt = call("commit", dict(ref, sha256=checksum(data)))
            for future in pending:
                future.result()
        assert (f.destination / "file").read_bytes() == data
        retained = lookup(f, auth, keys[0])
    with process(legacy, f.root):
        call = f.service()
        assert call("commit", dict(ref, sha256=checksum(data))) == receipt
    with process(active, f.root):
        auth = f.login()
        http(f.connect, auth)("list", {}, 403)
        assert lookup(f, auth, keys[0]) == retained
        second = active.copy()
        for flag in ["--http-port", "--grpc-port"]:
            if flag in second:
                second[second.index(flag) + 1] = str(port())
        reject(second, b"locked")
    shutil.copyfile(f.root / "users.db", f.root / "other.db")
    reject(["other.db" if x == "users.db" else x for x in active], b"Incompatible uploads.db")
    with process([*f.base, "--archive-receipts", "memory"], f.root):
        lookup(f, f.login(), keys[0], 404)
    print("PASS opt-in, v1 coexistence, concurrent transfers, downgrade, lock and user binding")

    if args.lifecycle:
        driver = home / args.lifecycle.name
        shutil.copy2(args.lifecycle, driver)
        idle = secrets.token_hex(16)
        with process([driver, "--archive-receipts"], f.root) as child:
            assert command(child, f"{f.base[2]} {f.rpc if args.grpc else 0} 2") == "ready"
            auth = f.login()
            assert lookup(f, auth, keys[0]) == retained
            with closing(f.connect()) as conn:
                begin(conn, auth, f.destination, **{"Netdisk-Archive-Receipt-Id": idle,
                                                    "Expect": "100-continue"})
                send(conn, body[:377])
                assert lookup(f, auth, idle)["state"] == "RECEIVING"
                child.stdin.write("stop\n")
                child.stdin.flush()
                assert child.wait(timeout=8) == 0
        with closing(sqlite3.connect(db)) as c:
            assert c.execute("SELECT state FROM archive_receipts WHERE receipt_id=?",
                             (bytes.fromhex(idle),)).fetchone() == ("FAILED",)
        print("PASS graceful shutdown of stalled upload")

    for blocked, expected in [("PUBLISHING", "FAILED"), ("COMMITTED", "IN_DOUBT")]:
        key = secrets.token_hex(16)
        with closing(sqlite3.connect(db)) as c, c:
            c.execute(f"""CREATE TRIGGER fail_transition BEFORE UPDATE OF state ON archive_receipts
                      WHEN NEW.state='{blocked}' BEGIN SELECT RAISE(ABORT,'test'); END""")
        with process(active, f.root):
            auth = f.login()
            push(key, 500)
            entry = lookup(f, auth, key)
            assert entry["state"] == expected and "sha256" not in entry, entry
            assert cli(f, key, args.grpc) == entry
            assert (f.destination / key / "a").exists() == (expected == "IN_DOUBT")
        with closing(sqlite3.connect(db)) as c, c:
            c.execute("DROP TRIGGER fail_transition")
        with process(active, f.root):
            assert lookup(f, f.login(), key) == entry
        print("PASS database rejected", blocked, expected)

    with closing(sqlite3.connect(db)) as c, c:
        c.execute("UPDATE archive_receipts SET finished=1, expires=2 WHERE receipt_id=?",
                  (bytes.fromhex(keys[1]),))
        c.execute("UPDATE archive_meta SET version=2")
    reject(active, b"Incompatible archive receipt schema")
    with closing(sqlite3.connect(db)) as c, c:
        c.execute("UPDATE archive_meta SET version=1")
    with process(active, f.root):
        auth = f.login()
        lookup(f, auth, keys[1], 404)
        assert lookup(f, auth, keys[0]) == retained
    now = int(time.time() * 1000)
    with closing(sqlite3.connect(db)) as c, c:
        assert not c.execute("SELECT 1 FROM archive_receipts WHERE expires=2").fetchone()
        c.executemany("""INSERT INTO archive_receipts
            (owner,receipt_id,fingerprint,state,error_code,created,finished,expires)
            VALUES(?,randomblob(16),randomblob(32),'FAILED','UPLOAD_FAILED',?,?,?)""",
                      [(10 + i // 100, now, now, now + 86400000) for i in range(1001)])
    with process(active, f.root):
        lookup(f, f.login(), keys[0], 404)
    with closing(sqlite3.connect(db)) as c:
        assert c.execute("SELECT count(*) FROM archive_receipts").fetchone() == (1000,)
        assert c.execute("PRAGMA integrity_check").fetchone() == ("ok",)
    print("PASS expiry, independent schema version, global eviction and integrity")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path, help="P21 executable")
    parser.add_argument("--lifecycle", type=Path)
    args = parser.parse_args()
    binary = args.exe.resolve()
    with tempfile.TemporaryDirectory() as temp:
        fixture = Fixture(Path(temp), binary, binary, args.grpc)
        with patch.dict(os.environ, fixture.env):
            run(fixture, args)
