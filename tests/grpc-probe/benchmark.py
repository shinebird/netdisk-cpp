"""TLS loopback A/B with persistent C++ peers. Requires Python 3.10+, psutil and OpenSSL."""
import argparse
import csv
import hashlib
import os
import random
import shutil
import statistics
import subprocess
import tempfile
from collections import defaultdict
from contextlib import ExitStack
from pathlib import Path
from queue import Queue, Empty
from threading import Thread
from time import perf_counter

import psutil


class Peer:
    def __init__(self, stack, command):
        self.proc = stack.enter_context(subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1))
        stack.callback(self.close)
        self.process = psutil.Process(self.proc.pid)
        self.output = Queue()
        Thread(target=self.read_lines, daemon=True).start()

    def read_lines(self):
        for line in self.proc.stdout:
            self.output.put(line.strip())
        self.output.put(None)

    def receive(self):
        try:
            line = self.output.get(timeout=90)
        except Empty as exc:
            raise RuntimeError(f"Timeout from worker {self.proc.pid}") from exc
        if line is None:
            raise RuntimeError(f"Worker {self.proc.pid} exited, status {self.proc.poll()}")
        return line

    def send(self, line):
        print(line, file=self.proc.stdin, flush=True)

    def close(self):
        if self.proc.poll() is None:
            try:
                self.send("stop")
                self.proc.wait(timeout=5)
            except (OSError, subprocess.TimeoutExpired):
                self.proc.kill()
                self.proc.wait()
        if self.proc.returncode:
            raise RuntimeError(f"Worker {self.proc.pid} stopped with {self.proc.returncode}")

    def snapshot(self):
        cpu = self.process.cpu_times()
        return (cpu.user + cpu.system, cpu.system, sum(self.process.num_ctx_switches()))


def connect(stack, exe, protocol, sample, cert, key, profile='default'):
    extra = [] if profile == 'default' else [profile]
    server = Peer(stack, [exe, protocol, 'server', sample, cert, key, *extra])
    port = int(server.receive())
    client = Peer(stack, [exe, protocol, 'client', sample, cert, str(port), *extra])
    if client.receive() != 'ready' or (protocol == 'https' and server.receive() != 'ready'):
        raise RuntimeError("TLS setup failed")
    return server, client


def measure(peers, case, size, digest):
    variant, direction, kib, mode = case
    protocol = 'https' if variant == 'https' else 'grpc'
    pairs = peers[variant]
    servers, clients = zip(*pairs)
    senders, receivers = (servers, clients) if direction == 'pull' else (clients, servers)
    block = kib * 1024
    command = f"{direction} {block} {mode}"
    if protocol == 'https':
        for server in servers:
            server.send(command)
    before = {peer: peer.snapshot() for peer in (*senders, *receivers)}
    rss = {peer: 0 for peer in before}
    start = perf_counter()
    for client in clients:
        client.send(command)
    for client in clients:
        while True:
            if perf_counter() - start > 80:
                raise RuntimeError(f"Timeout {case}")
            for peer in rss:
                rss[peer] = max(rss[peer], peer.process.memory_info().rss)
            try:
                result = client.output.get(timeout=0.01)
                break
            except Empty:
                continue
        if result is None or int(result) <= 0:
            raise RuntimeError(f"Worker exited during {case}")
    # One client reports its C++ steady clock. For multiple simultaneous transfers measure
    # the entire group from the first command to the last completion, before any checksums.
    seconds = int(result) / 1e9 if len(pairs) == 1 else perf_counter() - start
    if protocol == 'https':
        for server in servers:
            int(server.receive())
    costs = {}
    for prefix, group in [('tx', senders), ('rx', receivers)]:
        deltas = [[y - x for x, y in zip(before[p], p.snapshot())] for p in group]
        cpu, kernel, switches = map(sum, zip(*deltas))
        peak = sum(rss[p] for p in group)
        costs.update({prefix + '_cpu_s': round(cpu, 6), prefix + '_kernel_s': round(kernel, 6),
                      prefix + '_switches': switches, prefix + '_rss_mib': round(peak / 2**20, 2)})
    sinks = clients if direction == 'echo' else receivers
    for sink in sinks:
        sink.send("verify")
    expected = (size + block - 1) // block
    for sink in sinks:
        actual, received, messages = sink.receive().split()
        if actual != digest or int(received) != size or int(messages) != expected:
            raise RuntimeError(f"Bad hash, size or message count: {case} {actual} {received} {messages}")
    total = size * len(pairs)
    return dict(protocol=protocol, variant=variant, direction=direction, block_kib=kib, mode=mode,
                pairs=len(pairs), bytes=total, messages=expected * len(pairs), seconds=round(seconds, 7),
                mib_s=round(total / 2**20 / seconds, 3), **costs, sha256=actual)


def cases(args, variants):
    for kib in args.blocks:
        for direction in ('push', 'pull'):
            yield ('https', direction, kib, 'direct')
            for variant in variants:
                for mode in args.modes:
                    yield (variant, direction, kib, mode)
        for variant in variants:
            yield (variant, 'receipt', kib, 'direct')
            if kib == 256 and not args.no_echo:
                yield (variant, 'echo', kib, 'direct')


def run(args):
    if not (1 <= args.mib <= 1024 and 0 <= args.tail < 1024 and args.rounds > 0):
        raise ValueError("Invalid size, tail or round count")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        key, cert, sample = root / 'key.pem', root / 'cert.pem', root / 'sample'
        subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", key, "-out", cert], check=True, capture_output=True, timeout=30)
        sha = hashlib.sha256()
        with sample.open('wb') as out:
            for size in [2**20] * args.mib + [args.tail]:
                chunk = os.urandom(size)
                sha.update(chunk)
                out.write(chunk)
        exe = args.executable.resolve()
        variants = {'grpc': (exe, 'default')}
        for label, path in args.variant:
            if label in (*variants, 'https', *args.profile):
                raise ValueError(f'Duplicate variant {label}')
            variants[label] = (Path(path).resolve(), 'default')
        for profile in args.profile:
            variants[profile] = (exe, profile)
        peers = {'https': [connect(stack, exe, 'https', sample, cert, key)
                           for _ in range(args.pairs)]}
        for label, (binary, profile) in variants.items():
            peers[label] = [connect(stack, binary, 'grpc', sample, cert, key, profile)
                            for _ in range(args.pairs)]
        raw = stack.enter_context(args.output.open('x', encoding='utf8', newline=''))
        writer = None
        results = defaultdict(list)
        order = list(cases(args, variants))
        rng = random.Random(20261213)
        for rnd in range(args.rounds + 1):
            rng.shuffle(order)
            for case in order:
                row = dict(round=rnd, **measure(peers, case, sample.stat().st_size, sha.hexdigest()))
                if not writer:
                    writer = csv.DictWriter(raw, fieldnames=list(row))
                    writer.writeheader()
                writer.writerow(row)
                raw.flush()
                print(rnd, *case, row['mib_s'], row['tx_cpu_s'], row['rx_cpu_s'], flush=True)
                if rnd:
                    results[case].append(row)
        for case, rows in sorted(results.items()):
            values = [statistics.median(r[key] for r in rows)
                      for key in ('mib_s', 'tx_cpu_s', 'rx_cpu_s', 'tx_switches', 'rx_switches')]
            print("median", *case, *values)
        print(f"PASS: {len(order) * (args.rounds + 1) * args.pairs} validated transfers including warmup")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--openssl', default=shutil.which("openssl") or 'openssl')
    parser.add_argument('--mib', type=int, default=128)
    parser.add_argument('--tail', type=int, default=0)
    parser.add_argument('--pairs', type=int, default=1, choices=[1, 2, 4, 8],
                        help='independent client/server process pairs; --mib is per pair')
    parser.add_argument('--variant', action='append', nargs=2, default=[], metavar=('LABEL', 'EXE'))
    parser.add_argument('--profile', action='append', default=[], choices=['read64', 'frame256', 'no-bdp'])
    parser.add_argument('--no-echo', action='store_true')
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--blocks', nargs='+', type=int, default=[64, 128, 256, 512, 1024],
                        choices=[64, 128, 256, 512, 1024])
    parser.add_argument('--modes', nargs='+', default=['fresh', 'copy', 'direct'],
                        choices=['fresh', 'copy', 'direct'])
    run(parser.parse_args())
