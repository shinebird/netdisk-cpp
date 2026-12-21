"""Exercise the embedded file UI and interrupt one local HTTPS response in flight."""
import argparse
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import ssl
import subprocess
import tempfile
import threading

from file_icon_http import sample_png
from native_upload import Fixture
from server import HOST, process


def exercise(f):
    folder = f.root / "网页下载"
    folder.mkdir()
    (folder / "图片 +#.png").write_bytes(sample_png(b"\x10\x50\x96"))
    (folder / "空目录").mkdir()
    group = folder / "导出目录"
    group.mkdir()
    (group / "嵌套").mkdir()
    (group / "嵌套" / "项目.txt").write_bytes(b"test")
    (folder / "空文件.txt").touch()
    (folder / "中断.bin").write_bytes(os.urandom(2 * 1024 * 1024 + 377))
    cut = threading.Event()
    retries = []

    class Loopback(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def handle(self):
            try:
                super().handle()
            except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError):
                # Edge can abandon speculative TLS connections without sending a request.
                if getattr(self, "requestline", ""):
                    raise

        def forward(self):
            # A real browser grant for this exact origin. Only the first selected body is cut.
            with closing(f.connect()) as conn:
                body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                headers = {k: v for k, v in self.headers.items() if k.lower() != "connection"}
                conn.request(self.command, self.path, body, headers)
                with conn.getresponse() as response:
                    save = self.path.startswith("/service/file/download/save/")
                    if save and self.headers.get("Range"):
                        retries.append((self.headers["Range"], response.status))
                    self.send_response(response.status)
                    for key, value in response.getheaders():
                        if key.lower() not in ("connection", "transfer-encoding", "content-length"):
                            self.send_header(key, value)
                    interrupt = save and response.status == 200 and not cut.is_set()
                    if interrupt:
                        cut.set()
                        data = response.read(512 * 1024)
                    else:
                        data = response.read()
                    self.send_header("Content-Length", response.getheader("Content-Length") or str(len(data)))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(data)
                    self.wfile.flush()

        do_GET = do_POST = forward

    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(f.root / "grpc-test-cert.pem", f.root / "grpc-test-key.pem")
    with process(f.base, f.root), ThreadingHTTPServer((HOST, 0), Loopback) as proxy:
        f.login()
        proxy.socket = tls.wrap_socket(proxy.socket, server_side=True)
        thread = threading.Thread(target=proxy.serve_forever)
        thread.start()
        try:
            script = Path(__file__).resolve().parents[1] / "frontend/tests/file-download.mjs"
            subprocess.run(["node", script, f.origin, f"https://{HOST}:{proxy.server_port}", folder],
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret}, timeout=150, check=True)
            assert cut.is_set()
            print("Observed Range requests after interruption", retries)
        finally:
            proxy.shutdown()
            thread.join(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    exe = args.exe.resolve()
    with tempfile.TemporaryDirectory() as directory:
        exercise(Fixture(Path(directory), exe, exe, args.grpc))
