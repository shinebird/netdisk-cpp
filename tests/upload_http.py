"""Upload checks for the isolated HTTPS server started by download_http.py."""
import base64
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import time
from urllib.parse import quote


def verify_uploads(root, connect, auth):
    directory = root / "uploads" / "目录 +%20"
    endpoint = "/service/file/upload"
    name = "测试 a+b %20.bin"

    def encode(text):
        return base64.b64encode(quote(str(text), safe="").encode("ascii")).decode("ascii")

    def metadata(filename, size, confirmed=False, **overrides):
        return json.dumps(dict(path=encode(directory), fileName=encode(filename),
                               size=size, confirmed=confirmed) | overrides)

    def post(body, info, *, headers=None, path=endpoint, chunked=False):
        conn = connect()
        try:
            fields = {**(auth if headers is None else headers), "info": info}
            conn.request("POST", path, body, fields, encode_chunked=chunked)
            res = conn.getresponse()
            return res.status, res.read()
        finally:
            conn.close()

    def equal(result, expected):
        assert result == expected, (result, expected)

    # Browsers send the raw Blob and a byte count, including for zero-length files.
    data = os.urandom(2 * 1024 * 1024 + 15)
    assert not directory.exists()
    assert post(b"", metadata("unauthorized", 0), headers={})[0] == 401
    assert not directory.exists()
    equal(post(data, metadata(name, len(data))), (200, b"true"))
    target = directory / name
    assert hashlib.sha256(target.read_bytes()).digest() == hashlib.sha256(data).digest()
    equal(post(json.dumps({"path": str(target)}), "", path="/service/file/checkFileExists"), (200, b"true"))
    equal(post(b"new", metadata(name, 3)), (200, b"false"))
    assert target.read_bytes() == data
    equal(post(b"new", metadata(name, "3", "true")), (200, b"true"))
    assert target.read_bytes() == b"new"
    equal(post(b"", metadata("empty", 0)), (200, b"true"))
    assert (directory / "empty").read_bytes() == b""
    equal(post(iter([data[:17], data[17:]]), metadata("chunked", len(data)), chunked=True), (200, b"true"))
    assert (directory / "chunked").read_bytes() == data

    batch = 512 * 1024
    for size in (batch - 1, batch, batch + 1, batch + 377):
        filename = f"boundary-{size}"
        equal(post(data[:size], metadata(filename, size)), (200, b"true"))
        assert (directory / filename).read_bytes() == data[:size]

    # Straddle a batch boundary inside a chunk, then reuse this exact TLS connection.
    conn = connect()
    try:
        size = 2 * batch + 377
        chunks = (data[:batch - 3], data[batch - 3:batch + 11], data[batch + 11:size])
        conn.request("POST", endpoint, iter(chunks), {**auth, "info": metadata("batches", size)},
                     encode_chunked=True)
        sock = conn.sock
        res = conn.getresponse()
        equal((res.status, res.read()), (200, b"true"))
        assert (directory / "batches").read_bytes() == data[:size]
        conn.request("POST", endpoint, b"next", {**auth, "info": metadata("reused", 4)})
        res = conn.getresponse()
        equal((res.status, res.read()), (200, b"true"))
        assert sock is not None and conn.sock is sock
        assert (directory / "reused").read_bytes() == b"next"
    finally:
        conn.close()

    assert post(b"ab", metadata(name, 3, True))[0] == 400
    assert post(iter([b"ab"]), metadata(name, 3, True), chunked=True)[0] == 400
    assert post(iter([b"abc"]), metadata(name, 2, True), chunked=True)[0] == 413
    for invalid in ("{}", "bad", metadata("", 0), metadata("x", -1), metadata("x", 0, fileName="!")):
        assert post(b"", invalid)[0] == 400
    assert target.read_bytes() == b"new"

    # Observe the two racing uploads at the same point, after headers and before publication.
    def begin(filename, length, confirmed=False):
        conn = connect()
        conn.putrequest("POST", endpoint)
        for key, value in auth.items():
            conn.putheader(key, value)
        conn.putheader("info", metadata(filename, length, confirmed))
        conn.putheader("Content-Length", str(length))
        conn.putheader("Expect", "100-continue")
        conn.endheaders()
        reader = conn.sock.makefile("rb")
        assert reader.readline().split()[1] == b"100"
        while (line := reader.readline()) != b"\r\n":
            assert line, "Server closed during 100 Continue"
        reader.close()
        return conn

    def finish(pair):
        conn, payload = pair
        try:
            conn.send(payload)
            res = conn.getresponse()
            assert res.status == 200
            return res.read()
        finally:
            conn.close()

    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [(begin("race", 1), b"a"), (begin("race", 1), b"b")]
        outcomes = list(pool.map(finish, jobs))
    equal(sorted(outcomes), [b"false", b"true"])
    equal((directory / "race").read_bytes(), jobs[outcomes.index(b"true")][1])

    for size, partial in ((100000, b"partial"), (batch + 377, data[:batch + 376])):
        conn = begin(name, size, True)
        try:
            conn.send(partial)
        finally:
            conn.close()
        deadline = time.monotonic() + 5
        while list(directory.glob("*.upload")) and time.monotonic() < deadline:
            time.sleep(0.02)
        assert not list(directory.glob("*.upload")) and target.read_bytes() == b"new"
    assert post(b"x", metadata("child", 1, path=encode(target)))[0] == 500
    assert target.read_bytes() == b"new"

    # Send chunk metadata, a trailer and the next request through one connection.
    def head(filename, size, framing):
        lines = [f"POST {endpoint} HTTP/1.1", "Host: localhost", framing,
                 "info: " + metadata(filename, size)] + [f"{k}: {v}" for k, v in auth.items()]
        return ("\r\n".join(lines) + "\r\n\r\n").encode("ascii")

    conn = connect()
    try:
        conn.connect()
        conn.sock.sendall(head("pipeline", 3, "Transfer-Encoding: chunked") +
                          b"1\r\na\r\n2\r\nbc\r\n0\r\nX-End: yes\r\n\r\n" +
                          head("after", 1, "Content-Length: 1") + b"z")
        with conn.sock.makefile("rb") as stream:
            for _ in range(2):
                assert stream.readline().split()[1] == b"200"
                fields = {}
                while (line := stream.readline()) not in (b"\r\n", b""):
                    key, value = line.split(b":", 1)
                    fields[key.lower()] = value.strip()
                equal(stream.read(int(fields[b"content-length"])), b"true")
    finally:
        conn.close()
    equal((directory / "pipeline").read_bytes(), b"abc")
    equal((directory / "after").read_bytes(), b"z")

    # Only the upload route accepts bodies exceeding the ordinary route limit.
    conn = connect()
    try:
        conn.putrequest("POST", "/service/file/checkFileExists")
        for key, value in auth.items():
            conn.putheader(key, value)
        conn.putheader("Content-Length", str(len(data)))
        conn.endheaders()
        assert conn.getresponse().status == 413
    finally:
        conn.close()
    conn = connect()
    try:
        conn.putrequest("POST", "/service/file/checkFileExists")
        for key, value in auth.items():
            conn.putheader(key, value)
        conn.putheader("Transfer-Encoding", "chunked")
        conn.endheaders()
        # Beast rejects the declared chunk length before accepting the payload.
        conn.send(f"{len(data):x}\r\n".encode("ascii"))
        assert conn.getresponse().status == 413
    finally:
        conn.close()
    print("PASS: upload bytes, confirmation, conflicts, interruption, four HTTP framing/limit cases and keep-alive")
