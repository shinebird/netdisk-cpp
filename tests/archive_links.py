"""Negotiated tar links, extraction boundaries, transfer tasks and receipt durability."""
import argparse
import base64
from contextlib import ExitStack, closing
import hashlib
import io
import json
import os
from pathlib import Path
import secrets
import subprocess
import tarfile
import tempfile
from urllib.parse import quote

from archive_receipts import cli, lookup
from local_tls import issue
from native_archive_upload import ENDPOINT, end, send, sha, wait_for
from native_download import Downloads
from native_files import Files
from native_transfer_tasks import Tasks
from resumable_upload import protocol
from server import process


class Client(Tasks):
    def args(self, op, *args, protocol=None):
        if op in ("stat", "ls", "find"):
            return Files.args(self, op, *args, protocol=protocol)
        if op == "download":
            return Downloads.args(self, op, *args, protocol=protocol)
        return super().args(op, *args, protocol=protocol)

    def output(self, name):
        self.destination = self.root / name
        self.destination.mkdir()
        return self.destination


def fixture(src):
    src.mkdir()
    (src / "bin").mkdir()
    body = src / "clang-链接.exe"
    body.write_bytes(os.urandom(1024 * 1024 + 377))
    (src / "hard").hardlink_to(body)
    (src / "bin" / "clang-cl").symlink_to("../" + body.name)
    (src / "chain").symlink_to("bin/clang-cl")
    (src / "plain").write_bytes(body.read_bytes())
    return body


def verify(dest, body, result):
    out = dest / body.name
    assert out.samefile(dest / "hard") and not out.samefile(dest / "plain")
    assert not out.is_symlink() and not (dest / "hard").is_symlink()
    assert (dest / "bin/clang-cl").readlink() == Path("..") / body.name
    assert (dest / "chain").readlink() == Path("bin/clang-cl")
    assert sha(body) == sha(out) == sha(dest / "chain") == sha(dest / "plain")
    if result:
        assert result["fileCount"] == "2" and int(result["extractedSize"]) == 2 * body.stat().st_size, result
        assert result["links"] == dict(symbolic="2", hard="1", copiedSymbolic="0",
                                        copiedHard="0", copiedBytes="0"), result


def local(f, src, body, transport, full):
    common = ("--archive", "--preserve-links", "--source", src)
    for extra in (("--method", "zip"), ("--method", "7z"), ("--link-fallback", "skip")):
        f.call("upload", *common, *extra, error=True, protocol=transport)
    f.call("download", *common, "--link-fallback", "copy", error=True, protocol=transport)
    f.call("upload", "--archive", "--link-fallback", "copy", "--source", src, error=True, protocol=transport)
    reject = f.output("reject-" + transport)
    f.call("upload", "--archive", "--preserve-links", "--source", src / "chain", error=True, protocol=transport)
    invalid = f.root / ("invalid-" + transport)
    invalid.mkdir()
    (invalid / "abs").symlink_to(body)
    (invalid / "cycle").symlink_to("cycle")
    (invalid / "dir").symlink_to("../" + src.name, target_is_directory=True)
    (invalid / "missing").symlink_to("missing-target")
    for path in invalid.iterdir():
        f.call("upload", "--archive", "--preserve-links", "--source", path,
               "--source", body, error=True, protocol=transport)
    assert not list(reject.iterdir())
    methods = ["tar", None]
    if full:
        methods += ["gzip", "bzip2", "xz", "lz4", "lzma", "lzip", "lzop", "compress"]
    for m in methods:
        dest = f.output(f"up-{transport}-{m}")
        flags = ("--method", m) if m else ("--link-fallback", "copy")
        item, = f.call("upload", *common, *flags, protocol=transport)
        verify(dest / src.name, body, item)
        if m == 'tar':
            assert lookup(f, f.login(), item["receiptId"])["links"] == item["links"]
        print("PASS upload", transport, m or "default")
    dest = f.output("download-" + transport)
    row, = f.call("download", *common, "--method", "tar", protocol=transport)
    saved = Path(row["path"])
    assert sha(saved) == row["sha256"] and saved.stat().st_size < 3 * body.stat().st_size
    with tarfile.open(saved) as tar:
        assert sum(e.islnk() for e in tar) == 1 and sum(e.issym() for e in tar) == 2
        assert sum(e.size for e in tar) == 2 * body.stat().st_size
    row, = f.call("download", *common, "--extract", protocol=transport)
    verify(dest / src.name, body, row)
    dest = f.output("top-" + transport)
    args = ["--archive", "--preserve-links", "--method", "tar"]
    for path in (src / "chain", src / "bin/clang-cl", body, src / "hard"):
        args.extend(["--source", path])
    row, = f.call("upload", *args, protocol=transport)
    assert (dest / "chain").readlink() == Path("clang-cl")
    assert (dest / "clang-cl").readlink() == Path(body.name)
    assert (dest / "chain").samefile(dest / "hard")
    detail, = f.call("stat", "--path", dest / "chain", "--inspect-links", protocol=transport)
    assert detail["linkInfo"]["target"] == "clang-cl"
    assert f.call("stat", "--path", dest / "hard", "--same-file-as", dest / body.name,
                  protocol=transport)[0]["sameFile"]
    print("PASS standard tar, extracted download, rebase and identity", transport)
    return row["receiptId"], row["links"]


def payload(links):
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for name, target, hard in links:
            member = tarfile.TarInfo(name)
            member.type = tarfile.LNKTYPE if hard else tarfile.SYMTYPE
            member.linkname = target
            tar.addfile(member)
        member = tarfile.TarInfo("body")
        member.size = 4
        tar.addfile(member, io.BytesIO(b"data"))
    return data.getvalue() + bytes(377)


def upload_headers(auth, dest, opt=True):
    encoded = base64.b64encode(quote(str(dest), safe="").encode()).decode()
    headers = {**auth, "Content-Type": "application/octet-stream", "Transfer-Encoding": "chunked",
               "Netdisk-Archive-Method": "tar", "Trailer": "Content-Digest"}
    if opt:
        headers.update({"Netdisk-Archive-Linked-Directory": encoded, "Netdisk-Archive-Links": "1",
                        "Netdisk-Archive-Link-Fallback": "copy"})
    else:
        headers["Netdisk-Archive-Directory"] = encoded
    return headers


def disabled(f, auth, grpc):
    with closing(f.connect()) as conn:
        conn.request("POST", ENDPOINT, headers=upload_headers(auth, f.destination))
        res = conn.getresponse()
        assert res.status == 403, (res.status, res.read())
    if grpc:
        import grpc as rpc
        linked = dict(directory=str(f.destination), options=dict(preserve=True, fallback=1))
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
            cap = call("GetCapabilities", {}).archive_links
            assert cap.create_archive and not cap.extract_archive
            call("UploadArchive", [dict(header=dict(method="tar", linked=linked))], rpc.StatusCode.PERMISSION_DENIED)
    print("PASS restore disabled even for explicitly encoded requests")


def contract(f, grpc):
    auth = f.login()

    def post(dest, links, wrong=False, opt=True):
        data = payload(links)
        with closing(f.connect()) as conn:
            conn.request("POST", ENDPOINT, headers=upload_headers(auth, dest, opt))
            send(conn, data)
            return end(conn, bytes(32) if wrong else hashlib.sha256(data).digest())

    good = [("a", "h", False), ("h", "body", True)]
    # Ignore the POST reply, then query through the other protocol when available.
    lost = f.output("lost-response")
    key = secrets.token_hex(16)
    headers = upload_headers(auth, lost)
    headers["Netdisk-Archive-Receipt-Id"] = key
    data = payload(good)
    digest = hashlib.sha256(data).digest()
    with closing(f.connect()) as conn:
        conn.request("POST", ENDPOINT, headers=headers)
        send(conn, data)
        conn.send(b"0\r\nContent-Digest: sha-256=:" + base64.b64encode(digest) + b":\r\n\r\n")
        wait_for(lambda: lookup(f, auth, key)["state"] == "COMMITTED")
    receipt = cli(f, key, grpc)
    assert receipt == lookup(f, auth, key)
    assert receipt["sha256"] == digest.hex() and receipt["links"]["symbolic"] == "1"
    assert (lost / "a").samefile(lost / "h") and (lost / "h").samefile(lost / "body")
    with closing(f.connect()) as conn:
        conn.request("POST", ENDPOINT, headers=headers)
        assert conn.getresponse().status == 409
    print("PASS lost response, link receipt query and duplicate receipt ID")
    dest = f.output("wire")
    for links in [[("a", name, False)] for name in ("../outside", "/body", "C:/body", "missing", "a", "x/../body")] + [
        [("b", "a", False), ("a", "b", False)], [("a", "b", True), ("b", "body", True)],
        [("body", "body", True)], [("a", "body", False), ("a/child", "body", True)],
        [(str(n), str(n + 1) if n < 32 else "body", False) for n in range(33)]]:
        status, details = post(dest, links)
        assert status in (400, 409, 403), (links, status, details)
        assert not any(not p.is_dir() for p in dest.rglob("*"))
    # Files already on disk cannot supply a missing target or be followed during extraction.
    dest = f.output("existing")
    (dest / "external").write_bytes(b"original")
    assert post(dest, [("a", "external", False)])[0] == 400
    assert not (dest / "body").exists()
    (dest / "a").symlink_to("external")
    assert post(dest, good)[0] in (403, 409)
    assert (dest / "a").is_symlink() and (dest / "external").read_bytes() == b"original"
    assert not (dest / "body").exists()
    dest = f.output("forward")
    assert post(dest, good, wrong=True)[0] == 422
    assert post(dest, good, opt=False)[0] == 400
    assert not list(dest.iterdir())
    status, data = post(dest, good)
    assert status == 200 and json.loads(data)["links"]["hard"] == "1", (status, data)
    assert (dest / "a").is_symlink() and (dest / "a").samefile(dest / "body")
    if grpc:
        import grpc as rpc
        dest = f.output("grpc-wire")
        linked = dict(directory=str(dest), options=dict(preserve=True, fallback=1))
        header = dict(header=dict(method="tar", linked=linked))
        data = payload(good)
        chunk = dict(chunk=dict(data=data))
        commit = dict(commit=dict(archive_size=len(data), sha256=hashlib.sha256(data).digest()))
        with protocol(f.root)(f.rpc, Path(f.env["SSL_CERT_FILE"]), auth["Token"]) as call:
            assert call("GetCapabilities", {}).archive_links.extract_archive
            both = dict(header=dict(directory=str(dest), method="tar", linked=linked))
            call("UploadArchive", [both], rpc.StatusCode.INVALID_ARGUMENT)
            call("UploadArchive", [header, chunk], rpc.StatusCode.INVALID_ARGUMENT)
            assert not list(dest.iterdir())
            receipt = call("UploadArchive", [header, chunk, commit])
            assert receipt.links.hard == receipt.links.symbolic == 1
            assert (dest / "a").is_symlink() and (dest / "a").samefile(dest / "body")
    print("PASS link graph validation, no publication before commit, forward targets, short tail")


def run(f, args):
    src = f.root / "工具集"
    body = fixture(src)
    transports = ("http", "grpc") if args.grpc else ("http",)
    with process(f.base, f.root):
        disabled(f, f.login(), args.grpc)
        for p in transports:
            f.call("upload", "--archive", "--source", src, "--preserve-links", error=True, protocol=p)
        assert not list(f.destination.iterdir())
    home = f.root / "peer"
    home.mkdir()
    peer = Tasks(home, f.cli, f.cli, args.grpc)
    roots = f.root / "roots.pem"
    cert, key = issue(home, "peer")
    peer.base[peer.base.index("--tls-cert-chain") + 1] = cert
    peer.base[peer.base.index("--tls-private-key") + 1] = key
    roots.write_bytes(Path(f.env["SSL_CERT_FILE"]).read_bytes() + b"\n" + cert.read_bytes())
    cmd = [*f.base, "--tls-ca-file", roots, "--allow-archive-links",
           "--task-history", "sqlite", "--archive-receipts", "sqlite"]
    tasks, receipts = [], []
    with ExitStack() as stack:
        stack.enter_context(process([*peer.base, "--allow-archive-links"], home))
        stack.enter_context(process(cmd, f.root))
        f.login()
        for p in transports:
            receipts.append(local(f, src, body, p, args.all_methods))
        contract(f, args.grpc)
        for control in transports:
            for data in transports:
                for op in ("upload", "extract"):
                    dest = f.root / (op + control + data)
                    flags = ["--peer-grpc-port", str(peer.rpc)] if data == "grpc" else (
                        ["--https-mode", "verified"] if op == "upload" else [])
                    item, = f.invoke(op, "--peer", peer.origin, "--peer-username", "user", "--tls-ca-file", roots,
                                     "--directory", dest, "--relative-to", f.root, "--source", src,
                                     "--method", "tar", "--preserve-links", "--link-fallback", "copy",
                                     "--peer-protocol", data, *flags, "--wait", lines=(peer.secret,), protocol=control)
                    assert item["state"] == "SUCCEEDED", item
                    receipt = item["archivePull"]["receipt"] if op == "extract" else (
                        item["archiveReceipt"] if data == "grpc" else item["verifiedHttpsUpload"]["receipt"])
                    verify(dest / src.name, body, receipt)
                    tasks.append(item)
                    print("PASS peer", op, control, data)
        if args.browser:
            script = Path(__file__).parents[1] / "frontend/tests/archive-tree-tasks.mjs"
            subprocess.run(["node", script, f.origin, peer.origin[8:], f.root, src, body, src / "hard", f.root, "links"],
                           env=dict(f.env, NETDISK_TEST_PASSWORD=f.secret, NETDISK_PEER_PASSWORD=peer.secret),
                           timeout=90, check=True)
            with tarfile.open(f.root / "browser.tar") as tar:
                assert sum(e.islnk() for e in tar) == 1 and sum(e.issym() for e in tar) == 2
                assert sum(e.size for e in tar) == 2 * body.stat().st_size
            for op in ("upload", "extract"):
                verify(f.root / ("web-" + op) / src.name, body, None)
    with process(cmd, f.root):
        f.login()
        for key, stats in receipts:
            assert cli(f, key, args.grpc)["links"] == stats
        for item in tasks:
            row, = f.invoke("status", "--task", item["taskId"], protocol=transports[-1])
            for k in ("archiveReceipt", "verifiedHttpsUpload", "archivePull"):
                assert row.get(k) == item.get(k)
        print("PASS persistent link receipts")
    if args.previous:
        old = f.root / "old"
        old.mkdir()
        before = Client(old, args.previous.resolve(), f.cli, args.grpc)
        with process(before.base, old):
            before.login()
            for p in transports:
                assert "linkInfo" not in before.call("stat", "--path", body, protocol=p)[0]
                for op in ("ls", "stat", "find"):
                    extra = ["--name", "clang"] if op == "find" else []
                    error = before.call(op, "--path", src, "--inspect-links", *extra, error=True, protocol=p)
                    assert "does not support link inspection" in error, error
                for op in ("upload", "download"):
                    before.call(op, "--archive", "--preserve-links", "--source", src, error=True, protocol=p)
            assert not list(before.destination.iterdir())
            print("PASS old peer refuses links before transfer")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--browser", action="store_true")
    parser.add_argument("--all-methods", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory(prefix="links-") as root:
        run(Client(Path(root), exe, exe, args.grpc), args)
