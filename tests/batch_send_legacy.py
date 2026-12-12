"""Verify the Java receiver wire format against a loopback HTTPS peer."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import ssl
import subprocess
import tarfile
from threading import Thread
import zipfile


def verify_legacy(root, request, encoded):
    file = root / "legacy source+.txt"
    seen = []

    class Receiver(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            assert self.path == "/service/capabilities"
            self.send_error(404)

        def do_POST(self):
            assert self.path == "/service/file/batchUploadFiles"
            method = self.headers["method"]
            assert self.headers["Transfer-Encoding"] == "chunked"
            assert self.headers["targetPath"] == encoded(root / "legacy target")
            assert self.headers["username"] == "legacy" and self.headers["Token"] == "remote-token"
            assert "remoteId" not in self.headers
            archive = bytearray()
            while size := int(self.rfile.readline().strip(), 16):
                archive.extend(self.rfile.read(size))
                assert self.rfile.read(2) == b"\r\n"
            assert self.rfile.readline() == b"\r\n"
            if method == "zip":
                with zipfile.ZipFile(io.BytesIO(archive)) as reader:
                    assert reader.read(file.name) == file.read_bytes()
                    assert reader.getinfo(file.name).compress_type == zipfile.ZIP_DEFLATED
            elif method != "zstd":
                with tarfile.open(fileobj=io.BytesIO(archive),mode="r:*") as reader:
                    assert reader.extractfile(file.name).read() == file.read_bytes()
            if classpath := os.environ.get("NETDISK_JAVA_CLASSPATH"):
                sample = root / "legacy.archive"
                sample.write_bytes(archive)
                subprocess.run(["java","-cp",classpath,str(Path(__file__).with_name("LegacyUploadArchive.java")),
                                method,sample,file],check=True,timeout=30,capture_output=True)
            seen.append(method)
            self.send_response(409 if len(seen) == 7 else 200)
            self.send_header("Content-Length", "0")
            self.end_headers()

    cert, key = root/"peer.crt", root/"peer.key"
    conf = root/"peer.cnf"
    conf.write_text("[req]\ndistinguished_name=dn\n[dn]\n",encoding="ascii")
    subprocess.run(["openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1",
                    "-config", conf,"-subj","/CN=localhost","-keyout",key,"-out",cert],
                   check=True,capture_output=True,timeout=20)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert,key)
    with ThreadingHTTPServer(("127.0.0.1",0),Receiver) as peer:
        peer.socket = ctx.wrap_socket(peer.socket,server_side=True)
        serving = Thread(target=peer.serve_forever, daemon=True)
        serving.start()
        try:
            data = dict(host=encoded(f"127.0.0.1:{peer.server_port}"),username=encoded("legacy"),
                        token=encoded("remote-token"),targetPath=encoded(root/"legacy target"),
                        sourcePath=encoded(json.dumps([str(file)])),method="zip",level="6",sessionID=9271)
            def send():
                status, _, body = request("/service/util/batchUploadFiles",body=json.dumps(data))
                assert status == 200
                return json.loads(body)
            for method in ("zip","tar","xz","gzip","bzip2","zstd"):
                # Exercise multiple full tar blocks and a short final block.
                file.write_bytes(os.urandom(2 * 1024 * 1024 + 317) if method == "tar" else b"batch sender")
                data.update(method=method,level="0" if method=="tar" else "6")
                assert send() == {"status":"succeed"}, method
            failure = send()
            assert failure == {"status":"fail","reason":"HTTP 409"}, failure
            data.update(method="7z",codec="zstd",level=2)
            assert send() == {"status":"fail","reason":"Unsupported archive"}
            assert seen == ["zip","tar","xz","gzip","bzip2","zstd","zstd"]
        finally:
            peer.shutdown()
            serving.join()
    print("PASS: legacy receiver headers, chunked ZIP, remote HTTP error and unsupported codec")
