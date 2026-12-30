"""Count QUIC client Initials on verified IPv4 loopback and check every published file."""
import argparse
from contextlib import ExitStack, contextmanager, nullcontext
import hashlib
from pathlib import Path
import select
import socket
import tempfile
import threading

from http3_upload import H3UploadFixture
from server import process


@contextmanager
def relay(server_port):
    """Forward only local test datagrams. Retransmits use the same source connection ID."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        remote = ("127.0.0.1", server_port)
        done = threading.Event()
        initials = set()
        errors = []

        def pump():
            # Each concurrent client socket needs its own upstream address. P77 can
            # start multiple handshakes at once, before the first one has completed.
            forward = {}
            reverse = {}
            try:
                with ExitStack() as stack:
                    while not done.is_set():
                        readable, _, _ = select.select([sock, *reverse], [], [], .05)
                        for source in readable:
                            try:
                                data, peer = source.recvfrom(65536)
                            except ConnectionResetError:
                                # ICMP may arrive after the CLI has closed its ephemeral port.
                                continue
                            if source is not sock:
                                if peer == remote:
                                    sock.sendto(data, reverse[source])
                                continue
                            if peer not in forward:
                                upstream = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
                                upstream.bind(("127.0.0.1", 0))
                                forward[peer] = upstream
                                reverse[upstream] = peer
                            if len(data) > 12 and data[0] & 0xf0 == 0xc0 and data[1:5] == bytes.fromhex("00000001"):
                                pos = 6 + data[5]
                                initials.add((peer, data[pos + 1:pos + 1 + data[pos]]))
                            forward[peer].sendto(data, remote)
            except Exception as exc:
                errors.append(exc)

        thread = threading.Thread(target=pump)
        thread.start()
        try:
            yield sock.getsockname()[1], initials
        finally:
            done.set()
            thread.join(3)
            assert not thread.is_alive() and not errors, errors


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli", type=Path)
    parser.add_argument("--baseline", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="p78-") as tmp:
        f = H3UploadFixture(args.cli.resolve(), Path(tmp))
        files = {}
        sources = []
        for i in range(256):
            path = f.root / f"{i}.bin"
            path.write_bytes(hashlib.shake_256(str(i).encode()).digest(377))
            sources.extend(("--source", path))
            files[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
        with process(f.base, f.root):
            f.login()
            for op in ("download", "upload"):
                run = f.run_cli if op == "download" else f.run_upload
                for jobs in (1, 4):
                    blocked = False
                    # P77 replaces the explicit port with the advertised one after its
                    # upload probe. A relay would observe only part of that invocation.
                    direct = args.baseline and op == "upload"
                    route = nullcontext((f.h3_port, None)) if direct else relay(f.h3_port)
                    with route as (port, initials):
                        try:
                            rows = run(op, *sources, "--jobs", jobs, "--resume-mode", "off",
                                       protocol="http3", http3_port=port)
                        except AssertionError as exc:
                            if not args.baseline or "ERR_STREAM_ID_BLOCKED" not in str(exc):
                                raise
                            blocked = True
                    completed = 0
                    for name, digest in files.items():
                        path = f.destination / name
                        if blocked and not path.exists():
                            continue
                        assert hashlib.sha256(path.read_bytes()).hexdigest() == digest
                        completed += 1
                        path.unlink()
                    connections = "unobserved" if direct else len(initials)
                    print(op, "jobs", jobs, "completed", completed, "connections", connections,
                          "ERR_STREAM_ID_BLOCKED" if blocked else "OK", flush=True)
                    if not blocked:
                        assert len(rows) == len(files) == completed
                    if not args.baseline:
                        assert len(initials) == 1, initials
            if args.baseline:
                return

            # The first four lanes start together. An early 404 must stop new assignments
            # without cancelling the three already running transfers on the connection.
            missing = f.root / "missing.bin"
            pending = f.root / "pending.bin"
            pending.write_bytes(b"must not start")
            active = [f.root / f"active-{i}.bin" for i in range(3)]
            for i, path in enumerate(active):
                path.write_bytes(bytes([i]) * (8 * 1024 * 1024 + 377))
            sources = [arg for path in (missing, *active, pending) for arg in ("--source", path)]
            with relay(f.h3_port) as (port, initials):
                error = f.run_cli("download", *sources, "--jobs", 4, "--resume-mode", "off",
                                  protocol="http3", http3_port=port, error=True)
            assert len(initials) == 1, (initials, error)
            for path in active:
                result = f.destination / path.name
                assert result.exists(), error
                assert hashlib.sha256(result.read_bytes()).digest() == hashlib.sha256(path.read_bytes()).digest()
            for path in (missing, pending):
                assert not (f.destination / path.name).exists(), error
            print("PASS failed file stopped dispatch, three siblings completed on one connection")


if __name__ == "__main__":
    main()
