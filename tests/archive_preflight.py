"""Read-only archive inspection over TLS. All files and accounts are disposable."""
import argparse
import json
from contextlib import closing
import os
from pathlib import Path
import subprocess
import tempfile

from archive_links import Client, fixture, issue, process
from native_files import file_service


def request(f, auth, endpoint, data, expected=200):
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/file/archive/preflight/" + endpoint,
                     json.dumps(data).encode(), {**auth, "Content-Type": "application/json"})
        response = conn.getresponse()
        body = response.read()
        assert response.status == expected, (response.status, body[:200])
        if expected == 200:
            return [json.loads(line) for line in body.splitlines()]


def report(f, protocol, op, *args, code=0):
    cmd = f.args(op, "--archive", "--preflight", *args, protocol=protocol)
    p = subprocess.run(cmd, input=f.secret + "\n", text=True, encoding="utf-8",
                       env=f.env, cwd=f.root, capture_output=True, timeout=60)
    assert f.secret not in p.stdout + p.stderr
    assert p.returncode == code and p.stdout, (op, p.returncode, p.stderr[-800:], p.stdout[:450])
    return json.loads(p.stdout)


def conflicts(f, auth, grpc_enabled):
    root = f.root / "父目录"
    root.mkdir()
    (root / "障碍").touch()
    (root / "dir").mkdir()
    (root / "alias").symlink_to("障碍")
    names = ["障碍/子项", "dir", "alias", "障碍", "障碍/" + "甲" * 90]
    entries = [dict(name=name, kind="REGULAR", target="", size="1") for name in names]
    options = dict(directory=str(root), method="tar", codec="", links="off", confirmed=True)
    result, = request(f, auth, "destination", dict(**options, entries=entries))
    assert result["issueGroupsComplete"] and result["status"] == "BLOCKED", result
    assert (result["errors"], result["warnings"], result["omittedIssues"], result["omittedPaths"]) == ("4", "1", "0", "1")
    assert [(g["code"], g["count"]) for g in result["issueGroups"]] == [
        ("DESTINATION_TYPE_CONFLICT", "4"), ("DESTINATION_EXISTS", "1")]
    issues = result["issues"]
    assert all(i["origin"] == "DESTINATION" for i in issues)
    assert issues[0]["conflictSegment"] == 0 and issues[0]["expected"] == "DIRECTORY"
    assert [i["actual"] for i in issues] == ["REGULAR", "DIRECTORY", "SYMBOLIC_LINK", "REGULAR", "REGULAR"]
    assert issues[4]["entryOmitted"] and not issues[4]["entry"] and "conflictSegment" not in issues[4]
    assert root.name not in json.dumps(result, ensure_ascii=False)
    if grpc_enabled:
        import grpc
        from google.protobuf import message_factory
        method = file_service(f).methods_by_name["PreflightArchiveDestination"]
        message = message_factory.GetMessageClass(method.input_type)
        response = message_factory.GetMessageClass(method.output_type)
        credentials = grpc.ssl_channel_credentials(Path(f.env["SSL_CERT_FILE"]).read_bytes())
        metadata = (("authorization", "Bearer " + auth["Token"]),)
        with grpc.secure_channel(f"127.0.0.1:{f.rpc}", credentials) as channel:
            call = channel.unary_unary("/" + method.containing_service.full_name + "/" + method.name,
                                       request_serializer=message.SerializeToString,
                                       response_deserializer=response.FromString)
            row = call(message(**options, entries=[dict(e, size=1) for e in entries]), metadata=metadata, timeout=15)
            assert row.issue_groups_complete and row.omitted_paths == 1 and row.omitted_issues == 0
            assert [(g.code, str(g.count), str(g.retained)) for g in row.issue_groups] == [
                (g["code"], g["count"], g["retained"]) for g in result["issueGroups"]]
            for i, j in zip(row.issues, issues, strict=True):
                assert i.entry == j["entry"] and i.origin == j["origin"] and i.entry_omitted == j["entryOmitted"]
                assert i.expected == j["expected"] and i.actual == j["actual"]
                assert (i.conflict_segment if i.HasField("conflict_segment") else None) == j.get("conflictSegment")
    print("PASS conflict context, parent segment zero, symlink, type conflict, long path and confirmed file")


def rpc(f, auth, many, https):
    import grpc
    from google.protobuf import message_factory
    service = file_service(f)
    method = service.methods_by_name["PreflightArchiveSource"]
    message = message_factory.GetMessageClass(method.input_type)
    response = message_factory.GetMessageClass(method.output_type)
    credentials = grpc.ssl_channel_credentials(Path(f.env["SSL_CERT_FILE"]).read_bytes())
    metadata = (("authorization", "Bearer " + auth["Token"]),)
    with grpc.secure_channel(f"127.0.0.1:{f.rpc}", credentials) as channel:
        call = channel.unary_stream("/" + service.full_name + "/PreflightArchiveSource",
                                    request_serializer=message.SerializeToString,
                                    response_deserializer=response.FromString)
        req = message(selection=dict(paths=[str(many)]), include_manifest=True)
        try:
            list(call(req, timeout=12))
            raise AssertionError("anonymous preflight")
        except grpc.RpcError as e:
            assert e.code() == grpc.StatusCode.UNAUTHENTICATED, e
        rows = list(call(req, metadata=metadata, timeout=20))
        assert rows[-1].summary.status == https[-1]["summary"]["status"]
        assert rows[-1].summary.files == 521 and len(rows) == len(https)
        assert sorted(e.name for r in rows for e in r.entries) == sorted(
            e["name"] for row in https[:-1] for e in row["entries"])
        assert all(r.ByteSize() <= 262144 and len(r.entries) <= 256 for r in rows)
        abandoned = call(req, metadata=metadata, timeout=20)
        next(abandoned)
        abandoned.cancel()
    print("PASS anonymous RPC rejection, HTTP/gRPC manifest parity and cancellation")


def check(f, args):
    transports = ("http", "grpc") if args.grpc else ("http",)
    source = f.root / "工具集"
    body = fixture(source)
    common = ("--method", "tar", "--preserve-links", "--source", source)
    home = f.root / "peer"
    home.mkdir()
    peer = Client(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    cmd = [*f.base, "--tls-ca-file", roots, "--allow-archive-links"]
    with process(cmd, f.root), process([*peer.base, "--allow-archive-links"], home):
        auth = f.login()
        peer.env["SSL_CERT_FILE"] = str(cert)
        data = dict(selection=dict(paths=[str(source)], method="tar", preserveLinks=True))
        request(f, {}, "source", data, 401)
        request(f, {}, "destination", {}, 401)
        rows = request(f, auth, "source", data)
        assert all("entries" not in row for row in rows)
        summary = rows[-1]["summary"]
        assert summary["status"] == "READY" and summary["sourceChecked"], summary
        assert not summary["destinationChecked"] and str(f.root) not in json.dumps(rows)
        assert summary["files"] == "2" and summary["symbolicLinks"] == "2" and summary["hardLinks"] == "1"
        assert int(summary["payloadBytes"]) == 2 * body.stat().st_size
        assert int(summary["logicalBytes"]) == 3 * body.stat().st_size
        assert int(summary["savedBytes"]) == body.stat().st_size
        print("PASS source summary, linked files, sizes, no manifest by default")
        many = f.root / "many"
        many.mkdir()
        for i in range(521):
            (many / str(i)).touch()
        rows = request(f, auth, "source", dict(selection=dict(paths=[str(many)]), includeManifest=True))
        if args.grpc:
            rpc(f, auth, many, rows)
        counts = [len(row["entries"]) for row in rows[:-1]]
        assert len(counts) >= 3 and max(counts) <= 256 and rows[-1]["summary"]["files"] == "521", counts
        dest = dict(directory=str(f.destination), method="tar", codec="", confirmed=False, links="off")
        entry = dict(name="../outside", kind="REGULAR", target="", size="1")
        request(f, auth, "destination", dict(**dest, entries=[entry]), 400)
        request(f, auth, "destination", dict(**dest, entries=[dict(entry, name="x")] * 257), 400)
        print("PASS bounded manifests and path rejection")
        conflicts(f, auth, args.grpc)
        bad = f.root / "loop"
        bad.symlink_to("loop")
        for sources, code in (((bad,), "LINK_CYCLE"), ((source / "chain",), "LINK_TARGET_NOT_SELECTED"),
                              ((source, body), "OVERLAPPING_SELECTION")):
            item = request(f, auth, "source", dict(selection=dict(
                paths=list(map(str, sources)), method="tar", preserveLinks=True)))[-1]["summary"]
            assert item["issues"][0]["origin"] == "SOURCE" and item["issueGroupsComplete"]
            assert item["status"] == "BLOCKED" and item["issues"][0]["code"] == code, item
        duplicate = request(f, auth, "source", dict(selection=dict(paths=[str(body), str(body)])))[-1]["summary"]
        assert duplicate["files"] == "1" and duplicate["status"] == "WARNING", duplicate
        ordinary = request(f, auth, "source", dict(selection=dict(paths=[str(source)])))[-1]["summary"]
        assert ordinary["files"] == "3" and ordinary["skipped"] == "2", ordinary
        assert int(ordinary["potentialSavedBytes"]) == body.stat().st_size, ordinary
        print("PASS link cycles, missing targets, overlapping selections, default layout and potential savings")
        for transport in transports:
            for op, extra in (("upload", ()), ("download", ("--extract",)), ("download", ())):
                result = report(f, transport, op, *common, *extra)
                assert result["status"] == "WARNING" and result["destinationChecked"], result
                assert result["payloadBytes"] == summary["payloadBytes"]
            assert not list(f.destination.iterdir()) and not f.state.exists()
            print("PASS", transport, "native upload/download/save with no output")
            bad = report(f, transport, "upload", "--preserve-links", "--source", source / "chain", code=1)
            assert bad["status"] == "BLOCKED", bad
            result = report(f, transport, "upload", "--source", many)
            assert result["files"] == "521", result
            target = f.destination / many.name
            target.mkdir()
            for i in range(110):
                (target / str(i)).write_bytes(b"keep")
            conflict = report(f, transport, "download", "--source", many, "--extract", code=1)
            assert conflict["errors"] == "110" and conflict["truncated"] and len(conflict["issues"]) == 100, conflict
            assert conflict["omittedIssues"] == "11" and conflict["issueGroupsComplete"]
            assert {g["code"]: (g["count"], g["retained"]) for g in conflict["issueGroups"]} == {
                "WRITE_ACCESS_UNVERIFIED": ("1", "1"), "DESTINATION_EXISTS": ("110", "99")}
            skipped = report(f, transport, "upload", "--source", many, "--on-conflict", "skip")
            assert skipped["estimatedSkippedFiles"] == "110" and skipped["estimatedSkippedBytes"] == "0"
            assert skipped["estimatedWriteBytes"] == "0" and skipped["truncated"]
            assert any(g["code"] == "DESTINATION_WILL_SKIP" and g["count"] == "110"
                       for g in skipped["issueGroups"])
            confirmed = report(f, transport, "upload", "--source", many, "--confirmed")
            assert confirmed["issueGroupsComplete"] and confirmed["warnings"] == "111"
            (target / "520").mkdir()
            blocked = report(f, transport, "upload", "--source", many, "--confirmed", code=1)
            assert blocked["errors"] == "1" and blocked["omittedIssues"] == "12"
            assert any(i["severity"] == "ERROR" and i["entry"] == "many/520" and
                       i["conflictSegment"] == 1 for i in blocked["issues"])
            (target / "520").rmdir()
            assert confirmed["status"] == "WARNING" and int(confirmed["warnings"]) >= 110, confirmed
            assert all(item.read_bytes() == b"keep" for item in target.iterdir())
            f.output("next-" + transport)
            print("PASS", transport, "multi-batch checks, conflict cap and confirmed without overwrite")
        for control in transports:
            for data in transports:
                for op in ("upload", "extract"):
                    output = f.root / ("preflight-" + op)
                    flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
                        ["--https-mode", "verified"] if op == "upload" else [])
                    row, = f.invoke(op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                                    "--directory", output, "--relative-to", f.root, *common,
                                    "--peer-protocol", data, *flags, "--preflight", lines=(peer.secret,), protocol=control)
                    assert row["status"] == "WARNING" and row["hardLinks"] == "1" and not output.exists(), row
                    print("PASS peer", control, data, op)
        for transport in transports:
            partial, = f.invoke("extract", "--directory", f.destination, "--source",
                                "https://127.0.0.1:1/secret?test=marker", "--preflight",
                                code=2, protocol=transport)
            assert partial["status"] == "INCOMPLETE" and "marker" not in json.dumps(partial), partial
            partial, = f.invoke("upload", "--directory", f.destination, "--source", body,
                                "--peer", "https://127.0.0.1:1", "--peer-username", "user", "--https-mode",
                                "java", "--preflight", lines=("unused",), code=2, protocol=transport)
            assert partial["status"] == "INCOMPLETE" and partial["sourceChecked"], partial
        print("PASS limited Java and direct URL preflight without target login or download")
        assert not f.invoke("list") and not peer.invoke("list")
        if args.browser:
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(["node", script, f.origin, peer.origin[8:], f.root, source, body, source / "hard",
                            f.root, "preflight"], env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret,
                            NETDISK_PEER_PASSWORD=peer.secret), timeout=90, check=True)
            assert not f.invoke("list") and not peer.invoke("list")
        print("PASS no tasks created")
        if args.llvm_bin:
            llvm = args.llvm_bin.resolve()
            clang = llvm / "clang.exe"
            aliases = [llvm / name for name in ("clang-cl.exe", "clang-cpp.exe", "clang-dxc.exe", "clang++.exe")]
            assert all(alias.is_symlink() and alias.samefile(clang) for alias in aliases)
            selected = ["--method", "tar", "--preserve-links", "--link-fallback", "copy"]
            for path in [clang, *aliases]:
                selected.extend(["--source", path])
            for transport in transports:
                row = report(f, transport, "upload", *selected)
                assert row["symbolicLinks"] == "4" and row["files"] == "1", row
                assert int(row["payloadBytes"]) == clang.stat().st_size, row
                assert int(row["fallbackBytes"]) == 4 * clang.stat().st_size, row
                assert not list(f.destination.iterdir())
            print("PASS LLVM file and four symbolic aliases")
        for transport in transports:
            dest = f.output("published-" + transport)
            predicted = report(f, transport, "upload", *common)
            row, = f.call("upload", "--archive", *common, protocol=transport)
            assert row["extractedSize"] == predicted["payloadBytes"] and row["fileCount"] == predicted["files"]
            assert row["links"]["hard"] == predicted["hardLinks"]
            assert (dest / source.name / "hard").samefile(dest / source.name / body.name)
            assert (dest / source.name / "chain").read_bytes() == body.read_bytes()
        print("PASS compare predicted metadata with actual upload and extraction")
    with process(f.base, f.root):
        f.login()
        for transport in transports:
            result = report(f, transport, "upload", *common, code=1)
            assert any(i["code"] == "UNSUPPORTED_LINK_RESTORE" for i in result["issues"]), result
    print("PASS receiver policy rechecked")
    if args.p36:
        old_root = f.root / "old36"
        old_root.mkdir()
        old = Client(old_root, args.p36.resolve(), f.cli, args.grpc)
        with process(old.base, old_root):
            old.login()
            target = old.destination / many.name
            target.mkdir()
            for i in range(521):
                (target / str(i)).touch()
            for transport in transports:
                row = report(old, transport, "upload", "--source", many, code=1)
                assert not row["issueGroupsComplete"] and row["errors"] == "521"
                assert row["omittedIssues"] == "422" and len(row["issues"]) == 100
                assert all(g["origin"] == "UNKNOWN" for g in row["issueGroups"])
                assert sum(int(g["count"]) for g in row["issueGroups"]) < 522
        reverse = f.root / "new37"
        reverse.mkdir()
        current = Client(reverse, f.cli, args.p36.resolve(), args.grpc)
        with process(current.base, reverse):
            current.login()
            target = current.destination / many.name
            target.mkdir()
            (target / "0").touch()
            for transport in transports:
                row = report(current, transport, "upload", "--source", many, code=1)
                assert row["status"] == "BLOCKED" and row["errors"] == "1"
                assert any(i["code"] == "DESTINATION_EXISTS" for i in row["issues"])
        print("PASS P36 truncated categories remain partial, totals preserved and old client reads new report")
    if args.previous:
        old_root = f.root / "old"
        old_root.mkdir()
        old = Client(old_root, args.previous.resolve(), f.cli, args.grpc)
        with process(old.base, old_root):
            old.login()
            for transport in transports:
                for op in ("upload", "download"):
                    row = report(old, transport, op, "--source", body, code=2)
                    assert row["status"] == "INCOMPLETE", row
                    assert not list(old.destination.iterdir())
        print("PASS older peer without preflight does not start a transfer")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--p36", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--llvm-bin", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="preflight-") as tmp:
        check(Client(Path(tmp), exe, exe, args.grpc), args)
