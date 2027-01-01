"""Native and web archive extraction on isolated HTTP, HTTPS and gRPC endpoints."""
import argparse
import base64
from contextlib import closing, contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import shutil
import signal
import ssl
import subprocess
import tarfile
import tempfile
from threading import Event, Thread
import time
from urllib.parse import quote

from native_download import Downloads
from native_archive_download import interrupt, sha
from server import process

MIB = 1024 * 1024
PAYLOAD = b"netdisk" * 5000 + b"!" * 377


def digest(data):
    return hashlib.sha256(data).hexdigest()


def tar(*items):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w") as tf:
        for name, value in items:
            entry = tarfile.TarInfo(name)
            if value is None:
                entry.type = tarfile.SYMTYPE
                entry.linkname = "other"
            else:
                entry.size = len(value)
            tf.addfile(entry, None if value is None else io.BytesIO(value))
    return out.getvalue() + bytes(377)


@contextmanager
def resume_state(f, transport):
    # An explicit resume attempt can open the journal even when the command fails.
    original = f.state
    f.state = f.root / f"resume-{transport}"
    try:
        yield
    finally:
        f.state = original


def profiles(f, grpc, signals):
    docs = f.root / "项目"
    (docs / "empty").mkdir(parents=True)
    (docs / "zero.txt").touch()
    leaf = docs / "数据 +.bin"
    leaf.write_bytes(os.urandom(65536 + 377))
    note = f.root / "note"
    note.write_bytes(b"hello")
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=f.login())
        choices = json.loads(conn.getresponse().read())["download"]
    assert len(choices) == 23
    for transport in (["http", "grpc"] if grpc else ["http"]):
        def extract(*args, error=False):
            return f.call("download", "--archive", "--extract", "--source", docs, "--source", note,
                          *args, protocol=transport, error=error)

        for args in [("--name", "archive"), ("--task", "bad")]:
            extract(*args, error=True)
        with resume_state(f, transport):
            extract("--resume-mode", "required", error=True)
        f.call("download", "--extract", "--source", docs, protocol=transport, error=True)
        for profile in choices:
            args = ["--method", profile["method"], "--level", str(profile["defaultLevel"])]
            if profile["codec"]:
                args += ["--codec", profile["codec"]]
            row, = extract(*args)
            assert row["state"] == "EXTRACTED" and row["protocol"] == transport
            assert not row["sha256Verified"] and len(bytes.fromhex(row["sha256"])) == 32
            assert row["fileCount"] == "3" and row["directoryCount"] == "2"
            assert int(row["extractedSize"]) == leaf.stat().st_size + 5
            dest = f.destination / docs.name
            assert (dest / "empty").is_dir() and not (dest / "zero.txt").read_bytes()
            assert sha(dest / leaf.name) == sha(leaf)
            assert sha(f.destination / "note") == sha(note)
            shutil.rmtree(dest)
            (f.destination / "note").unlink()
            assert not list(f.destination.iterdir())
        old = f.destination / "note"
        old.write_bytes(b"old")
        extract(error=True)
        assert old.read_bytes() == b"old"
        extract("--confirmed", "--sha256", "00" * 32, error=True)
        assert old.read_bytes() == b"old" and not list(f.destination.rglob("*.part"))
        extract("--confirmed")
        assert old.read_bytes() == b"hello"
        old.unlink()
        shutil.rmtree(f.destination / docs.name)
        assert not (f.state / "downloads.db").exists()
        if signals:
            big = f.root / "interrupt.bin"
            with big.open("wb") as out:
                out.truncate(256 * MIB + 377)
            interrupt(f, big, transport, extract=True)
            big.unlink()
        print("PASS native extraction, 23 profiles, tree hashes, conflicts and digest", transport)


def direct(f, links, *extra, dest=None, error=False, env=None, problem=None):
    cmd = [f.cli, "download", "--archive", "--extract", "--destination", dest or f.destination,
           "--state-dir", f.state, *extra]
    for link in links:
        cmd.extend(["--source", link])
    result = subprocess.run(cmd, cwd=f.root, env=env or f.env, stdin=subprocess.DEVNULL,
                            encoding="utf-8", errors="replace", capture_output=True, timeout=30)
    assert "signature-value" not in result.stderr + result.stdout
    assert "Signing in" not in result.stderr
    assert result.returncode == int(error), (links, result.returncode, result.stderr[-750:])
    if problem:
        assert problem in result.stderr, result.stderr[-750:]
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    if not error:
        assert len(rows) == len(links)
        assert [row["sourceIndex"] for row in rows] == list(range(1, len(rows) + 1))
        phases = [json.loads(line)["phase"] for line in result.stderr.splitlines() if line.startswith("{")]
        assert {"receiving", "extracting", "verifying", "publishing"} <= set(phases), phases
    return rows


def webpage(f, source, dest, session):
    def encoded(path):
        return base64.b64encode(quote(str(path), safe="").encode()).decode()
    body = dict(URL=encoded(source), outPath=encoded(dest), sessionID=session)
    with closing(f.connect()) as conn:
        conn.request("POST", "/service/util/downloadAndExtract", json.dumps(body),
                     {**f.login(), "Content-Type": "application/json"})
        res = conn.getresponse()
        data = res.read()
        assert res.status == 200 and json.loads(data) == {"status": "succeed"}, (source, data[:300])


@contextmanager
def upstream(f, table):
    seen = []
    stalled, release = Event(), Event()

    class Peer(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_GET(self):
            seen.append((self.path, dict(self.headers)))
            if self.path in redirects:
                self.send_response(302)
                self.send_header("Location", redirects[self.path])
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if self.path not in table:
                self.send_error(404)
                return
            data = table[self.path]
            self.send_response(206 if self.path == "/partial" else 200)
            self.send_header("Content-Type", "text/html")
            if self.path in ["/chunks", "/no-end"]:
                self.send_header("Transfer-Encoding", "chunked")
            elif self.path == "/eof":
                self.send_header("Connection", "close")
                self.close_connection = True
            else:
                self.send_header("Content-Length", str(len(data) + int(self.path == "/cut")))
            self.end_headers()
            try:
                if self.path in ["/chunks", "/no-end"]:
                    for part in [data[:1], data[1:-377], data[-377:]]:
                        self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
                    if self.path == "/chunks":
                        self.wfile.write(b"0\r\n\r\n")
                    self.close_connection = True
                elif self.path in ["/stall", "/invalid-stall"]:
                    self.wfile.write(data[:-377])
                    stalled.set()
                    release.wait(15)
                    self.wfile.write(data[-377:])
                else:
                    self.wfile.write(data)
                    self.close_connection = True
            except (ConnectionError, ssl.SSLError):
                pass

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(f.env["SSL_CERT_FILE"], f.root / "grpc-test-key.pem")
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as plain, \
            ThreadingHTTPServer(("127.0.0.1", 0), Peer) as secure:
        secure.socket = ctx.wrap_socket(secure.socket, server_side=True)
        http = f"http://127.0.0.1:{plain.server_port}"
        https = f"https://127.0.0.1:{secure.server_port}"
        redirects = {"/dir/start": "../next", "/next": https + "/fetch?id=signature-value%2B1",
                     "/loop": "/loop", "/bad": "file:///forbidden"}
        threads = [Thread(target=peer.serve_forever, daemon=True) for peer in (plain, secure)]
        for thread in threads:
            thread.start()
        try:
            yield http, https, seen, stalled, release
        finally:
            release.set()
            for peer in (plain, secure):
                peer.shutdown()
            for thread in threads:
                thread.join(timeout=5)


def held_transfer(f, url, stalled, release, *, cancel):
    stalled.clear()
    release.clear()
    cmd = [f.cli, "download", "--archive", "--extract", "--destination", f.destination,
           "--source", url, "--confirmed"]
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with subprocess.Popen(cmd, cwd=f.root, env=f.env, stdin=subprocess.DEVNULL, stderr=subprocess.PIPE,
                          stdout=subprocess.PIPE, creationflags=flags) as child:
        try:
            assert stalled.wait(5)
            until = time.monotonic() + 5
            while not list(f.destination.glob("*.part")):
                assert time.monotonic() < until and child.poll() is None
                time.sleep(.01)
            if cancel:
                child.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                assert child.wait(timeout=8) == 130
            else:
                # Even with --confirmed, the original snapshot did not include this file.
                target = f.destination / "item"
                assert not target.exists()
                target.write_bytes(b"concurrent writer")
                release.set()
                assert child.wait(timeout=8) == 1
                assert target.read_bytes() == b"concurrent writer"
        finally:
            release.set()
            if child.poll() is None:
                child.kill()
    assert not list(f.destination.glob("*.part"))


def links(f, args):
    data = tar(("item", PAYLOAD))
    old = f.destination / "item"
    table = {key: data for key in ["/fetch?id=signature-value%2B1", "/chunks", "/cut", "/partial",
                                   "/no-end", "/eof", "/normal", "/not.zip"]}
    table.update({"/second": tar(("other", b"next")), "/invalid": b"<html>Not an archive</html>",
                  "/link": tar(("symbolic", None)), "/escape": tar(("../escape", b"wrong")),
                  "/duplicate": tar(("item", PAYLOAD), ("item", b"new")),
                  "/protected": tar(("tasks/downloads.db", b"fake")),
                  "/blocked": tar(("item", PAYLOAD), ("locked", b"new")),
                  "/invalid-stall": b"invalid data" * 170000,
                  "/stall": tar(("item", os.urandom(2 * MIB + 377)))})
    with upstream(f, table) as (http, https, seen, stalled, release):
        for link in [http + "/dir/start#fragment", https + "/chunks", http + "/eof", https + "/not.zip"]:
            row, = direct(f, [link], "--sha256", digest(data))
            assert row["sha256Verified"] and row["sha256"] == digest(data)
            assert int(row["archiveSize"]) == len(data)
            assert old.read_bytes() == PAYLOAD
            old.unlink()
        assert [item[0] for item in seen[:3]] == ["/dir/start", "/next", "/fetch?id=signature-value%2B1"]
        for _, headers in seen:
            assert not ({"token", "username", "authorization", "cookie"} & {x.lower() for x in headers})
        direct(f, [http + "/normal", https + "/second"])
        assert old.read_bytes() == PAYLOAD and (f.destination / "other").read_bytes() == b"next"
        (f.destination / "other").unlink()
        old.write_bytes(b"prior")
        for path in ["/cut", "/partial", "/no-end", "/invalid", "/missing", "/bad", "/loop",
                     "/link", "/escape", "/duplicate"]:
            direct(f, [http + path], "--confirmed", error=True)
            assert list(f.destination.iterdir()) == [old] and old.read_bytes() == b"prior", path
        assert not (f.root / "escape").exists()
        direct(f, [http + "/normal"], dest=f.state, error=True)
        direct(f, [http + "/protected"], "--confirmed", dest=f.root, error=True)
        assert not (f.state / "downloads.db").exists()
        direct(f, [https + "/normal"], error=True)
        direct(f, [https + "/normal"], "--confirmed", "--sha256", "12" * 32, error=True)
        direct(f, [https + "/normal"], "--confirmed", error=True,
               env={**f.env, "SSL_CERT_FILE": str(f.root / "absent.pem")})
        assert old.read_bytes() == b"prior"
        with resume_state(f, "direct"):
            direct(f, [http + "/normal"], "--resume-mode", "required", error=True)
        for options in [("--username", "user"), ("--method", "zip"),
                        ("--source", f.root), ("--grpc-port", "123"), ("--password-stdin",)]:
            direct(f, [http + "/normal"], *options, error=True)
        direct(f, [http + "/normal", https + "/second"], "--sha256", digest(data), error=True)
        direct(f, ["http://user:pw@127.0.0.1:1/"], error=True)
        completed = direct(f, [http + "/second", http + "/missing"], error=True)
        assert len(completed) == 1 and completed[0]["sourceIndex"] == 1
        assert (f.destination / "other").read_bytes() == b"next"
        (f.destination / "other").unlink()
        if os.name == "nt":
            locked = f.destination / "locked"
            locked.write_bytes(b"original")
            with locked.open("rb"):
                direct(f, [http + "/blocked"], "--confirmed", error=True,
                       problem="Partial archive publication: 1")
            assert locked.read_bytes() == b"original" and old.read_bytes() == PAYLOAD
            assert not list(f.destination.glob("*.part"))
            locked.unlink()
            old.write_bytes(b"prior")
        old.unlink()
        held_transfer(f, https + "/stall", stalled, release, cancel=False)
        old.write_bytes(b"prior")
        if args.signals:
            held_transfer(f, http + "/stall", stalled, release, cancel=True)
            assert old.read_bytes() == b"prior"
        stalled.clear()
        release.clear()
        start = time.monotonic()
        direct(f, [http + "/invalid-stall"], "--confirmed", error=True)
        assert time.monotonic() - start < 10, "Worker failed to cancel a stalled upstream"
        release.set()
        direct(f, [https + "/normal"], "--confirmed")
        assert old.read_bytes() == PAYLOAD
        old.unlink()
        print("PASS direct HTTP(S), redirects, chunked and EOF, malformed responses, cleanup and retry")


def formats(f, args):
    root = f.root / "formats"
    root.mkdir()
    (root / "input").write_bytes(PAYLOAD)
    table, expected = {}, {}

    def add(name, blob, files):
        table["/" + name] = blob
        expected[name] = files

    for method in ("cpio", "ar", "7zip", "xar", "iso9660"):
        dest = root / method
        subprocess.run([args.bsdtar, "--format", method, "-cf", dest, "input"], cwd=root, check=True)
        add(method, dest.read_bytes(), {"input": PAYLOAD})
    java = ("zip", "tar", "gzip", "bzip2", "xz", "zstd")
    if path := os.environ.get("NETDISK_JAVA_CLASSPATH"):
        subprocess.run(["java", "-cp", path, Path(__file__).with_name("LegacyDownloadArchive.java").resolve(),
                        root], cwd=root, check=True, timeout=45)
        for name in java:
            add(name, (root / name).read_bytes(),
                {"folder/中文 +.bin": PAYLOAD, "long/" + "数据" * 20 + ".bin": PAYLOAD})
    if args.libarchive_tests:
        # Optional, well-formed reference archives from the local libarchive test suite.
        import binascii
        samples = ["rar_binary_data.rar", "rar5_stored.rar", "cab_1.cab", "lha_header0.lzh"]
        if args.lha_amiga:
            samples.append("lha_amiga_script.lha")
        for name in samples:
            file = args.libarchive_tests / ("test_read_format_" + name + ".uu")
            blob = b"".join(binascii.a2b_uu(line) for line in file.read_bytes().splitlines()[1:]
                            if line and line != b"end")
            if name == "lha_header0.lzh":
                # The initial directory records contain symbolic links. Keep only
                # the two regular LH5 records and the archive terminator.
                start = blob.index(b"-lh5-") - 2
                assert start > 0 and blob[start:].count(b"-lh5-") == 2
                blob = blob[start:]
            with tempfile.TemporaryDirectory(dir=root) as directory:
                archive = root / name
                archive.write_bytes(blob)
                subprocess.run([args.bsdtar, "-xf", archive], cwd=directory, check=True)
                add(name, blob, {p.relative_to(directory).as_posix(): p.read_bytes()
                                 for p in Path(directory).rglob("*") if p.is_file()})
    with upstream(f, table) as (http, _, *_):
        for i, (name, files) in enumerate(expected.items()):
            url = http + "/" + name
            row, = direct(f, [url])
            assert row["sha256"] == digest(table["/" + name]) and row["format"]
            dest = f.root / ("web" + str(i))
            webpage(f, url, dest, 5000 + i)
            for base in (f.destination, dest):
                actual = {p.relative_to(base).as_posix(): p.read_bytes() for p in base.rglob("*") if p.is_file()}
                assert actual == files, (name, actual.keys(), files.keys())
                if name in java:
                    assert (base / "empty").is_dir()
            shutil.rmtree(f.destination)
            f.destination.mkdir()
            print("PASS native + web auto-detection", name, row["format"], row["filter"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("bsdtar", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--signals", action="store_true")
    parser.add_argument("--libarchive-tests", type=Path)
    parser.add_argument("--lha-amiga", action="store_true", help="Also exercise newer LHA Amiga support")
    args = parser.parse_args()
    args.bsdtar = args.bsdtar.resolve()
    with tempfile.TemporaryDirectory() as name:
        binary = args.exe.resolve()
        f = Downloads(Path(name), binary, binary, args.grpc)
        links(f, args)
        with process(f.base, f.root):
            f.login()
            formats(f, args)
            profiles(f, args.grpc, args.signals)
