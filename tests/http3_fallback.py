"""Use a real HTTPS origin and a separate loopback QUIC peer with known faults."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import subprocess
import tempfile

from http3_upload import H3UploadFixture
from server import process


@contextmanager
def peer(exe, tls, mode, root):
    events = []
    key = tls.base[tls.base.index("--tls-private-key") + 1]
    assert tls.cert.is_file() and Path(key).is_file()
    with subprocess.Popen([exe, "--fault", tls.cert, key, mode], cwd=root,
                          stdout=subprocess.PIPE, text=True, encoding="utf-8") as child:
        try:
            port = int(child.stdout.readline())
            yield port, events
        finally:
            child.terminate()
            child.wait(timeout=10)
            events.extend(child.stdout.read().splitlines())


def test(cli, fixture, root):
    f = H3UploadFixture(cli, root / "origin")
    other = H3UploadFixture(cli, root / "untrusted")
    with process(f.base, f.root):
        f.login()
        src = f.root / "source.bin"
        target = f.destination / src.name
        src.write_bytes(b"N" * 377)

        def upload(port, resume="off", error=True):
            return f.run_upload("upload", "--source", src, "--confirmed", "--resume-mode", resume,
                                protocol="http3-auto", http3_port=port, error=error)

        for mode in ("401", "403", "500", "malformed", "reset", "untrusted"):
            with peer(fixture, other if mode == "untrusted" else f, mode, root) as (port, events):
                err = upload(port)
                assert not target.exists(), mode
                if mode.isdigit():
                    assert mode in err, err
                f.run_cli("download", "--source", src, "--resume-mode", "off",
                          protocol="http3-auto", http3_port=port, error=True)
                assert not target.exists(), mode
            assert not events, events
            print("PASS no HTTPS replay:", mode)
        with peer(fixture, f, "missing", root) as (port, events):
            upload(port, error=False)
            assert target.read_bytes() == src.read_bytes()
            target.unlink()
        assert not events
        print("PASS absent upload capability permits HTTPS")
        for n in (0, 377):
            src.write_bytes(b"Q" * n)
            with peer(fixture, f, "lost", root) as (port, events):
                err = upload(port)
                assert not target.exists()
            assert events == [f"published {n}"], (events, err)
            assert "uncertain" in err, err
            published = root / "received.bin"
            assert published.read_bytes() == src.read_bytes()
            published.unlink()
            print("PASS ordinary upload published once without receipt:", n)
        with peer(fixture, f, "lost", root) as (port, events):
            err = upload(port, "required")
            assert not target.exists()
        ids = [json.loads(line[6:])["requestId"] for line in events if line.startswith("begin ")]
        assert len(ids) > 1 and len(set(ids)) == 1 and ids[0], (events, err)
        assert (f.state / (ids[0] + ".json")).is_file(), err
        print("PASS resumable begin uses one retained task ID across", len(ids), "attempts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("cli", type=Path)
    parser.add_argument("fixture", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="http3-fallback-") as tmp:
        test(args.cli.resolve(), args.fixture.resolve(), Path(tmp))
