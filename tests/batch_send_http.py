"""Local HTTPS tests for the sender side of batch upload."""
import base64
import concurrent.futures
from contextlib import closing
import json
import socket
import sqlite3
import ssl
import subprocess
import time
from http.client import HTTPSConnection
from urllib.parse import quote

from batch_send_proxy import verify_proxy
from transfer_socks5 import verify_socks5
from batch_send_legacy import verify_legacy


def encoded(value):
    return base64.b64encode(quote(str(value), safe="").encode()).decode()


def verify_batch_send(executable, root, database, request, connect, auth, password, port, profiles):
    endpoint = "/service/util/batchUploadFiles"
    source = root / "sender sources"
    source.mkdir()
    (source / "empty").touch()
    (source / "sub").mkdir()
    payload = bytes(range(256)) * 5000
    (source / "sub" / "a+b.bin").write_bytes(payload)
    extra = root / "附加.txt"
    extra.write_text("independent", encoding="utf8")
    target = root / "sender output"
    target.mkdir()

    def send(dest_port, index, profile, *, token=None):
        dest = target / str(index)
        body = dict(host=encoded(f"[::1]:{dest_port}"), username=encoded(auth["username"]),
                    token=encoded(auth["Token"] if token is None else token),
                    sourcePath=encoded(json.dumps([str(source), str(extra)])),targetPath=encoded(dest),
                    sessionID=50000+index,method=profile["method"],codec=profile["codec"],
                    level=profile["defaultLevel"])
        try:
            status, _, reply = request(endpoint, body=json.dumps(body), timeout=25)
        except TimeoutError as error:
            raise AssertionError(f"Job {index} timed out; destination exists={dest.exists()}, "
                                 f"received files={sum(p.is_file() for p in dest.rglob('*'))}") from error
        assert status == 200, (status, reply)
        result = json.loads(reply)
        if token is not None:
            assert result["status"] == "fail" and "401" in result["reason"], result
            return
        assert result["status"] == "succeed", (index, profile, result)
        assert (dest / source.name / "sub/a+b.bin").read_bytes() == payload
        assert (dest / source.name / "empty").stat().st_size == 0
        assert (dest / extra.name).read_text(encoding="utf8") == "independent"

    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        list(pool.map(lambda i: send(port, i, profiles[i]), range(6)))
    send(port, 6, profiles[0], token="invalid")
    verify_legacy(root, request, encoded)
    verify_proxy(root, connect, request, port, auth, encoded)
    verify_socks5(root, request, encoded, port, auth, password)
    with socket.socket(socket.AF_INET6) as listener:
        listener.bind(("::1", 0))
        peer_port = listener.getsockname()[1]
    peer_db = root / "receiver.db"
    with closing(sqlite3.connect(database)) as src, closing(sqlite3.connect(peer_db)) as dest:
        src.backup(dest)
    peer = subprocess.Popen([executable, "--listen-address", "::1", "--http-port", str(peer_port),
                             "--threads", "1", "--database-path", peer_db, "--log-file-path", root/"receiver.log"],
                             cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
    try:
        deadline=time.monotonic()+35
        while time.monotonic()<deadline:
            if peer.poll() is not None: raise RuntimeError(f"Receiver exited {peer.returncode}")
            conn = HTTPSConnection("::1", peer_port, context=ssl._create_unverified_context(), timeout=5)
            try:
                conn.request("POST", "/login", json.dumps({"username":auth["username"],"password":password}),
                             {"Content-Type":"application/json"})
                login = json.loads(conn.getresponse().read())
                break
            except (ConnectionRefusedError, ConnectionResetError, TimeoutError):
                time.sleep(0.1)
            finally:
                conn.close()
        else:
            raise RuntimeError("Receiver did not start")
        assert login["loginStatus"] == "success", login
        peer_auth = auth.copy()
        auth = {**auth,"Token":login["Token"]}
        try:
            send(peer_port, 6, profiles[0], token="invalid")
            for i, profile in enumerate(profiles):
                send(peer_port, i+10, profile)
        finally:
            auth = peer_auth
    finally:
        peer.terminate()
        peer.wait(timeout=10)
    print("PASS: batch sender, 23 authenticated two-server archive profiles, six concurrent self-uploads and rejected credentials")
