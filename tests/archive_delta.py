"""Block-level archive transfer over verified loopback TLS, without any live user files."""

import argparse
import base64
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from archive_incremental import Client, UPDATE, STRICT, issue, process, contents, sha, lookup, cli
from native_archive_upload import ENDPOINT, archive, end, send
from outbound_network import Connect
from transfer_socks5 import SocksServer, serving
from server import HOST
import socketserver


def verify(row, path, new, expected):
    stats = row["incremental"]
    d = stats["delta"]
    assert int(d["patchedFiles"]) == 1 and int(d["literalBytes"]) == expected, row
    assert int(d["reusedBytes"]) == len(new) - expected, row
    assert int(stats["transferred"]["bytes"]) == len(new) and int(row["extractedSize"]) == len(new)
    assert int(row["archiveSize"]) < expected + 32768, row
    assert sha(path.read_bytes()) == sha(new) and not list(path.parent.rglob("*.part"))


def native(f, mode, src, old, receipts):
    for op in ("upload", "download"):
        extra = ["--extract"] if op == "download" else []
        args = ["--archive", "--source", src, *extra, "--delta", "--tls-hello-record-bytes", "128"]
        dest = f.output(op + mode) / src.name
        dest.write_bytes(old)
        for bad in [
            STRICT,
            ("--on-conflict", "skip"),
            (*UPDATE, "--preserve-links"),
        ]:
            f.call(op, *args, "--method", "tar", *bad, protocol=mode, error=True)
        assert dest.read_bytes() == old
        for method, new, n in [
            ("tar", b"x" + old, 1),
            ("zstd", old[:77] + b"!" * 377 + old[77:], 65536 + 377),
            ("tar", old[:65536] + old[131072:], 0),
            ("tar", old[65536:131072] + old[:65536] + old[131072:], 0),
            ("tar", old[:-1] + b"x", 377),
            ("tar", old + b"extra", 382),
        ]:
            dest.write_bytes(old)
            src.write_bytes(new)
            (report,) = f.call(op, *args, "--method", method, *UPDATE, "--preflight", protocol=mode)
            assert int(report["delta"]["estimatedPayloadBytes"]) == n, report
            assert int(report["storage"]["plannedWriteBytes"]) == len(new), report
            assert dest.read_bytes() == old and not list(dest.parent.glob("*.part"))
            (row,) = f.call(op, *args, "--method", method, *UPDATE, protocol=mode)
            verify(row, dest, new, n)
            if op == "upload":
                key = row["receiptId"]
                assert lookup(f, f.login(), key)["incremental"] == row["incremental"]
                receipts.append((key, row["incremental"]))
            print("PASS", op, mode, method, len(new), n, row["archiveSize"])
        (row,) = f.call(op, *args, "--method", "tar", *UPDATE, protocol=mode)
        assert row["incremental"]["reused"]["files"] == "1" and row["fileCount"] == "0"
        dest.write_bytes(os.urandom(len(new)))
        (row,) = f.call(op, *args, "--method", "tar", *UPDATE, protocol=mode)
        assert row["incremental"]["delta"]["fallbackFiles"] == "1" and dest.read_bytes() == new
        print("PASS identical and fallback", op, mode)
    src.write_bytes(b"x" + old)


def coverage(f, protocols):
    src = f.root / "large.bin"
    dest = f.output("large") / src.name
    expected = hashlib.sha256()
    with src.open("wb") as out:
        out.write(b"x")
        expected.update(b"x")
        for _ in range(1024):
            block = os.urandom(1024 * 1024)
            out.write(block)
            expected.update(block)
    for mode in protocols:
        with src.open("rb") as data, dest.open("wb") as basis:
            data.seek(1)
            shutil.copyfileobj(data, basis, 1024 * 1024)
        (preview,) = f.call(
            "upload", "--archive", "--method", "tar", "--source", src, "--delta", *UPDATE, "--preflight",
            protocol=mode
        )
        estimate = preview["delta"]
        assert int(estimate["signatureBytes"]) == 16384 * 36 and estimate["literalBytes"] == "1", preview
        assert int(estimate["reusedBlockBytes"]) == 1024**3 and dest.stat().st_size == 1024**3
        (row,) = f.call(
            "upload", "--archive", "--method", "tar", "--source", src, "--delta", *UPDATE, protocol=mode
        )
        stats = row["incremental"]["delta"]
        assert int(stats["reusedBlocks"]) == 16384 and int(stats["reusedBytes"]) == 1024**3, row
        assert int(stats["literalBytes"]) == 1 and int(stats["signatureBytes"]) == 16384 * 36, row
        assert int(stats["instructionBytes"]) == 64 and int(row["archiveSize"]) < 32768, row
        with dest.open("rb") as data:
            assert hashlib.file_digest(data, "sha256").digest() == expected.digest()
        print("PASS 1 GiB four signature pages", mode, row["archiveSize"], stats)


def mixed(f, mode, old):
    src = f.root / ("mixed-" + mode)
    (src / "empty").mkdir(parents=True)
    dest = f.output("mixed-output-" + mode) / src.name
    dest.mkdir()
    for name in ("insert", "delete"):
        (dest / name).write_bytes(old)
    (dest / "same").write_bytes(b"keep")
    (dest / "extra").write_bytes(b"untouched")
    (dest / "small").write_bytes(b"old")
    for name, data in {
        "insert": b"x" + old,
        "delete": old[65536:],
        "same": b"keep",
        "small": b"new",
        "new": b"new",
    }.items():
        (src / name).write_bytes(data)
    allowed = {(HOST, int(f.origin.rsplit(":", 1)[1]))}
    if mode == "grpc":
        allowed.add((HOST, f.rpc))
    proxy = SocksServer({p: p for p in allowed})
    (preview,) = f.call(
        "upload", "--archive", "--method", "tar", "--source", src, "--delta", *UPDATE, "--preflight",
        protocol=mode
    )
    estimate = preview["delta"]
    assert int(estimate["estimatedPayloadBytes"]) == 7 and estimate["reusedFiles"] == "1", preview
    assert int(estimate["fullTransferBytes"]) == 6 and estimate["patchedFiles"] == "2", preview
    assert not (dest / "empty").exists() and not (dest / "new").exists()
    with serving(proxy) as port:
        (row,) = f.call(
            "upload",
            "--archive",
            "--method",
            "tar",
            "--source",
            src,
            "--delta",
            *UPDATE,
            "--proxy-type",
            "socks5",
            "--proxy-host",
            HOST,
            "--proxy-port",
            str(port),
            "--tls-hello-record-bytes",
            "128",
            protocol=mode
        )
    assert proxy.targets and set(proxy.targets) <= allowed, proxy.targets
    stats = row["incremental"]
    delta = stats["delta"]
    assert int(delta["patchedFiles"]) == 2 and int(delta["literalBytes"]) == 1, row
    assert int(stats["reused"]["files"]) == 1 and int(stats["transferred"]["files"]) == 4, row
    assert (dest / "empty").is_dir() and (dest / "extra").read_bytes() == b"untouched"
    for path in src.iterdir():
        if path.is_file():
            assert sha((dest / path.name).read_bytes()) == sha(path.read_bytes())
    print("PASS mixed directory and SOCKS5", mode)


def tasks(f, peer, roots, src, old, control, data, proxy, port):
    for op in ("upload", "extract"):
        dest = f.output(op + control + data) / src.name
        dest.write_bytes(old)
        flags = (
            ["--peer-grpc-port", str(peer.rpc)]
            if data == "grpc"
            else (["--https-mode", "verified"] if op == "upload" else [])
        )
        proxy.targets.clear()
        proxy.records.clear()
        args = (
            op,
            "--peer",
            peer.origin,
            "--peer-username",
            "user",
            "--tls-ca-file",
            roots,
            "--directory",
            dest.parent,
            "--source",
            src,
            "--method",
            "tar",
            *UPDATE,
            "--peer-protocol",
            data,
            *flags,
            "--delta",
            "--wait",
            "--proxy-type",
            "http",
            "--proxy-host",
            HOST,
            "--proxy-port",
            str(port),
            "--tls-hello-record-bytes",
            "128",
        )
        (report,) = f.invoke(*(x for x in args if x != "--wait"), "--preflight",
                             lines=(peer.secret,), protocol=control)
        assert report["delta"]["estimatedPayloadBytes"] == "1", report
        assert dest.read_bytes() == old
        (item,) = f.invoke(*args, lines=(peer.secret,), protocol=control)
        assert item["state"] == "SUCCEEDED", item
        assert proxy.records and all(max(r) <= 128 for r in proxy.records)
        receipt = (
            item["archivePull"]["receipt"]
            if op == "extract"
            else (item["archiveReceipt"] if data == "grpc" else item["verifiedHttpsUpload"]["receipt"])
        )
        verify(receipt, dest, src.read_bytes(), 1)
        print("PASS task", op, control, data)
        yield item


def wire(f, old):
    dest = f.output("wire")
    target = dest / "item"
    target.write_bytes(old)
    auth = f.login()

    def call(action, sequence=0, code=200, headers=auth, **data):
        with closing(f.connect()) as conn:
            conn.request(
                "POST",
                "/service/file/archive/incremental/" + action,
                json.dumps(dict(version=2, sequence=sequence, **data)).encode(),
                {**headers, "Content-Type": "application/json"},
            )
            r = conn.getresponse()
            body = r.read()
            assert r.status == code, (action, r.status, body[:200])
            if code == 200:
                return json.loads(body)

    spec = dict(phase="push", policy=UPDATE[1], method="tar", directory=str(dest))

    def push(key, payload, ok=False):
        with closing(f.connect()) as conn:
            conn.putrequest("POST", ENDPOINT)
            for name, value in {
                **auth,
                "Content-Type": "application/octet-stream",
                "Transfer-Encoding": "chunked",
                "Trailer": "Content-Digest",
                "Netdisk-Archive-Method": "tar",
                "Netdisk-Archive-Incremental": json.dumps(key),
            }.items():
                conn.putheader(name, value)
            conn.endheaders()
            if payload is None:
                assert conn.getresponse().status == 400
                return
            send(conn, payload)
            code, body = end(conn, hashlib.sha256(payload).digest())
            assert (code == 200) == ok, (code, body[:200])

    def ticket(bad=None, preview=False):
        key = call("preflight/open" if preview else "open", **spec)["planId"]
        size = str(len(old) + 1)
        entry = dict(name="item", kind="REGULAR", size=size, target="")
        call("step", 1, phase="probe", planId=key, entries=[entry])
        call("step", 2, phase="compare", planId=key)
        sig = call("step", 3, phase="delta-probe", planId=key)
        raw = base64.b64decode(sig["page"], validate=True)
        assert sig["lastPage"] and len(raw) == 36 * ((len(old) + 65535) // 65536)
        if bad == "cancel":
            call("cancel", planId=key)
            call("status", planId=key, code=400)
            return
        data = hashlib.sha256(b"x" + old).digest() + struct.pack(
            ">QQQQ", 2**64 - 1, 1, 65536 if bad == "range" else 0, len(old)
        )
        if bad == "short":
            data = data[:-1]
        call(
            "step",
            4,
            phase="delta-plan",
            planId=key,
            entryIndex=0,
            baseBytes="0",
            lastPage=True,
            page=base64.b64encode(data).decode(),
            code=400 if bad in ("range", "short") else 200,
        )
        if bad and bad != "seal":
            return
        call("step", 5, phase="delta-probe", planId=key)
        fields = [
            "netdisk-archive-incremental-v2:rollsum32:sha256",
            "tar",
            "",
            "",
            UPDATE[1],
            "item",
            "REGULAR",
            size,
            "R",
            "",
            "0",
            str(len(old)),
            "65536",
        ]
        digest = sha(
            b"".join(str(len(x)).encode() + b":" + x for x in [*(v.encode() for v in fields), raw, data])
        )
        if preview:
            if bad == "seal":
                call("seal", 6, code=400, phase="seal", planId=key, planSha256=digest)
            else:
                reply = call("preflight/finish", 6, phase="estimate", planId=key, planSha256=digest)
                assert reply["phase"] == "estimated" and not reply.get("ticket")
                call("status", planId=key, code=400)
            assert target.read_bytes() == old
            return
        ack = call("seal", 6, phase="seal", planId=key, planSha256=digest)
        return {k: ack[k] for k in ("planId", "ticket", "planSha256")}

    ticket(preview=True)
    ticket("seal", preview=True)
    for bad in ("range", "short", "cancel"):
        ticket(bad)
    for payload in [b"y", b"", b"xx"]:
        push(ticket(), archive(("item", payload)))
        assert target.read_bytes() == old
    key = ticket()
    target.write_bytes(b"competitor")
    push(key, archive(("item", b"x")))
    assert target.read_bytes() == b"competitor"
    target.write_bytes(old)
    key = ticket()
    push(key, archive(("item", b"x")), True)
    push(key, None)
    assert target.read_bytes() == b"x" + old
    print("PASS invalid instructions, cancellation, payload integrity, race, single-use ticket")


def run(f, args):
    old = os.urandom(5 * 1024 * 1024 + 376) + b"z"
    src = f.root / "差异.bin"
    src.write_bytes(b"x" + old)
    protocols = ["http", "grpc"] if args.grpc else ["http"]
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    cmd = [*f.base, "--tls-ca-file", roots, "--task-history", "sqlite", "--archive-receipts", "sqlite"]
    items, receipts = [], []
    with process(peer.base, home), process(cmd, f.root):
        f.login()
        if args.browser:
            source = f.root / "browser-source"
            files = contents(source)
            (source / "1").write_bytes(b"x" + os.urandom(4194304))
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(
                [
                    "node",
                    script,
                    f.origin,
                    peer.origin[8:],
                    f.root,
                    source,
                    files[0],
                    files[1],
                    f.root / "browser",
                    "delta",
                ],
                env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                timeout=100,
                check=True,
            )

        for mode in protocols:
            native(f, mode, src, old, receipts)
            mixed(f, mode, old)
        if args.coverage:
            coverage(f, protocols)
        wire(f, old)
        proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
        proxy.allowed = {(HOST, int(peer.origin.rsplit(":", 1)[1])), (HOST, peer.rpc)}
        proxy.targets, proxy.records = [], []
        with serving(proxy) as port:
            for control in protocols:
                for data in protocols:
                    items.extend(tasks(f, peer, roots, src, old, control, data, proxy, port))
    with process(cmd, f.root):
        f.login()
        for key, stats in receipts:
            assert cli(f, key, args.grpc)["incremental"] == stats
        for item in items:
            (row,) = f.invoke("status", "--task", item["taskId"], protocol=protocols[-1])
            for name in ("archiveReceipt", "archivePull", "verifiedHttpsUpload"):
                assert row.get(name) == item.get(name), row
        print("PASS receipt and task history after SQLite restart", flush=True)

    with process(f.base, f.root):
        f.login()
        dest = f.output("memory") / src.name
        dest.write_bytes(old)
        (row,) = f.call(
            "upload", "--archive", "--method", "tar", "--source", src, "--delta", *UPDATE, protocol="http"
        )
        verify(row, dest, src.read_bytes(), 1)
        assert cli(f, row["receiptId"], args.grpc)["incremental"] == row["incremental"]
        print("PASS memory receipt")
    if args.previous:
        home = f.root / "old"
        home.mkdir()
        old = Client(home, args.previous.resolve(), f.cli, args.grpc)
        with process(old.base, home):
            dest = old.output("unsupported")
            for p in protocols:
                old.call(
                    "upload",
                    "--archive",
                    "--method",
                    "tar",
                    "--source",
                    src,
                    "--delta",
                    *UPDATE,
                    protocol=p,
                    error=True
                )
                old.call(
                    "download",
                    "--archive",
                    "--extract",
                    "--method",
                    "tar",
                    "--source",
                    src,
                    "--delta",
                    *UPDATE,
                    protocol=p,
                    error=True
                )
            assert not list(dest.iterdir())
        print("PASS old peer refuses before body", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument(
        "--coverage", action="store_true", help="Exercise four signature pages with a 1 GiB file"
    )
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="delta-") as tmp:
        run(Client(Path(tmp), exe, exe, args.grpc), args)
