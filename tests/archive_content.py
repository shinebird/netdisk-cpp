"""P40 content preflight. Both peers run in isolated directories on TLS loopback."""
import argparse
from contextlib import closing
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import tempfile

from archive_conflicts import Client, process, issue, STRICT, UPDATE
from archive_preflight import report, request
from native_archive_extract import upstream
from native_archive_upload import wait_for
from server import request as login


def group(n, size):
    return {"files": str(n), "bytes": str(size)}


def fixture(directory, source):
    dest = directory / source.name
    dest.mkdir()
    for name in ("same", "empty", "large"):
        (dest / name).write_bytes((source / name).read_bytes())
    (dest / "different").write_bytes(b"OLD")
    (dest / "short").write_bytes(b"x")
    return dest


def verify(plan, blocked):
    x = plan["contentComparison"]
    assert plan["status"] == ("BLOCKED" if blocked else "WARNING"), plan
    assert x["version"] == 1 and x["algorithm"] == "sha256" and x["complete"]
    assert x["created"] == group(1, 5) and x["identical"] == group(3, 9 * 2**20 + 377 + 4), plan
    assert x["different"] == group(2, 8) and x["unresolved"] == group(0, 0), plan
    assert plan["comparisonCandidates"] == "3"
    assert x["sourceRead"] == x["destinationRead"] == str(9 * 2**20 + 377 + 7)
    assert {"DESTINATION_SIZE_MISMATCH", "DESTINATION_CONTENT_MISMATCH"} <= {i["code"] for i in plan["issues"]}
    assert plan.get("estimatedWriteBytes") == (None if blocked else "13")
    assert not {"batchToken", "candidates", "minimumWriteBytes", "estimatedSkippedFiles"} & plan.keys()
    assert hashlib.sha256(b"same").hexdigest() not in json.dumps(plan)


def native(f, src, protocol):
    for op, options in (("upload", ()), ("download", ("--extract",))):
        target = fixture(f.output(protocol + op), src)
        original = {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in target.iterdir()}
        args = ("--source", src, "--method", "tar", *options)
        for invalid in ((*UPDATE,), ("--preflight", "--on-conflict", "skip")):
            cmd = f.args(op, "--archive", *args, *invalid, "--compare-content", protocol=protocol)
            proc = subprocess.run(cmd, input=f.secret+"\n", text=True, encoding="utf-8", cwd=f.root, env=f.env,
                                  capture_output=True, timeout=15)
            assert proc.returncode and "--compare-content" in proc.stderr and not proc.stdout
        normal = report(f, protocol, op, *args, *UPDATE)
        assert "contentComparison" not in normal and "minimumWriteBytes" in normal
        for policy in (UPDATE, STRICT):
            plan = report(f, protocol, op, *args, *policy, "--compare-content", code=int(policy == STRICT))
            verify(plan, policy == STRICT)
        assert original == {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in target.iterdir()}
        print("PASS", protocol, op, "metadata, content, no writes", flush=True)
        (target / "same").unlink()
        (target / "same").mkdir()
        blocked = report(f, protocol, op, *args, *UPDATE, "--compare-content", code=1)
        assert blocked["contentComparison"]["unresolved"] == group(1, 4)
        assert "estimatedWriteBytes" not in blocked


def coverage(f, protocol):
    # Only same-size, nonempty entries should contribute to the read counters.
    src = f.root / ("coverage-" + protocol)
    src.mkdir()
    data = b"x" * (256 * 1024 + 377)
    for i in range(10):
        (src / str(i)).write_bytes(data)
    for op, extra in (("upload", ()), ("download", ("--extract",))):
        target = f.output("coverage-" + op + protocol) / src.name
        target.mkdir()
        for n in (0, 1, 5, 9, 10):
            for i in range(n):
                (target / str(i)).write_bytes(data)
            args = ("--source", src, "--method", "tar", *extra, *STRICT)
            metadata = report(f, protocol, op, *args)
            assert "contentComparison" not in metadata
            plan = report(f, protocol, op, *args, "--compare-content")
            x = plan["contentComparison"]
            assert x["complete"] and x["sourceRead"] == x["destinationRead"] == str(n * len(data))
            assert x["identical"] == group(n, n * len(data))
            assert x["created"] == group(10-n, (10-n) * len(data))
            assert plan["estimatedWriteBytes"] == metadata["writeBytesIfMatched"]
            assert len(list(target.iterdir())) == n
        print("PASS", protocol, op, "0/10/50/90/100% identical, exact read and write estimates", flush=True)


def handshake(f):
    auth = f.login()
    status, data = login(f.connect, username="other", password=f.secret)
    assert status == 200
    other = dict(username="other", Token=json.loads(data)["Token"])
    dest = f.output("handshake")
    file = dest / "candidate"
    file.write_bytes(b"test")
    probe = dict(overwriteIfDifferentDirectory=str(dest), method="tar", codec="", links="off", confirmed=False,
                 entries=[dict(name=file.name, target="", kind="REGULAR", size="4")], contentMode="probe")
    request(f, auth, "destination", probe, 400)

    def start(kind):
        row, = request(f, auth, "open", {"kind": kind})
        assert row["contentVersion"] == 1
        return row["preflightId"], {**auth, "Netdisk-Preflight-Id": row["preflightId"]}

    sid, headers = start("destination")
    first, = request(f, headers, "destination", probe)
    assert first["candidates"] == [0] and not first["contentComparison"]["complete"]
    digest = dict(index=0, sha256=hashlib.sha256(b"test").hexdigest(), bytesRead="4")
    compare = dict(contentMode="compare", batchToken=first["batchToken"], digests=[digest])
    request(f, {**other, "Netdisk-Preflight-Id": sid}, "destination", compare, 404)
    request(f, headers, "destination", dict(compare, batchToken="0"*32), 409)
    file.write_bytes(b"next")
    result, = request(f, headers, "destination", compare)
    assert any(i["code"] == "DESTINATION_CHANGED" for i in result["issues"]), result
    request(f, headers, "destination", compare, 409)
    for bad in ([digest, digest], [dict(digest, index=1)], [dict(digest, bytesRead="2")], []):
        sid, headers = start("destination")
        first, = request(f, headers, "destination", probe)
        request(f, headers, "destination", dict(compare, batchToken=first["batchToken"], digests=bad), 400)
    sid, headers = start("destination")
    first, = request(f, headers, "destination", probe)
    state, = request(f, auth, "cancel", dict(preflightId=sid))
    assert state["state"] == "CANCELLED"
    request(f, headers, "destination", dict(compare, batchToken=first["batchToken"]), 409)

    # A parked batch uses a target slot, but holds no file worker.
    parked = []
    for _ in range(8):
        sid, headers = start("destination")
        request(f, headers, "destination", probe)
        parked.append(sid)
    sid, headers = start("destination")
    request(f, headers, "destination", probe, 503)
    for active in parked:
        request(f, auth, "cancel", dict(preflightId=active))
    first, = request(f, headers, "destination", probe)
    result, = request(f, headers, "destination", dict(compare, batchToken=first["batchToken"]))
    assert result["contentComparison"]["different"] == group(1, 4)
    assert result["contentComparison"]["sourceRead"] == "4"

    sid, headers = start("source")
    with closing(f.connect()) as conn:
        data = dict(compareContent=True, includeManifest=True, selection=dict(paths=[str(file)], method="tar"))
        conn.request("POST", "/service/file/archive/preflight/source", json.dumps(data).encode(),
                     {**headers, "Content-Type": "application/json"})
        response = conn.getresponse()
        first = json.loads(response.readline())
        message = dict(preflightId=sid, batchToken=first["batchToken"], indexes=[0])
        request(f, other, "select", message, 404)
        for bad in ([1], [0, 0]):
            request(f, auth, "select", dict(message, indexes=bad), 400)
        file.write_bytes(b"changed")
        request(f, auth, "select", message)
        reply = json.loads(response.readline())
        assert reply["digests"][0]["error"] == "SOURCE_CHANGED", reply
        response.read()
        request(f, auth, "select", message, 409)
    sid, headers = start("source")
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/file/archive/preflight/source", json.dumps(data).encode(),
                     {**headers, "Content-Type": "application/json"})
        response = conn.getresponse()
        assert json.loads(response.readline())["batchToken"]
        request(f, auth, "cancel", dict(preflightId=sid))
        wait_for(lambda: request(f, auth, "status", dict(preflightId=sid))[0]["state"] == "CANCELLED")
    print("PASS ownership, saturation, selection, version change, cancellation, invalid batches, replay", flush=True)



def run(f, args):
    src = f.root / "源目录"
    src.mkdir()
    for name, value in [("same", b"same"), ("different", b"NEW"), ("short", b"12345"), ("empty", b""),
                        ("missing", b"fresh"), ("large", b"0" * (9 * 2**20 + 377))]:
        (src / name).write_bytes(value)
    protocols = ("http", "grpc") if args.grpc else ("http",)
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    cmd = [*f.base, "--tls-ca-file", roots, "--task-history", "sqlite", "--archive-receipts", "sqlite"]
    with closing(sqlite3.connect(f.root / "users.db")) as db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
        db.commit()
    with process(peer.base, home), process(cmd, f.root):
        f.login()
        for control in protocols:
            coverage(f, control)
            native(f, src, control)
        with upstream(f, {"/archive": b""}) as (_, https, seen, *_):
            cmdline = [f.cli, "download", "--archive", "--extract", "--destination", f.destination,
                       *STRICT, "--preflight", "--compare-content", "--source", https + "/archive"]
            proc = subprocess.run(cmdline, text=True, encoding="utf-8", env=f.env, cwd=f.root,
                                  capture_output=True, timeout=15)
            assert proc.returncode and "--compare-content" in proc.stderr and not seen
        for mode in ("legacy", "java"):
            f.invoke("upload", "--peer", peer.origin, "--peer-username", "user", "--directory", f.destination,
                     "--source", src, "--https-mode", mode, *STRICT, "--preflight", "--compare-content",
                     lines=(peer.secret,), protocol="http", code=1)
        print("PASS no direct URL request, legacy and Java modes refused", flush=True)
        handshake(f)
        for control in protocols:
            for data in protocols:
                for op in ("upload", "extract"):
                    dest = f.output("task-" + op + control + data)
                    fixture(dest, src)
                    flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
                        ["--https-mode", "verified"] if op == "upload" else [])
                    plan, = f.invoke(op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                                     "--directory", dest, "--relative-to", f.root, "--source", src,
                                     "--method", "tar", *UPDATE, "--peer-protocol", data, *flags, "--preflight",
                                     "--compare-content", lines=(peer.secret,), protocol=control)
                    verify(plan, False)
                    print("PASS task", op, control, data, flush=True)
        many = f.root / "many"
        many.mkdir()
        for i in range(530):
            (many / str(i)).write_bytes(b"same")
        for control in protocols:
            dest = f.output("many-" + control)
            (dest / many.name).mkdir()
            (dest / many.name / "42").write_bytes(b"same")
            plan = report(f, control, "download", "--source", many, "--method", "tar", "--extract",
                          *STRICT, "--compare-content")
            assert plan["contentComparison"]["created"] == group(529, 529*4), plan
            assert plan["contentComparison"]["identical"] == group(1, 4)
            print("PASS", control, "multi-batch, empty selections", flush=True)
    if args.previous:
        home = f.root / "old"
        home.mkdir()
        old = Client(home, args.previous.resolve(), f.cli, args.grpc)
        with process(old.base, old.root):
            old.login()
            for protocol in protocols:
                for op, extra in (("upload", []), ("download", ["--extract"])):
                    old.output("old-" + op + protocol)
                    result = report(old, protocol, op, "--source", src, "--method", "tar", *extra, *STRICT,
                                    "--compare-content", code=2)
                    assert result["issues"][0]["code"] == "CONTENT_CHECK_UNSUPPORTED", result
                    print("PASS", protocol, op, "older peer refused", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="content-") as tmp:
        run(Client(Path(tmp), exe, exe, args.grpc), args)
