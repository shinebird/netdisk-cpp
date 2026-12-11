"""Exercise the real transfer client against a loopback SOCKS5 server."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import select
import socket
import socketserver
import tarfile
from threading import Thread
from urllib.parse import urlencode


@contextmanager
def serving(server):
    with server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server.server_address[1]
        finally:
            server.shutdown()
            thread.join()


class SocksServer(socketserver.ThreadingTCPServer):
    daemon_threads = True

    def __init__(self, routes, credentials=None):
        super().__init__(("127.0.0.1", 0), SocksHandler)
        self.routes = routes
        self.credentials = credentials
        self.targets = []


class SocksHandler(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(8)
        method = 2 if self.server.credentials else 0
        assert self.rfile.read(3) == bytes((5, 1, method))
        self.wfile.write(bytes((5, method)))
        if method == 2:
            assert self.rfile.read(1) == bytes([1])
            credentials = tuple(self.rfile.read(self.rfile.read(1)[0]) for _ in range(2))
            accepted = credentials == self.server.credentials
            self.wfile.write(bytes((1, 0 if accepted else 1)))
            if not accepted:
                return
        assert self.rfile.read(3) == bytes((5, 1, 0))
        kind = self.rfile.read(1)[0]
        if kind == 3:
            host = self.rfile.read(self.rfile.read(1)[0]).decode("ascii")
            bound = bytes((3, 3)) + b"bnd"
        else:
            family, size = {1: (socket.AF_INET, 4), 4: (socket.AF_INET6, 16)}[kind]
            host = socket.inet_ntop(family, self.rfile.read(size))
            bound = bytes([kind]) + bytes(size)
        target = host, int.from_bytes(self.rfile.read(2), "big")
        self.server.targets.append(target)
        route = self.server.routes.get(target)
        if not route:
            self.wfile.write(bytes((5, 2, 0, 1)) + bytes(6))
            return
        with socket.create_connection(route, timeout=8) as peer:
            self.wfile.write(bytes((5, 0, 0)) + bound + bytes(2))
            while True:
                readable, _, _ = select.select([self.connection, peer], [], [], 8)
                if not readable:
                    return
                for stream in readable:
                    try:
                        data = stream.recv(65536)
                        if not data:
                            return
                        (peer if stream is self.connection else self.connection).sendall(data)
                    except OSError:
                        return


def verify_socks5(root, request, encoded, port, auth, password):
    def post(endpoint, body):
        status, _, data = request("/service/util/" + endpoint, body=json.dumps(body))
        assert status == 200, (status, data)
        return json.loads(data)

    peer = "receiver.invalid", port
    source = root / "socks-payload.bin"
    source.write_bytes(bytes(range(253)) * 4096)
    uploaded = root / "socks-uploaded"
    proxy = SocksServer({peer: ("::1", port)}, (b"transfer", b"secret"))
    with serving(proxy) as proxy_port:
        options = dict(proxyHostName="127.0.0.1", proxyPort=proxy_port, proxyType="socks5",
                       proxyUsername="transfer", proxyPassword="secret")
        login = dict(options, host=f"{peer[0]}:{port}", username=auth["username"],
                     password=password, queryCapabilities=True)
        code, _, _ = request("/service/util/loginUploadPeer", {"username": "", "Token": ""},
                             body=json.dumps(login))
        assert code in (401, 403) and not proxy.targets
        failed = post("loginUploadPeer", dict(login, proxyPassword="incorrect"))
        assert failed == {"status": "fail", "reason": "SOCKS5 authentication failed"}, failed
        assert not proxy.targets
        result = post("loginUploadPeer", login)
        assert result["loginStatus"] == "success" and result["capabilities"]["socks5Proxy"]
        assert proxy.targets == [peer, peer]
        body = dict(options, host=encoded(login["host"]), username=encoded(auth["username"]),
                    token=encoded(result["Token"]), sourcePath=encoded(json.dumps([str(source)])),
                    targetPath=encoded(uploaded), sessionID=85001, method="tar", level=0)
        result = post("batchUploadFiles", body)
        assert result == {"status": "succeed"}, result
        assert (uploaded / source.name).read_bytes() == source.read_bytes()
        assert len(proxy.targets) >= 5 and set(proxy.targets) == {peer}
        connections = len(proxy.targets)
        query = urlencode(dict(path=encoded(source), useZip="true", compressMethod="zip",
                               username=auth["username"], token=auth["Token"]))
        url = f"https://{peer[0]}:{port}/service/file/download?{query}"
        dest = root / "socks-https"
        result = post("downloadAndExtract", dict(options, URL=encoded(url), outPath=encoded(dest),
                                                 sessionID=85003))
        assert result == {"status": "succeed"}, result
        assert (dest / source.name).read_bytes() == source.read_bytes()
        assert proxy.targets[connections:] == [peer]

    content = io.BytesIO()
    with tarfile.open(fileobj=content, mode="w") as archive:
        archive.add(source, arcname=source.name)
    paths = []

    class Origin(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            paths.append(self.path)
            if self.path == "/start":
                self.send_response(302)
                self.send_header("Location", f"http://127.0.0.1:{self.server.server_port}/archive")
                self.end_headers()
            elif self.path == "/archive":
                self.send_response(200)
                self.send_header("Content-Length", str(len(content.getbuffer())))
                self.end_headers()
                self.wfile.write(content.getvalue())
            else:
                self.send_error(404)

    with serving(ThreadingHTTPServer(("127.0.0.1", 0), Origin)) as origin_port:
        origin = "127.0.0.1", origin_port
        ipv6 = "::1", origin_port
        proxy = SocksServer({ipv6: origin, origin: origin})
        with serving(proxy) as proxy_port:
            dest = root / "socks-extracted"
            body = dict(proxyHostName="127.0.0.1", proxyPort=proxy_port, proxyType="socks5",
                        URL=encoded(f"http://[::1]:{origin_port}/start"),
                        outPath=encoded(dest), sessionID=85002)
            result = post("downloadAndExtract", body)
            assert result == {"status": "succeed"}, result
            assert (dest / source.name).read_bytes() == source.read_bytes()
            assert paths == ["/start", "/archive"] and proxy.targets == [ipv6, origin]
            proxy.routes.pop(origin)
            result = post("downloadAndExtract", dict(body, URL=encoded(f"http://127.0.0.1:{origin_port}/archive")))
            assert result["status"] == "fail" and "SOCKS5 CONNECT rejected" in result["reason"], result
            assert paths == ["/start", "/archive"]
    print("PASS: SOCKS5 login, capabilities, receipt channel, upload, redirected download and proxy failures")
