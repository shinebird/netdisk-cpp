# Read-only verification and mixed HTTP/gRPC peers on local TLS.
import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import socketserver
import ssl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import sqlite3
import time
from concurrent.futures import ThreadPoolExecutor
import subprocess
import tempfile

from local_tls import issue
from native_upload import Fixture
from outbound_network import Connect
from resumable_upload import protocol
from server import HOST, process, request
from transfer_socks5 import SocksServer, serving
from transfer_task_list_watch import PATH, frame, websocket


def verify(exe, src, dest, *extra, mode="local", f=None, peer=None, transport="http",
           route="http", expected=0, roots=None):
    cmd = [exe, "verify", "--mode", mode, "--source", src]
    if dest is not None:
        cmd.extend(["--destination", dest])
    secret = ""
    if f:
        cmd.extend(["--server", f.origin, "--username", "user", "--password-stdin",
                    "--protocol", transport, "--tls-ca-file", roots or f.env["SSL_CERT_FILE"]])
        if transport == "grpc":
            cmd.extend(["--grpc-port", str(f.rpc)])
        secret = f.secret + "\n"
    if peer:
        cmd.extend(["--peer", peer.origin, "--peer-username", "user", "--peer-protocol", route])
        if route == "grpc":
            cmd.extend(["--peer-grpc-port", str(peer.rpc)])
        secret += peer.secret + "\n"
    proc = subprocess.run([*cmd, *extra], input=secret, text=True, encoding="utf8", errors="replace",
                          cwd=src.parent, capture_output=True, timeout=90)
    assert proc.returncode == expected, (cmd, proc.returncode, proc.stderr[-500:], proc.stdout[:400])
    if expected == 3:
        assert not proc.stdout and proc.stderr
        return proc.stderr
    report = json.loads(proc.stdout)
    assert report["result"] == ("MATCH", "DIFFERENT", "INCOMPLETE")[expected], report
    assert report["complete"] == (expected != 2)
    assert str(src) not in proc.stdout and "Token" not in proc.stdout
    return report


def local(exe, a, b):
    def run(*extra, expected=0):
        return verify(exe, a, b, *extra, expected=expected)

    for tree in a, b:
        (tree / "中文" / "empty").mkdir(parents=True)
        (tree / "zero").touch()
    run()
    data = os.urandom(8 * 1024 * 1024 + 377)
    digest = hashlib.sha256(data).hexdigest()
    for tree in a, b:
        (tree / "clang").write_bytes(data)
    for name, body in [("zero", b""), ("clang", data)]:
        expected = hashlib.sha256(body).hexdigest()
        assert verify(exe, a / name, None, "--sha256", expected.upper())["actualSha256"] == expected
    verify(exe, a / "clang", None, "--sha256", "0" * 64, expected=1)
    verify(exe, a / "clang", None, "--sha256", "xyz", expected=3)
    verify(exe, a, None, "--sha256", digest, expected=2)
    verify(exe, a / "clang", b / "missing", expected=1)
    assert not (b / "missing").exists()
    (b / "clang").write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    t = (a / "clang").stat().st_mtime_ns
    os.utime(b / "clang", ns=(t, t))
    assert run(expected=1)["contentMismatches"] == "1"
    (b / "clang").write_bytes(b".")
    assert run(expected=1)["sourceHashedBytes"] == "0"
    (b / "clang").write_bytes(data)
    (a / "missing").touch()
    (b / "extra").touch()
    (b / "中文/empty").rmdir()
    (b / "中文/empty").touch()
    report = run("--report-limit", "1", expected=1)
    assert report["truncated"] and report["differences"] == "3" and len(report["issues"]) == 1
    (b / "中文/empty").unlink()
    assert run("--report-limit", "0", expected=1)["truncated"]
    (b / "中文/empty").mkdir()
    (a / "missing").unlink()
    assert run("--ignore-extra")["extraFiles"] == "1"
    (b / "extra").unlink()
    for name in ("clang-cl", "clang-dxc", "clang-cpp"):
        (a / name).hardlink_to(a / "clang")
        (b / name).write_bytes(data)
    assert {i["code"] for i in run(expected=1)["issues"]} == {"HARDLINK_SPLIT"}
    assert {i["code"] for i in verify(exe, b, a, expected=1)["issues"]} == {"HARDLINK_MERGED"}
    assert run("--hard-links", "content")["warnings"] == "3"
    for name in ("clang-cl", "clang-dxc", "clang-cpp"):
        (b / name).unlink()
        (b / name).hardlink_to(b / "clang")
    (a.parent / "outside").hardlink_to(a / "clang")
    report = run()
    assert report["sourceHashedBytes"] == report["destinationHashedBytes"] == str(len(data))
    try:
        (a / "sym").symlink_to("clang")
    except OSError as error:
        print("SKIP symbolic links", error)
    else:
        (b / "sym").symlink_to("clang")
        run()
        (b / "sym").unlink()
        (b / "sym").symlink_to("clang-cl")
        assert run(expected=1)["linkMismatches"] == "1"
        (b / "sym").unlink()
        (b / "sym").write_bytes(data)
        assert run("--hard-links", "content", expected=1)["typeMismatches"] == "1"
        (b / "sym").unlink()
        for target, code in (("broken", "BROKEN_LINK"), ("sym", "LINK_CYCLE"),
                             ("../outside", "UNSUPPORTED_ENTRY")):
            (b / "sym").symlink_to(target)
            assert code in {i["code"] for i in run(expected=2)["issues"]}
            (b / "sym").unlink()
        (b / "sym").symlink_to("clang")
        print("PASS symlinks, copy, broken, cycle and escape")
    if os.name == "nt":
        import _winapi
        link = b / "junction"
        _winapi.CreateJunction(str(a), str(link))
        try:
            report = run(expected=2)
            assert int(report["destinationEntries"]) == int(report["sourceEntries"]) + 1
            assert "UNSUPPORTED_ENTRY" in {i["code"] for i in report["issues"]}
        finally:
            link.rmdir()
        print("PASS no traversal through directory junction")
    protected = b / "uploads.db"
    protected.write_bytes(b"hidden")
    report = run(expected=2)
    assert "uploads.db" not in json.dumps(report)
    verify(exe, protected, a / "clang", expected=3)
    protected.unlink()
    deep = a.parent / "deep"
    (deep.joinpath(*(["d"] * 65))).mkdir(parents=True)
    assert verify(exe, deep, deep, expected=2)["issues"][0]["code"] == "DEPTH_LIMIT"
    print("PASS local checksum, exact paths, empty files and directories, hard links, samples and limits")
    return digest


def post(f, auth, op, data, expected=200):
    with closing(f.connect()) as conn:
        return send(conn, auth, op, data, expected)


def send(conn, auth, op, data, expected=200):
    conn.timeout = 60
    conn.request("POST", "/service/file/verify/" + op, json.dumps(data),
                 {"Content-Type": "application/json", **auth})
    response = conn.getresponse()
    raw = response.read()
    assert response.status == expected, (op, response.status, raw[:250])
    if expected == 200:
        if op in ("scan", "digests"):
            assert response.chunked
            return [json.loads(line) for line in raw.splitlines()]
        return json.loads(raw)


def sessions(f, a, b, grpc):
    auth = f.login()
    cap = json.loads(request(f.connect, auth["Token"])[1])["integrityVerification"]
    assert cap["version"] == 1 and cap["algorithm"] == "sha256" and cap["links"]
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/file/verify/open", "{}", {"Content-Type": "application/json"})
        assert conn.getresponse().status != 200

    def reserve():
        return {"verificationId": post(f, auth, "open", {})["verificationId"]}

    protected = f.root / "bin/uploads.db"
    alias = b / "private-alias"
    with protected.open("xb") as out:
        out.write(b"private test content")
    try:
        alias.hardlink_to(protected)
        post(f, auth, "run", dict(reserve(), source=str(alias), sha256="0" * 64), 400)
        hidden = post(f, auth, "run", dict(reserve(), source=str(b), destination=str(a)))
        assert hidden["result"] == "INCOMPLETE" and alias.name not in json.dumps(hidden)
        if grpc:
            verify(f.cli, alias, None, "--sha256", "0" * 64, mode="server", f=f, transport="grpc", expected=3)
        print("PASS protected database hard-link alias withheld")
    finally:
        alias.unlink(missing_ok=True)
        protected.unlink()

    ref, other = reserve(), reserve()
    post(f, auth, "open", {}, 503)
    login = request(f.connect, username="other", password=f.secret)
    other_user = dict(username="other", Token=json.loads(login[1])["Token"])
    post(f, other_user, "status", ref, 404)
    post(f, other_user, "cancel", ref, 404)
    with websocket(f.connect, auth, PATH, absolute=True) as ws:
        ws.command(dict(ref, action="subscribeIntegrity", version=1), False)
        initial = frame(ws)
        assert initial["state"] == "RESERVED" and initial["type"] == "integrity"
        assert initial["verificationId"] == ref["verificationId"]
        post(f, auth, "cancel", ref)
        assert frame(ws)["state"] == "CANCELLED"
    key = reserve()
    post(f, auth, "scan", dict(other, root=str(b)))
    post(f, auth, "run", dict(key, source=str(a), destination=str(b)), 503)
    post(f, auth, "cancel", other)
    post(f, auth, "cancel", key)
    ref = reserve()
    lines = post(f, auth, "scan", dict(ref, root=str(a)))
    assert lines[-1]["last"] and lines[-1]["count"] == str(sum(len(m["entries"]) for m in lines))
    entries = [item for m in lines for item in m["entries"]]
    bits = bytearray((len(entries) + 7) // 8)
    idx = next(e["index"] for e in entries if e["relativePath"] == "zero")
    bits[idx // 8] |= 1 << (idx % 8)
    select = dict(ref, selectedEntries=bits.hex(), manifestToken=lines[-1]["manifestToken"])
    post(f, auth, "digests", dict(select, root=str(b)), 400)
    post(f, auth, "digests", dict(select, manifestToken="0" * 32), 409)
    (a / "zero").write_bytes(b"changed")
    result = post(f, auth, "digests", select)
    assert result[-1]["last"] and result[-1]["digests"][0]["error"] == "CHANGED", result
    (a / "zero").write_bytes(b"")
    post(f, auth, "digests", select, 409)
    ref = reserve()
    m = post(f, auth, "scan", dict(ref, root=str(a)))[-1]
    post(f, auth, "digests", dict(ref, manifestToken=m["manifestToken"], selectedEntries="ff"), 400)
    assert post(f, auth, "status", ref)["state"] == "FAILED"
    if grpc:
        client = protocol(f.root)
        with client(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as rpc:
            ref = reserve()
            data = dict(verification_id=bytes.fromhex(ref["verificationId"]))
            assert rpc("GetIntegrityStatus", data).state == "RESERVED"
            assert rpc("CancelIntegrityVerification", data).state == "CANCELLED"
            rem = rpc("OpenIntegrityVerification", {})
            ref = dict(verificationId=rem.verification_id.hex())
            assert post(f, auth, "status", ref)["state"] == "RESERVED"
            assert post(f, auth, "cancel", ref)["state"] == "CANCELLED"
    print("PASS authentication, ownership, reservation, scan admission, WSS, selection binding, changes and cross-control")


def activity(f, modes):
    auth = f.login()
    many = f.root / "many"
    many.mkdir()
    for index in range(513):
        (many / str(index)).write_bytes(str(index).encode())
    for mode in modes:
        report = verify(f.cli, many, many, f=f, mode="local-server", transport=mode)
        assert report["matchedFiles"] == "513", report
    huge = f.root / "cancel.dat"
    with huge.open("wb") as file:
        file.truncate(256 * 1024 * 1024 + 377)
    with ThreadPoolExecutor(1) as worker, closing(f.connect()) as monitor:
        for phase, path in (("SCANNING", many), ("HASHING", huge)):
            ref = {"verificationId": send(monitor, auth, "open", {})["verificationId"]}
            result = worker.submit(post, f, auth, "run", dict(ref, source=str(path), destination=str(path)), 503)
            end = time.monotonic() + 12
            while True:
                state = send(monitor, auth, "status", ref)
                if state["state"] == "RUNNING" and state["phase"] == phase:
                    break
                assert not result.done() and time.monotonic() < end, state
            assert request(f.connect, auth["Token"])[0] == 200
            assert send(monitor, auth, "cancel", ref)["state"] in ("CANCELLING", "CANCELLED")
            result.result()
            assert send(monitor, auth, "status", ref)["state"] == "CANCELLED"
    if "grpc" in modes:
        import grpc
        channel = protocol(f.root)
        with channel(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as rpc, ThreadPoolExecutor(1) as worker:
            for by_http in (True, False):
                if by_http:
                    ref = {"verificationId": post(f, auth, "open", {})["verificationId"]}
                    data = dict(verification_id=bytes.fromhex(ref["verificationId"]))
                    result = worker.submit(post, f, auth, "run",
                                           dict(ref, source=str(huge), destination=str(huge)), 503)
                else:
                    data = dict(verification_id=rpc("OpenIntegrityVerification", {}).verification_id)
                    ref = {"verificationId": data["verification_id"].hex()}
                    result = worker.submit(rpc, "RunIntegrityVerification",
                                           dict(data, source=str(huge), destination=str(huge)), grpc.StatusCode.CANCELLED)
                end = time.monotonic() + 12
                while True:
                    state = (rpc("GetIntegrityStatus", data).state if by_http else
                             post(f, auth, "status", ref)["state"])
                    if state == "RUNNING":
                        break
                    assert not result.done() and time.monotonic() < end, state
                if by_http:
                    rpc("CancelIntegrityVerification", data)
                else:
                    post(f, auth, "cancel", ref)
                result.result()
                assert rpc("GetIntegrityStatus", data).state == post(f, auth, "status", ref)["state"] == "CANCELLED"
        print("PASS HTTP/gRPC active cancellation in both directions")

    ref = {"verificationId": post(f, auth, "open", {})["verificationId"]}
    copy = f.root / "copy.dat"
    with copy.open("wb") as file:
        file.truncate(huge.stat().st_size)
    for path in huge, copy:
        with path.open("r+b") as file:
            file.write(b"a")
    # Windows keeps the open file read-only. Change the source during the second digest.
    # Reuse the status connection so a fresh TLS handshake cannot hide the mutation window.
    with ThreadPoolExecutor(1) as worker, closing(f.connect()) as monitor:
        assert send(monitor, auth, "status", ref)["state"] == "RESERVED"
        result = worker.submit(post, f, auth, "run", dict(ref, source=str(huge), destination=str(copy)))
        end = time.monotonic() + 12
        size = huge.stat().st_size
        while True:
            sample = send(monitor, auth, "status", ref)
            if 0 < int(sample["destinationHashedBytes"]) < size:
                break
            assert not result.done() and time.monotonic() < end, sample
            time.sleep(.003)
        with huge.open("r+b") as changed:
            changed.write(b"x")
        after = send(monitor, auth, "status", ref)
        assert after["state"] == "RUNNING" and int(after["destinationHashedBytes"]) < size, after
        report = result.result()
        assert report["result"] == "INCOMPLETE", report
        assert any(i["code"] == "SOURCE_CHANGED" for i in report["issues"]), report
        print("PASS source changed during second digest", sample["destinationHashedBytes"],
              after["destinationHashedBytes"])
    verify(f.cli, many, many, f=f, mode="server")
    print("PASS multiple batches, active scan/hash cancellation, short requests and permit reuse")


def matrix(f, peer, modes, a, b, roots, digest):
    verify(f.cli, a, b, mode="server", f=f, roots=peer.base[peer.base.index("--tls-cert-chain") + 1], expected=3)
    for transport in modes:
        args = dict(f=f, transport=transport)
        verify(f.cli, a / "clang", None, "--sha256", digest, mode="server", **args)
        for mode in ("server", "local-server", "server-local"):
            report = verify(f.cli, a, b, mode=mode, **args)
            assert report["sourceHashedBytes"] == report["destinationHashedBytes"] == str((a / "clang").stat().st_size)
            (b / "extra").touch()
            assert verify(f.cli, a, b, mode=mode, expected=1, **args)["extraFiles"] == "1"
            (b / "extra").unlink()
        for route in modes:
            verify(f.cli, a, b, mode="server-peer", peer=peer, roots=roots, route=route, **args)
            print("PASS peer", transport, route)
    endpoint = HOST, int(f.origin.rsplit(":", 1)[1])
    allowed = {endpoint, (HOST, f.rpc)} if "grpc" in modes else {endpoint}
    for kind in ("http", "socks5"):
        if kind == "http":
            proxy = socketserver.ThreadingTCPServer((HOST, 0), Connect)
            proxy.allowed, proxy.targets, proxy.records = allowed, [], []
        else:
            proxy = SocksServer({x: x for x in allowed})
        with serving(proxy) as port:
            for transport in modes:
                proxy.targets.clear()
                verify(f.cli, a, b, "--proxy-type", kind, "--proxy-host", HOST, "--proxy-port", str(port),
                       "--tls-hello-record-bytes", "128", f=f, mode="local-server", transport=transport)
                assert set(proxy.targets) == (allowed if transport == "grpc" else {endpoint})
            if kind == "http":
                assert proxy.records and all(max(r) <= 128 for r in proxy.records)
    print("PASS read-only matrix, CONNECT, SOCKS5, segmented ClientHello")


def interrupted(f, lifecycle):
    with process([lifecycle.resolve()], f.root) as child:
        child.stdin.write(f"{f.origin.rsplit(':', 1)[1]} 0 1\n")
        child.stdin.flush()
        assert child.stdout.readline().strip() == "ready"
        auth = f.login()
        ref = dict(verificationId=post(f, auth, "open", {})["verificationId"])
        with closing(f.connect()) as conn:
            path = str(f.root / "cancel.dat")
            conn.request("POST", "/service/file/verify/run", json.dumps(dict(ref, source=path, destination=path)),
                         {**auth, "Content-Type": "application/json"})
            for _ in range(100):
                if post(f, auth, "status", ref)["state"] == "RUNNING":
                    break
                time.sleep(.01)
            else:
                raise AssertionError("verification did not start")
            child.stdin.write("stop\n")
            child.stdin.flush()
            assert child.wait(timeout=15) == 0
    print("PASS server stop during active verification")


def broken_stream(f, a):
    # A small scripted peer returns incomplete or inconsistent verification batches.
    from types import SimpleNamespace

    ref = dict(verificationId="ab" * 16)
    metadata = dict(index=0, relativePath="", kind="REGULAR", size="0", hardLinkGroup=1, linkTarget="")
    digest = dict(index=0, sha256=hashlib.sha256(b"").hexdigest(), bytesRead="0", error="")
    frame = dict(ref, manifestToken="cd" * 16, sequence=0, count="1", last=True, error="",
                 entries=[], digests=[])

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def send_json(self, value, stream=False):
            raw = json.dumps(value).encode()
            self.send_response(200)
            if stream:
                raw += b"\n"
                self.send_header("Content-Type", "application/x-ndjson")
                self.send_header("Transfer-Encoding", "chunked")
                raw = ("%x\r\n" % len(raw)).encode() + raw + b"\r\n"
                if case != "disconnect":
                    raw += b"0\r\n\r\n"
            else:
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(raw)

        def large_scan(self):
            # Cross the index budget without creating a large number of real files.
            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                for seq in range(420):
                    entries = [dict(metadata, index=i, hardLinkGroup=i + 1, relativePath=f"{i:0220d}")
                               for i in range(seq * 256, (seq + 1) * 256)]
                    if not seq:
                        entries[0] = dict(metadata, kind="DIRECTORY", hardLinkGroup=0)
                    data = dict(frame, entries=entries, sequence=seq, count="0", last=False)
                    raw = json.dumps(data).encode() + b"\n"
                    self.wfile.write(("%x\r\n" % len(raw)).encode() + raw + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
            except OSError:
                pass  # Client aborts the scan once the budget is exhausted.

        def do_GET(self):
            self.send_json(dict(integrityVerification=dict(version=1, algorithm="sha256",
                                                            file=True, directory=True, links=True)))

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            action = self.path.rsplit("/", 1)[-1]
            if action == "login":
                self.send_json(dict(loginStatus="success", Token="test"))
            elif action in ("open", "cancel"):
                self.send_json(dict(ref, sequence=1, phase="SCANNING", state="RESERVED", result="",
                                    sourceEntries="0", destinationEntries="0", comparedFiles="0",
                                    candidateFiles="0", sourceHashedBytes="0", destinationHashedBytes="0",
                                    errors="0", differences="0"))
            elif action == "scan":
                if case == "budget":
                    return self.large_scan()
                entry = dict(metadata, index=int(case == "index"))
                self.send_json(dict(frame, entries=[entry], sequence=int(case == "sequence")), True)
            else:
                assert action == "digests"
                packet = dict(frame, digests=[digest])
                if case == "digest":
                    packet["digests"] = [dict(digest, sha256="ab")]
                if case == "missing":
                    packet.update(last=False, count="0")
                if case == "token":
                    packet["manifestToken"] = "ef" * 16
                self.send_json(packet, True)

    mock = ThreadingHTTPServer((HOST, 0), Peer)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(f.env["SSL_CERT_FILE"], f.base[f.base.index("--tls-private-key") + 1])
    mock.socket = tls.wrap_socket(mock.socket, server_side=True)
    with serving(mock) as number:
        client = SimpleNamespace(secret="fixture", env=f.env, origin=f"https://{HOST}:{number}")
        for case in ("ok", "index", "sequence", "digest", "missing", "token", "disconnect"):
            verify(f.cli, a / "zero", a / "zero", f=client, mode="local-server",
                   expected=0 if case == "ok" else 3)
        case = "budget"
        report = verify(f.cli, a, a, f=client, mode="local-server", expected=2)
        assert report["issues"][0]["code"] == "MEMORY_LIMIT", report
        print("PASS memory cap for large remote manifests")
    print("PASS invalid index, sequence, digest length, missing terminal, wrong token and disconnect")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--only", choices=["local", "network", "browser"])
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory() as home:
        root = Path(home)
        a, b = root / "source", root / "目标树"
        digest = local(exe, a, b)
        if args.only == "local":
            return
        f = Fixture(root, exe, exe, args.grpc)
        with closing(sqlite3.connect(root / "users.db")) as db:
            db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
            db.commit()
        peer_home = root / "peer"
        peer_home.mkdir()
        peer = Fixture(peer_home, exe, exe, args.grpc)
        cert, key = issue(peer_home, "remote")
        peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
        peer.base[peer.base.index("--tls-private-key") + 1] = key
        roots = root / "roots.pem"
        roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
        with process(peer.base, peer_home), process([*f.base, "--tls-ca-file", roots], root):
            if args.only != "browser":
                sessions(f, a, b, args.grpc)
                activity(f, ["http", "grpc"] if args.grpc else ["http"])
                matrix(f, peer, ["http", "grpc"] if args.grpc else ["http"], a, b, roots, digest)
                assert not (root / "bin/uploads.db").exists()
            if args.browser or args.only == "browser":
                f.login()
                script = Path(__file__).resolve().parents[1] / "frontend/tests/integrity.mjs"
                large = root / "browser.dat"
                with large.open("wb") as file:
                    file.truncate(512 * 1024 * 1024)
                subprocess.run(["node", script, f.origin, a, b, digest, large, peer.origin, str(peer.rpc if args.grpc else 0)],
                               timeout=120, check=True, env={**f.env, "NETDISK_TEST_PASSWORD": f.secret,
                                                            "NETDISK_PEER_PASSWORD": peer.secret})
            if args.previous:
                prev = args.previous.resolve()
                old = subprocess.run([prev, "stat", "--server", f.origin, "--username", "user",
                                      "--password-stdin", "--path", a], env=f.env, input=f.secret + "\n",
                                     capture_output=True, text=True, timeout=20)
                assert old.returncode == 0, old.stderr
        if args.only != "browser":
            broken_stream(f, a)
            if args.lifecycle:
                interrupted(f, args.lifecycle)
        if args.previous:
            old_home = root / "previous"
            old_home.mkdir()
            old = Fixture(old_home, prev, exe, args.grpc)
            with process(old.base, old_home):
                old.login()
                for mode in ["http", "grpc"] if args.grpc else ["http"]:
                    assert "PEER_UNSUPPORTED" in verify(exe, a, b, mode="local-server", f=old,
                                                       transport=mode, expected=3)
            print("PASS P47 interoperability and unsupported peer rejection")


if __name__ == "__main__":
    main()
