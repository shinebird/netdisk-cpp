"""P36 ephemeral, owner-scoped inspection sessions on isolated TLS listeners."""
import argparse
from contextlib import closing, ExitStack
import http.client
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import tempfile
import time

from archive_links import Client, process, protocol
from archive_preflight import report, request
from batch_upload_websocket import websocket
from native_files import file_service
from server import request as login
from transfer_task_list_watch import PATH, frame, post


def controls(f, auth, source, grpc):
    def issue(kind="source"):
        return request(f, auth, "open", {"kind": kind})[0]

    def query(session, action="status", login=auth, code=200):
        return request(f, login, action, {"preflightId": session["preflightId"]}, code)

    def run(session, expected=200):
        return request(f, dict(auth, **{"Netdisk-Preflight-Id": session["preflightId"]}),
                       "source", source, expected)

    status, data = login(f.connect, auth["Token"])
    caps = json.loads(data)["archivePreflight"]
    assert status == 200 and caps["version"] == caps["sessionVersion"] == 1
    assert caps["cancellation"] and caps["progressWebSocket"]
    assert caps["issueSummaryVersion"] == 1 and caps["issueContext"] and caps["maxIssueGroups"] == 64
    status, data = login(f.connect, username="other", password=f.secret)
    assert status == 200
    other = dict(username="other", Token=json.loads(data)["Token"])
    request(f, {}, "open", dict(kind="source"), 401)
    request(f, auth, "open", dict(kind="wrong"), 400)
    request(f, auth, "status", dict(preflightId="123"), 400)
    first, second = issue(), issue("extract")
    assert first["state"] == "RESERVED" and len(bytes.fromhex(first["preflightId"])) == 16
    request(f, auth, "open", dict(kind="source"), 503)
    for action in ("status", "cancel"):
        query(first, action, other, 404)
    run(second, 409)
    assert query(second, "cancel")[0]["state"] == "CANCELLED"
    run(second, 409)
    # A different account cannot select an owner. Saturate just its own subscriber quota.
    own = request(f, other, "open", {"kind": "source"})[0]
    with ExitStack() as stack:
        for n in range(5):
            visitor = stack.enter_context(websocket(f.connect, other, PATH, absolute=True))
            visitor.command(dict(action="subscribePreflight", version=1, preflightId=own["preflightId"]), False)
            if n == 4:
                assert int.from_bytes(visitor.receive(8)[:2], "big") == 1013
            else:
                assert frame(visitor)["state"] == "RESERVED"
        assert query(first)[0] == first
    assert query(own, "cancel", other)[0]["state"] == "CANCELLED"
    print("PASS independent subscriber quota and WSS disconnect without business cancellation")
    with websocket(f.connect, auth, PATH, absolute=True) as ws:
        ws.command(dict(action="subscribePreflight", version=1, preflightId=first["preflightId"]), False)
        initial = frame(ws)
        assert initial.pop("type") == "preflight" and initial == first
        assert run(first)[-1]["summary"]["status"] == "READY"
        while True:
            current = frame(ws)
            assert current["type"] == "preflight" and int(current["sequence"]) > int(initial["sequence"])
            assert str(f.root) not in json.dumps(current) and auth["Token"] not in json.dumps(current)
            initial = current
            if current["state"] == "COMPLETED":
                break
    final = query(first)[0]
    assert final == query(first, "cancel")[0] and final["files"] == "1"
    assert final["logicalBytes"] == final["payloadBytes"] == "377"
    run(first, 409)
    with websocket(f.connect, auth, PATH, absolute=True) as ws:
        ws.command(dict(action="subscribePreflight", version=1, preflightId=first["preflightId"]), False)
        assert frame(ws)["sequence"] == final["sequence"]
    dest = issue("destination")
    req = dict(directory=str(f.destination), method="tar", codec="", confirmed=False, links="off", entries=[])
    request(f, dict(auth, **{"Netdisk-Preflight-Id": dest["preflightId"]}), "destination", req)
    assert query(dest)[0]["state"] == "COMPLETED"
    rejected = issue("destination")
    request(f, dict(auth, **{"Netdisk-Preflight-Id": rejected["preflightId"]}), "destination",
            dict(req, directory="relative"), 400)
    assert query(rejected)[0]["state"] == "FAILED"
    blocked = issue()
    invalid = dict(selection=dict(paths=[str(f.root / "absent")], method="tar"))
    rows = request(f, dict(auth, **{"Netdisk-Preflight-Id": blocked["preflightId"]}), "source", invalid)
    assert rows[-1]["summary"]["status"] == "BLOCKED" and query(blocked)[0]["state"] == "COMPLETED"
    print("PASS allocation, quota, owner, kind, one-shot binding, WSS snapshot, terminal replay")
    if grpc:
        import grpc as rpc
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
            status = call("OpenArchivePreflight", dict(kind="source"))
            assert len(status.preflight_id) == 16 and status.state == "RESERVED"
            across = dict(preflightId=status.preflight_id.hex())
            run(across)
            ref = dict(preflight_id=status.preflight_id)
            assert call("GetArchivePreflightStatus", ref).state == "COMPLETED"
            call("GetArchivePreflightStatus", dict(preflight_id=b"wrong"), rpc.StatusCode.INVALID_ARGUMENT)
            opened = issue()
            ref = dict(preflight_id=bytes.fromhex(opened["preflightId"]))
            assert call("CancelArchivePreflight", ref).state == "CANCELLED"
            assert query(opened)[0]["state"] == "CANCELLED"
            run(opened, 409)
        print("PASS HTTP to gRPC and gRPC to HTTP controls")
    assert not post(f, auth, "list", {})["tasks"]
    return issue, query, run


def cancel_scan(f, auth, folder, grpc, issue, query, run):
    session = issue()
    ident = session["preflightId"]
    body = dict(selection=dict(method="tar", paths=[str(folder)], preserveLinks=True), includeManifest=True)
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/file/archive/preflight/source", json.dumps(body),
                     {**auth, "Content-Type": "application/json", "Netdisk-Preflight-Id": ident})
        start = time.monotonic()
        while True:
            snap = query(session)[0]
            if snap["state"] == "RUNNING" and int(snap["enumerated"]) > 0:
                break
            assert snap["state"] in ("RESERVED", "RUNNING") and time.monotonic() - start < 10, snap
        if grpc:
            with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
                state = call("CancelArchivePreflight", {"preflight_id": bytes.fromhex(ident)}).state
        else:
            state = query(session, "cancel")[0]["state"]
        assert state in ("CANCELLING", "CANCELLED"), state
        while True:
            final = query(session)[0]
            if final["state"] == "CANCELLED":
                break
            assert final["state"] == "CANCELLING" and time.monotonic() - start < 15
        assert final == query(session, "cancel")[0]
        try:
            data = conn.getresponse().read()
            assert b'"summary"' not in data
        except (OSError, http.client.HTTPException):
            pass
    fresh = issue()
    assert query(session, "cancel")[0] == final
    run(fresh)
    assert query(fresh)[0]["state"] == "COMPLETED"
    print("PASS interrupted link plan, immediate retry, stale cancellation", snap["phase"], final["enumerated"])


def grpc_stream(f, auth, folder, issue, query, run):
    import grpc
    from google.protobuf import message_factory

    service = file_service(f)
    method = service.methods_by_name["PreflightArchiveSource"]
    message = message_factory.GetMessageClass(method.input_type)
    response = message_factory.GetMessageClass(method.output_type)
    pem = Path(f.env["SSL_CERT_FILE"]).read_bytes()
    session = issue()
    ident = session["preflightId"]
    metadata = (("authorization", "Bearer " + auth["Token"]), ("netdisk-preflight-id", ident))
    with grpc.secure_channel(f"127.0.0.1:{f.rpc}", grpc.ssl_channel_credentials(pem)) as channel:
        invoke = channel.unary_stream("/" + service.full_name + "/PreflightArchiveSource",
                                      request_serializer=message.SerializeToString,
                                      response_deserializer=response.FromString)
        arg = message(selection=dict(paths=[str(folder)]), include_manifest=True)
        rows = invoke(arg, metadata=metadata, timeout=30)
        assert next(rows).entries
        assert query(session, "cancel")[0]["state"] in ("CANCELLING", "CANCELLED")
        try:
            for row in rows:
                assert not row.HasField("summary")
            raise AssertionError("missing cancelled status")
        except grpc.RpcError as error:
            assert error.code() == grpc.StatusCode.CANCELLED, error
        for _ in range(100):
            if query(session)[0]["state"] == "CANCELLED":
                break
            time.sleep(.02)
        assert query(session)[0]["state"] == "CANCELLED"
        run(issue())
        try:
            list(invoke(arg, metadata=metadata, timeout=10))
            raise AssertionError("reused preflight ID")
        except grpc.RpcError as error:
            assert error.code() == grpc.StatusCode.FAILED_PRECONDITION, error
    print("PASS HTTP cancellation of live gRPC stream, terminal status and retry")


def conflict_progress(f, auth, folder, data):
    # One existing file blocks the selected directory and every descendant.
    destination = f.root / "blocked"
    destination.mkdir(exist_ok=True)
    obstacle = destination / folder.name
    obstacle.write_bytes(b"keep")
    payload = dict(data, destination=str(destination))
    ref = dict(preflightId=request(f, auth, "open", {"kind": "extract"})[0]["preflightId"])
    with websocket(f.connect, auth, PATH, absolute=True) as ws, closing(f.connect()) as conn:
        ws.command(dict(action="subscribePreflight", version=1, **ref), False)
        last = frame(ws)
        conn.request("POST", "/service/transfer/preflight/extract", json.dumps(payload),
                     {**auth, "Content-Type": "application/json", "Netdisk-Preflight-Id": ref["preflightId"]})
        while True:
            snap = frame(ws)
            assert snap["preflightId"] == ref["preflightId"] and snap["type"] == "preflight"
            assert not {"issues", "issueGroups", "entry", "destination", "token"}.intersection(snap)
            assert folder.name not in json.dumps(snap, ensure_ascii=False)
            assert int(snap["sequence"]) > int(last["sequence"])
            assert int(snap["errors"]) == int(snap["checked"]) >= int(last["checked"]), (snap, last)
            last = snap
            if snap["state"] != "RUNNING":
                assert snap["state"] == "COMPLETED", snap
                break
        response = conn.getresponse()
        result = json.loads(response.read())
        assert response.status == 200 and result["status"] == "BLOCKED"
        assert result["errors"] == last["errors"] == str(1 + len(list(folder.iterdir())))
        assert result["warnings"] == last["warnings"] == "2" and result["issueGroupsComplete"]
        assert len(result["issues"]) == 100 and int(result["omittedIssues"]) == int(last["errors"]) - 98
        assert not ({"issues", "issueGroups"} & request(f, auth, "status", ref)[0].keys())
        assert obstacle.read_bytes() == b"keep"
    print("PASS live cross-batch conflicts, final totals and WSS privacy", data["peerArchive"]["protocol"])


def delegated(f, folder, source, grpc):
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, grpc)
    roots = peer.env["SSL_CERT_FILE"]
    with process([*peer.base, "--allow-archive-links"], home), process(
            [*f.base, "--tls-ca-file", roots, "--allow-archive-links"], f.root):
        auth, remote = f.login(), peer.login()
        for transport in (["http", "grpc"] if grpc else ["http"]):
            port = peer.rpc if transport == "grpc" else int(peer.origin.rsplit(":", 1)[1])
            opened = request(f, auth, "open", {"kind": "extract"})[0]
            ref = dict(preflightId=opened["preflightId"])
            data = dict(destination=str(f.destination), peerArchive=dict(
                protocol=transport, host="127.0.0.1", port=port, username="user", token=remote["Token"],
                method="tar", paths=[str(folder)], preserveLinks=True))
            with closing(f.connect()) as conn:
                conn.request("POST", "/service/transfer/preflight/extract", json.dumps(data),
                             {**auth, "Content-Type": "application/json", "Netdisk-Preflight-Id": ref["preflightId"]})
                start = time.monotonic()
                while True:
                    p = request(f, auth, "status", ref)[0]
                    if int(p["enumerated"]) or int(p["checked"]):
                        break
                    assert p["state"] in ("RESERVED", "RUNNING") and time.monotonic() - start < 12, p
                    time.sleep(.02)
                assert request(f, auth, "cancel", ref)[0]["state"] in ("CANCELLING", "CANCELLED")
                response = conn.getresponse()
                assert response.status != 200 and b'"status":"READY"' not in response.read()
                stopped = request(f, auth, "status", ref)[0]
                assert stopped["state"] == "CANCELLED" and not stopped["remoteUnconfirmed"], stopped
                assert request(peer, remote, "source", source)[-1]["summary"]["status"] == "READY"
            assert not list(f.destination.iterdir())
            print("PASS peer pull progress, cancellation and immediate remote reuse", transport)
            conflict_progress(f, auth, folder, data)


def cli(f, folder, transport, count, signals):
    for direction in ("download", "upload"):
        cmd = f.args(direction, "--archive", "--preflight", "--source", folder, protocol=transport)
        with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.PIPE, stderr=subprocess.PIPE,
                              stdout=subprocess.PIPE, creationflags=getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)) as p:
            p.stdin.write((f.secret + "\n").encode())
            p.stdin.flush()
            first = p.stderr.readline()
            assert json.loads(first)["type"] == "preflight", first[:150]
            if signals:
                time.sleep(.08)
                p.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            out, err = p.communicate(timeout=240)
            assert f.secret.encode() not in first + err + out
            if signals:
                assert p.returncode == 130 and not out, (p.returncode, err[-300:])
            else:
                assert p.returncode == 0 and int(json.loads(out)["files"]) == count, (p.returncode, err[-300:])
            assert not list(f.destination.iterdir())
    print("PASS native", transport, "interrupt" if signals else "count", count)


def stop_active(f, folder, lifecycle, grpc):
    with process([lifecycle.resolve()], f.root) as child:
        child.stdin.write(f"{f.origin.rsplit(':', 1)[1]} {f.rpc if grpc else 0} 1\n")
        child.stdin.flush()
        assert child.stdout.readline().strip() == "ready"
        auth = f.login()
        ref = dict(preflightId=request(f, auth, "open", dict(kind="source"))[0]["preflightId"])
        with closing(f.connect()) as conn:
            conn.request("POST", "/service/file/archive/preflight/source",
                         json.dumps(dict(selection=dict(paths=[str(folder)]), includeManifest=True)),
                         {**auth, "Content-Type": "application/json", "Netdisk-Preflight-Id": ref["preflightId"]})
            for _ in range(100):
                if request(f, auth, "status", ref)[0]["state"] == "RUNNING":
                    break
                time.sleep(.01)
            else:
                raise AssertionError("source did not start")
            child.stdin.write("stop\n")
            child.stdin.flush()
            assert child.wait(timeout=10) == 0
        print("PASS shutdown with a live source and unread response on a single IO thread")


def compat(f, args, small):
    previous = args.p35.resolve()
    for index, (server, cli) in enumerate(((previous, f.cli), (f.cli, previous))):
        home = f.root / ("compat-" + str(index))
        home.mkdir()
        old = Client(home, server, cli, args.grpc)
        with process(old.base, home):
            old.login()
            for transport in (["http", "grpc"] if args.grpc else ["http"]):
                for op in ("upload", "download"):
                    row = report(old, transport, op, "--source", small)
                    assert row["files"] == "1" and row["logicalBytes"] == "377"
            assert not list(old.destination.iterdir())
    print("PASS P35 server and P35 client compatibility")


def suite(f, args):
    with closing(sqlite3.connect(f.root / "users.db")) as db:
        db.execute("INSERT INTO users VALUES(2,'other',?,1)", (f.secret,))
        db.commit()
    small = f.root / "small.bin"
    small.write_bytes(os.urandom(377))
    source = dict(selection=dict(paths=[str(small)], method="tar"))
    folder = f.root / "大目录"
    folder.mkdir()
    count = 100000 if args.large else 10000
    for i in range(count):
        (folder / str(i)).touch()
    with process([*f.base, "--allow-archive-links"], f.root):
        auth = f.login()
        helpers = controls(f, auth, source, args.grpc)
        cancel_scan(f, auth, folder, args.grpc, *helpers)
        if args.grpc:
            grpc_stream(f, auth, folder, *helpers)
        for transport in (["http", "grpc"] if args.grpc else ["http"]):
            if args.signals:
                cli(f, folder, transport, count, True)
            cli(f, folder, transport, count, False)
        restart_id = helpers[0]()["preflightId"]
        helpers[1](dict(preflightId=restart_id), "cancel")
        if args.expiry:
            issue, query, run = helpers
            old = issue()
            completed = issue()
            run(completed)
            time.sleep(31)
            for s in (old, completed):
                query(s, code=404)
                run(s, 404)
            print("PASS reservation and terminal expiry")
    if args.lifecycle:
        stop_active(f, folder, args.lifecycle, args.grpc)
    if args.p35:
        compat(f, args, small)
    if not args.large:
        delegated(f, folder, source, args.grpc)
    with process(f.base, f.root):
        auth = f.login()
        request(f, auth, "status", dict(preflightId=restart_id), 404)
        assert not post(f, auth, "list", {})["tasks"]
        print("PASS no transfer history or files created")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--lifecycle", type=Path)
    parser.add_argument("--p35", type=Path)
    for key in ("grpc", "large", "signals", "expiry"):
        parser.add_argument("--" + key, action="store_true")
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="preflight-sessions-") as tmp:
        suite(Client(Path(tmp), exe, exe, args.grpc), args)
