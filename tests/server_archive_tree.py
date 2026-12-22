"""Relative archive uploads and peer pulls, including mixed control and data protocols."""
import argparse
from contextlib import ExitStack
from http.client import HTTPSConnection
import json
import os
from pathlib import Path
import secrets
import ssl
import subprocess
import tempfile

from archive_tree import selection
from local_tls import issue
from native_archive_download import MIB, sha
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import HOST, process, request
from server_archive_grpc import post
from server_archive_https import login


def files(base):
    paths = [base / name / "同名;1.txt" for name in ("甲", "乙")]
    for path, size in zip(paths, [MIB + 377, 377]):
        path.parent.mkdir(parents=True)
        path.write_bytes(os.urandom(size))
    (paths[0].parent / "未选择").touch()
    empty = base / "目录" / "空"
    empty.mkdir(parents=True)
    return [*paths, empty]


def verify(dest, base, paths, receipt=None):
    relative = [p.relative_to(base) for p in paths]
    assert {p.relative_to(dest) for p in dest.rglob("*") if p.is_file()} == set(relative[:2])
    for source in paths[:2]:
        assert sha(source) == sha(dest / source.relative_to(base))
    assert (dest / relative[-1]).is_dir()
    if receipt:
        assert receipt["fileCount"] == "2" and receipt["directoryCount"] == "1", receipt
        assert int(receipt["extractedSize"]) == MIB + 754
        assert len(bytes.fromhex(receipt["sha256"])) == 32


def sources(paths):
    return [arg for path in [*paths, paths[0]] for arg in ("--source", path)]


def local(f, transports, base, paths):
    for transport in transports:
        f.destination = f.root / ("uploaded-" + transport)
        f.destination.mkdir()
        f.call("upload", "--source", paths[0], "--relative-to", base, error=True, protocol=transport)
        args = ("upload", "--archive", "--method", "tar", "--relative-to", base)
        for invalid in ([paths[0], paths[0].parent], [base], [f.root / "users.db"],
                        [paths[0].parent / ".." / paths[0].relative_to(base)]):
            f.call(*args, *sources(invalid), error=True, protocol=transport)
        assert not list(f.destination.iterdir())
        # The CLI resolves both relative arguments in its own working directory.
        result, = f.call("upload", "--archive", "--method", "tar", "--relative-to", base.name,
                         *sources([p.relative_to(f.root) for p in paths]), protocol=transport)
        verify(f.destination, base, paths, result)
        f.call(*args, *sources(paths), error=True, protocol=transport)
        verify(f.destination, base, paths)
        print("PASS native upload, same names, duplicate, overlap, containment, conflict", transport)


def invalid(f, peer, auth, base, paths, grpc, cert):
    status, data = request(f.connect, auth["Token"])
    expected = {"version": 1, "maxSelections": 10000, "maxRequestBytes": MIB}
    assert status == 200 and json.loads(data)["backgroundArchiveTree"] == expected
    target = dict(host=HOST, port=int(peer.origin.rsplit(":", 1)[1]))
    ctx = ssl.create_default_context(cafile=str(cert))
    token = login(lambda: HTTPSConnection(HOST, target["port"], context=ctx, timeout=8), peer.secret)
    user = dict(username="user", token=token)
    fields = dict(taskId=secrets.token_hex(16), destination=str(f.root / "invalid"))
    tree = selection(base, *paths)["tree"]
    push = dict(fields, **user, verifiedHttpsTarget=target, method="tar", level=0)
    pull = dict(**user, **target, protocol="http", method="tar")
    for change in [dict(paths=[], tree=tree), dict(tree=dict(tree, basePath="")),
                   dict(tree=dict(tree, extra=True)), dict(tree=dict(tree, paths=["x"] * 10001)),
                   dict(tree=dict(tree, paths=[])), dict(tree=dict(tree, paths=["a\nb"]))]:
        post(f, auth, dict(push, **change), 400)
        post(f, auth, dict(fields, peerArchive=dict(pull, **change)), 400, "extract")
    for java in [False, True]:
        post(f, auth, dict(fields, **user, tree=tree, host=peer.origin[8:], method="tar",
                           level=0, javaCompatible=java), 400)
    post(f, auth, dict(fields, source=str(paths[0]), tree=tree), 400, "extract")
    if grpc:
        import grpc
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
            cap = call("GetCapabilities", {}).background_archive_tree
            assert (cap.version, cap.max_selections, cap.max_request_bytes) == (1, 10000, MIB)
            header = dict(task_id=bytes.fromhex(fields["taskId"]), destination=fields["destination"])
            mixed = dict(**user, tree=dict(base_path=str(base), paths=tree["paths"]), method="tar",
                         paths=tree["paths"])
            call("StartBatchUpload", dict(header, **mixed, verified_https_target=target),
                 grpc.StatusCode.INVALID_ARGUMENT)
            call("StartDownloadAndExtract", dict(header, peer_archive=dict(mixed, protocol=1, **target)),
                 grpc.StatusCode.INVALID_ARGUMENT)
    assert not f.invoke("list")
    print("PASS capabilities, exclusive selections, limits, legacy and direct source rejection")


def task(f, peer, roots, op, dest, base, paths, control, data, code=0):
    flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
        ["--https-mode", "verified"] if op == "upload" else [])
    return f.invoke(op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                    "--directory", dest, "--relative-to", base, *sources(paths), "--method", "tar",
                    "--peer-protocol", data, *flags, "--wait", lines=(peer.secret,), protocol=control, code=code)


def run(f, args):
    home = f.root / "peer"
    home.mkdir()
    peer = Tasks(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    base = f.root / "资料"
    paths = files(base)
    transports = ["http", "grpc"] if args.grpc else ["http"]
    with ExitStack() as stack:
        stack.enter_context(process(peer.base, home))
        stack.enter_context(process([*f.base, "--tls-ca-file", roots], f.root))
        auth = f.login()
        invalid(f, peer, auth, base, paths, args.grpc, cert)
        for mode in ["legacy", "java"]:
            f.invoke("upload", "--source", paths[0], "--relative-to", base, "--peer", peer.origin,
                     "--peer-username", "user", "--https-mode", mode, "--directory", f.destination,
                     lines=(peer.secret,), code=1)
        f.invoke("extract", "--source", paths[0], "--relative-to", base,
                 "--directory", f.destination, code=1)
        assert not f.invoke("list")
        local(f, transports, base, paths)
        for control in transports:
            for data in transports:
                for op in ["upload", "extract"]:
                    dest = f.root / (op + control + data)
                    item, = task(f, peer, roots, op, dest, base, paths, control, data)
                    assert item["state"] == "SUCCEEDED", item
                    receipt = item["archivePull"]["receipt"] if op == "extract" else (
                        item["archiveReceipt"] if data == "grpc" else item["verifiedHttpsUpload"]["receipt"])
                    verify(dest, base, paths, receipt)
                    assert f.invoke("status", "--task", item["taskId"], protocol=transports[-1]) == [item]
                    print("PASS", op, control, data)
        if args.browser:
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(["node", script, f.origin, peer.origin[8:], base, *paths, f.root],
                           env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                           timeout=80, check=True)
            for op in ["upload", "extract"]:
                verify(f.root / ("web-" + op), base, paths)
        if args.previous:
            prior = f.root / "previous"
            prior.mkdir()
            old = Tasks(prior, args.previous.resolve(), f.cli, args.grpc)
            roots = prior / "roots.pem"
            roots.write_bytes(cert.read_bytes() + b"\n" + Path(old.env["SSL_CERT_FILE"]).read_bytes())
            stack.enter_context(process(old.base, prior))
            old.login()
            for control in transports:
                for op in ["upload", "extract"]:
                    dest = prior / (control + op)
                    assert not task(old, peer, roots, op, dest, base, paths, control, "http", 1)
                    assert not dest.exists()
            assert not old.invoke("list")
            older_base = old.root / "资料"
            local(old, transports, older_base, files(older_base))
            print("PASS old controller rejected before task submission, ordinary receiver compatible")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="tree-tasks-") as root:
        run(Tasks(Path(root), exe, exe, args.grpc), args)
