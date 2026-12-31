# Transfer budgets, cross-protocol admission and live task rate changes on local TLS.
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import tarfile
import tempfile
import time
from urllib.parse import quote, urlencode

from archive_links import Client, sha
from native_download import Downloads, interrupt
from native_upload import Fixture, interrupted
from server import HOST, process, request
from server_archive_pull import wait
from transfer_socks5 import serving
from transfer_task_list_watch import PATH, SUB, frame, post, websocket


def timed(f, operation, *flags, protocol):
    start = time.monotonic()
    rows = f.call(operation, *flags, protocol=protocol)
    elapsed = time.monotonic() - start
    print(operation, protocol, "seconds", round(elapsed, 3), flush=True)
    return elapsed, rows


def file_lanes(f, modes):
    paths = [f.root / f"并发-{i}.bin" for i in range(16)]
    for i, path in enumerate(paths):
        path.write_bytes(os.urandom(0 if not i else i * 16384 + 377))
    for protocol in modes:
        for operation in ("upload", "download"):
            for jobs in (12, 13, 16):
                dest = f.output(f"{protocol}-{operation}-{jobs}")
                flags = [arg for path in paths for arg in ("--source", path)]
                rows = f.call(operation, *flags, "--jobs", str(jobs), "--resume-mode", "off",
                              protocol=protocol)
                expected = {path.name: path for path in paths}
                assert len(rows) == len(paths)
                for item in rows:
                    name = item["fileName"] if operation == "upload" else Path(item["path"]).name
                    src = expected.pop(name)
                    assert int(item["fileSize"]) == src.stat().st_size
                    assert item["state"] == ("UPLOADED" if operation == "upload" else "DOWNLOADED")
                    assert sha(dest / name) == sha(src)
            print("PASS ordinary file lanes 12/13/16", protocol, operation)


def native(f, modes):
    files = [f.root / ("data%d.bin" % i) for i in range(2)]
    for path in files:
        path.write_bytes(os.urandom(512 * 1024 + 377))
    with process(f.enabled, f.root):
        f.login()
        for bad in ("-1", "17", "0"):
            f.call("upload", "--source", files[0], "--jobs", bad, error=True)
        f.call("upload", "--source", files[0], "--source", files[0], "--jobs", "2", error=True)
        f.call("upload", "--source", files[0], "--limit-rate", "-1", error=True)
        file_lanes(f, modes)
        for mode in modes:
            for op in ("upload", "download"):
                dest = f.output(mode + op)
                elapsed, rows = timed(f, op, "--jobs", "2", "--source", files[0],
                                      "--source", files[1], "--limit-rate", "512KiB/s",
                                      "--resume-mode", "off", protocol=mode)
                assert len(rows) == 2 and 1.75 < elapsed < 18, (elapsed, rows)
                for path in files:
                    assert sha(path) == sha(dest / path.name)
            dest = f.output("resumed" + mode)
            elapsed, _ = timed(f, "upload", "--source", files[0], "--limit-rate", "256K",
                               "--resume-mode", "required", protocol=mode)
            assert elapsed > 1.75 and sha(files[0]) == sha(dest / files[0].name)
            dest = f.output("tar" + mode)
            elapsed, _ = timed(f, "upload", "--archive", "--method", "tar", "--limit-rate",
                               "256K", "--source", files[0], protocol=mode)
            assert elapsed > 1.75 and sha(files[0]) == sha(dest / files[0].name)
    with process([*f.base, "--max-send-rate", "256K", "--max-user-receive-rate", "256K",
                  "--max-user-transfers", "1"], f.root), ThreadPoolExecutor(1) as pool:
        auth = f.login()
        dest = f.output("capacity")
        for i, mode in enumerate(modes):
            task = pool.submit(timed, f, "upload", "--source", files[i], "--resume-mode", "off",
                               protocol=mode)
            deadline = time.monotonic() + 8
            while not list(dest.glob("*.upload")):
                assert not task.done() and time.monotonic() < deadline
                time.sleep(.01)
            other = modes[-1-i]
            # This download would be a different direction, but shares the same account.
            f.call("download", "--source", files[1-i], protocol=other, error=True)
            assert request(f.connect, auth["Token"])[0] == 200
            assert task.result()[0] > 1.75
            assert sha(files[i]) == sha(dest / files[i].name)
            elapsed, _ = timed(f, "download", "--source", files[1-i], "--confirmed", protocol=other)
            assert elapsed > 1.75
            assert sha(files[1-i]) == sha(dest / files[1-i].name)
            (dest / files[1-i].name).unlink()
    print("PASS native queues, aggregate limits, admission and short requests")


def checkpoints(root, exe, modes):
    # Use the same checkpoint/termination helpers as the ordinary transfer tests.
    for action, base, stop in (("upload", Fixture, interrupted), ("download", Downloads, interrupt)):
        class Limited(base):
            def args(self, operation, *args, protocol=None):
                if operation == action:
                    args = (*args, "--limit-rate", "4MiB/s")
                return super().args(operation, *args, protocol=protocol)

        folder = root / action
        folder.mkdir()
        f = Limited(folder, exe, exe, "grpc" in modes)
        source = folder / "resumed.bin"
        source.write_bytes(os.urandom(16 * 1048576 + 377))
        with process(f.enabled, f.root):
            f.login()
            key = stop(f, source, modes[0])
            if action == "upload":
                snapshot = json.loads((f.state / (key + ".active.json")).read_text(encoding="utf-8"))
                assert snapshot["limitBytesPerSecond"] == 4194304
            else:
                with closing(sqlite3.connect(f.state / "downloads.db")) as db:
                    assert db.execute("SELECT rate FROM download_limits WHERE task_id=?",
                                      (key,)).fetchone() == (4194304,)
        with process(f.enabled, f.root):
            f.login()
            elapsed, rows = timed(f, "resume", "--task", key, protocol=modes[-1])
            assert elapsed > 1.7 and rows[0]["sha256"] == sha(source)
            assert sha(source) == sha(f.destination / source.name)
        print("PASS persisted rate, restart and resume", action)


def ranges(f, modes):
    src = f.root / "多连接.bin"
    data = os.urandom(256 * 1024 + 377)
    src.write_bytes(data)
    path = base64.b64encode(quote(str(src), safe="").encode()).decode()
    url = "/service/file/download?" + urlencode({"path": path})
    with process([*f.base, "--max-user-send-rate", "128KiB/s"], f.root), ThreadPoolExecutor(8) as pool:
        auth = f.login()

        def part(i):
            with closing(f.connect()) as conn:
                begin = i * 32768
                end = begin + 32767 if i < 7 else len(data) - 1
                conn.request("GET", url, headers={**auth, "Range": f"bytes={begin}-{end}"})
                response = conn.getresponse()
                assert response.status == 206, response.status
                return response.read()

        start = time.monotonic()
        assert b"".join(pool.map(part, range(8))) == data
        elapsed = time.monotonic() - start
        assert elapsed > 1.8, elapsed
        print("PASS eight Range connections share a user budget", round(elapsed, 3))

    paths = [f.root / f"lane-{i}.bin" for i in range(8)]
    for path in paths:
        path.write_bytes(os.urandom(512 * 1024 + 377))
    with process(f.enabled, f.root):
        f.login()
        for jobs, mode, rate in ((4, modes[0], "10M"), (8, modes[-1], "50M")):
            dest = f.output("jobs" + str(jobs))
            flags = [item for path in paths for item in ("--source", path)]
            result = f.call("upload", *flags, "--jobs", str(jobs), "--limit-rate", rate,
                            "--resume-mode", "required", protocol=mode)
            assert len(result) == len(paths)
            for path in paths:
                assert sha(dest / path.name) == sha(path)
            print("PASS resumable file lanes", jobs, mode, rate)


def window(f, modes):
    # A mixed set of independent CLI connections must share a single server budget.
    mib = 1024 * 1024
    files = [f.root / f"stream-{i}" for i in range(4)]
    for path in files:
        path.write_bytes(os.urandom(8 * mib + 377))
    dest = f.output("parallel")
    with process([*f.base, "--max-send-rate", "1MiB/s"], f.root), ThreadPoolExecutor(4) as pool:
        auth = f.login()
        start = time.monotonic()
        tasks = [pool.submit(timed, f, "download", "--source", path, "--resume-mode", "off",
                             protocol=modes[i % len(modes)]) for i, path in enumerate(files)]
        latency = []
        while any(not job.done() for job in tasks):
            t0 = time.monotonic()
            assert request(f.connect, auth["Token"])[0] == 200
            latency.append((time.monotonic() - t0) * 1000)
            time.sleep(.25)
        times = [job.result()[0] for job in tasks]
        elapsed = time.monotonic() - start
        latency.sort()
        print("control p95/p99 ms", *(round(latency[int(p * len(latency))], 2) for p in (.95, .99)))
        for path in files:
            assert sha(path) == sha(dest / path.name)
        ratio = sum(path.stat().st_size for path in files) / max(times) / mib
        print("aggregate MiB/s", round(ratio, 4), "seconds", round(elapsed, 3))
        assert .95 <= ratio <= 1.05 and min(times) >= .9 * max(times), times
    print("PASS shared server rate, four connections and verified digests")


def live(f, modes, browser=False):
    value = os.urandom(512 * 1024 + 377)
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode="w") as tar:
        entry = tarfile.TarInfo("test")
        entry.size = len(value)
        tar.addfile(entry, io.BytesIO(value))
    data = stream.getvalue()

    class Source(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    for store in ("memory", "sqlite"):
        command = [*f.base, "--task-history", store]
        with serving(ThreadingHTTPServer((HOST, 0), Source)) as port, process(command, f.root):
            auth = f.login()
            caps = json.loads(request(f.connect, auth["Token"])[1])
            assert caps["transferLimits"]["dynamicTaskRate"]
            for mode in modes:
                dest = f.output(store + mode)
                row, = f.invoke("extract", "--source-stdin", "--directory", dest,
                                "--limit-rate", "1K", lines=(f"http://{HOST}:{port}/file",),
                                protocol=mode)
                assert row["limitBytesPerSecond"] == 1024, row
                key = row["taskId"]
                old = dict(taskId=key, instanceId=row["instanceId"], limitBytesPerSecond=0,
                           limitVersion=row["limitVersion"])
                for _ in range(100):
                    active = post(f, auth, "status", {"taskId": key})
                    if active["rateLimited"]:
                        break
                    time.sleep(.025)
                assert active["rateLimited"], active
                post(f, auth, "limit", dict(old, instanceId="0"*32), 409)
                with websocket(f.connect, auth, PATH, absolute=True) as ws:
                    ws.command(SUB, False)
                    current = next(r for r in frame(ws)["tasks"] if r["taskId"] == key)
                    assert current["limitBytesPerSecond"] == 1024
                    item, = f.invoke("limit", "--task", key, "--limit-rate", "32K",
                                     protocol=modes[-1] if mode == "http" else "http")
                    assert item["limitBytesPerSecond"] == 32768
                    for _ in range(12):
                        changes = frame(ws).get("upsert", [])
                        if any(r["taskId"] == key and r["limitVersion"] == item["limitVersion"]
                               and r["limitBytesPerSecond"] == 32768 for r in changes):
                            break
                    else:
                        raise AssertionError("Missing WSS rate change")
                post(f, auth, "limit", old, 409)
                final = post(f, auth, "limit", dict(old, limitVersion=item["limitVersion"],
                                                    limitBytesPerSecond=1048576))
                assert final["limitVersion"] == row["limitVersion"] + 2
                done = wait(f, auth, key)
                assert done["limitBytesPerSecond"] == 1048576 and (dest / "test").read_bytes() == value
                assert not done["rateLimited"] and int(done["throttleWaitMs"]) == 0
                post(f, auth, "limit", dict(old, limitVersion=done["limitVersion"]), 409)
            if browser and store == "memory":
                output = f.output("web")
                web, = f.invoke("extract", "--source-stdin", "--directory", output,
                                "--limit-rate", "1K", lines=(f"http://{HOST}:{port}/file",))
                js = Path(__file__).resolve().parents[1] / "frontend/tests/transfer-limits.mjs"
                subprocess.run(["node", js, f.origin, web["taskId"]], check=True, timeout=100,
                               env={**os.environ, "NETDISK_TEST_PASSWORD": f.secret})
                finished = wait(f, auth, web["taskId"])
                assert finished["limitBytesPerSecond"] == 0 and (output / "test").read_bytes() == value
        if store == "sqlite":
            with process(command, f.root):
                item = post(f, f.login(), "status", {"taskId": key})
                assert item["limitVersion"] == done["limitVersion"]
                assert item["limitBytesPerSecond"] == 1048576
                assert not item["rateLimited"] and int(item["throttleWaitMs"]) == 0
        print("PASS live task rate", store, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--only", choices=("native", "live", "window", "checkpoints", "ranges"))
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="netdisk-limits-") as folder:
        fixture = Client(Path(folder), exe, exe, args.grpc)
        protocols = ("http", "grpc") if args.grpc else ("http",)
        if args.only in (None, "checkpoints"):
            checkpoints(fixture.root, exe, protocols)
        if args.only in (None, "ranges"):
            ranges(fixture, protocols)
        if args.only == "window":
            window(fixture, protocols)
        if args.only in (None, "native"):
            native(fixture, protocols)
        if args.only in (None, "live"):
            live(fixture, protocols, args.browser)
