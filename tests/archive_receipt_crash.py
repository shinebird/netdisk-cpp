"""Kill an isolated, instrumented server at each publication boundary and recover with Release."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import os
from pathlib import Path
import secrets
import shutil
import tempfile
import time
from unittest.mock import patch

from archive_receipts import lookup
from native_archive_upload import archive, begin, end, send
from native_upload import Fixture
from resumable_upload import protocol
from server import process


def prepare(folder):
    """Generate three source overlays for a separate diagnostic build only."""
    root = Path(__file__).resolve().parents[1]
    folder.mkdir(parents=True, exist_ok=False)
    gate = """
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace
{
    void pauseReceipt(std::string_view phase)
    {
        if (const char* current = std::getenv("P22_PAUSE"); current && current == phase)
        {
            if (auto* flag = std::fopen("p22-hit", "wb"))
                std::fclose(flag);
            std::this_thread::sleep_for(std::chrono::seconds(60));
            std::abort();
        }
    }
}
"""

    def overlay(path, edits):
        source = (root / path).read_text(encoding="utf8")
        for original, replacement in edits:
            if source.count(original) != 1:
                raise ValueError(f"Ambiguous or missing test point in {path}: {original}")
            source = source.replace(original, replacement)
        target = folder / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(gate + source, encoding="utf8")

    overlay("lib/repository/sqlite/ArchiveReceiptRepository.cpp", [
        ("tx.commit();\n        return {};",
         'pauseReceipt("registering"); tx.commit(); pauseReceipt("registered"); return {};'),
        ("trimAll(db);\n        }\n        tx.commit();",
         'trimAll(db); } if (r.state_ == "COMMITTED") pauseReceipt("committing"); tx.commit();')])
    overlay("lib/service/generic/transfer/ArchiveExtraction.cpp", [
        (code, code + f' pauseReceipt("{phase}");') for code, phase in [
            ("bytes += n;", "reading"),
            ('throw UploadError(Issue::digest, "Archive digest mismatch");', "validated"),
            ("target_.claim_->publishing(result);", "publishing"),
            ("stage.publish([&] { check(); });", "published"),
            ("target_.claim_->commit();", "committed")]])
    overlay("lib/utils/compression/StagedExtraction.cpp", [
        ("++state_->published_;\n        }",
         '++state_->published_; if (state_->published_ == 1) pauseReceipt("first"); '
         'if (state_->published_ == 2) pauseReceipt("second"); }')])


def run(f, diagnostic, rpc):
    probe = f.root / "bin" / "probe.exe"
    shutil.copy2(diagnostic, probe)
    enabled = [*f.base, "--archive-receipts", "sqlite"]
    marker = f.root / "p22-hit"
    items = [("a", os.urandom(128 * 1024 + 377)), ("b", b"2"), ("c", b"3")]
    body = archive(*items)
    digest = hashlib.sha256(body).digest()
    if rpc:
        import grpc
        cert = Path(f.env["SSL_CERT_FILE"])

    def transfer():
        if transport == "grpc":
            with rpc(f.rpc, cert, auth["Token"]) as call:
                header = dict(directory=str(dest), method="tar", receipt_id=key)
                return call("UploadArchive", [dict(header=header), dict(chunk=dict(data=body)),
                            dict(commit=dict(archive_size=len(body), sha256=digest))],
                            grpc.StatusCode.UNAVAILABLE)
        with closing(f.connect()) as c:
            begin(c, auth, dest, **{"Netdisk-Archive-Receipt-Id": key.hex()})
            send(c, body)
            return end(c, digest)

    for transport in (["https", "grpc"] if rpc else ["https"]):
        for point, expected, count in [
                ("registering", None, 0), ("registered", "FAILED", 0), ("reading", "FAILED", 0),
                ("validated", "FAILED", 0), ("publishing", "IN_DOUBT", 0),
                ("first", "IN_DOUBT", 1), ("second", "IN_DOUBT", 2),
                ("published", "IN_DOUBT", 3), ("committing", "IN_DOUBT", 3),
                ("committed", "COMMITTED", 3)]:
            key = secrets.token_bytes(16)
            dest = f.destination / (point + transport)
            dest.mkdir()
            with ThreadPoolExecutor(1) as executor, patch.dict(os.environ, P22_PAUSE=point), \
                    process([probe, *enabled[1:]], f.root) as child:
                auth = f.login()
                result = executor.submit(transfer)
                deadline = time.monotonic() + 8
                while not marker.exists():
                    if result.done():
                        raise AssertionError((point, result.result()))
                    assert time.monotonic() < deadline, point
                    time.sleep(.005)
                if point in ("publishing", "first", "second", "published"):
                    live = lookup(f, auth, key.hex())
                    assert live["state"] == "PUBLISHING" and "sha256" not in live
                child.kill()
                child.wait(timeout=5)
            marker.unlink()
            with process(enabled, f.root):
                auth = f.login()
                status = lookup(f, auth, key.hex(), 200 if expected else 404)
                if expected:
                    assert status["state"] == expected, status
                    assert "publishedFiles" not in status
                    if expected == "COMMITTED":
                        assert status["sha256"] == digest.hex()
                    else:
                        assert "sha256" not in status
                        assert status["errorCode"] == ("PUBLICATION_UNCERTAIN" if expected == "IN_DOUBT"
                                                      else "UPLOAD_FAILED")
                    with closing(f.connect()) as c:
                        begin(c, auth, dest, **{"Netdisk-Archive-Receipt-Id": key.hex()})
                        assert c.getresponse().status == 409
                if rpc:
                    with rpc(f.rpc, cert, auth["Token"]) as call:
                        row = call("GetArchiveUploadReceipt", dict(receipt_id=key),
                                   grpc.StatusCode.OK if expected else grpc.StatusCode.NOT_FOUND)
                        if expected:
                            assert row.state == {"FAILED": 5, "IN_DOUBT": 6, "COMMITTED": 3}[expected]
                            assert not row.HasField("published_files")
                            assert row.HasField("receipt") == (expected == "COMMITTED")
                            if row.HasField("receipt"):
                                assert row.receipt.sha256 == digest
                for index, (name, value) in enumerate(items):
                    path = dest / name
                    assert path.exists() == (index < count), (point, name)
                    if index < count:
                        assert path.read_bytes() == value
            print("PASS", transport, point, expected, count)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path, nargs="?")
    parser.add_argument("--grpc", action="store_true")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--diagnostic", type=Path)
    mode.add_argument("--prepare", type=Path, help="new directory for diagnostic source overlays")
    args = parser.parse_args()
    if args.prepare:
        prepare(args.prepare)
        raise SystemExit(0)
    if not args.exe:
        parser.error("pass the unmodified executable for recovery")
    with tempfile.TemporaryDirectory() as home:
        binary = args.exe.resolve()
        fixture = Fixture(Path(home), binary, binary, args.grpc)
        with patch.dict(os.environ, fixture.env):
            run(fixture, args.diagnostic.resolve(), protocol(fixture.root) if args.grpc else None)
