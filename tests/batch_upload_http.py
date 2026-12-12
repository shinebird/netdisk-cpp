"""Batch archive receiver checks for the isolated loopback HTTPS server."""
import base64
from concurrent.futures import ThreadPoolExecutor
import io
import os
import tarfile
import time
from urllib.parse import quote
import zipfile


ENDPOINT = "/service/file/batchUploadFiles"


def headers(destination, method):
    encoded = quote(str(destination), safe="~!*'()")
    return {"targetPath": base64.b64encode(encoded.encode("ascii")).decode("ascii"),
            "method": method}


def tar(entries):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.GNU_FORMAT) as archive:
        for name, data in entries:
            info = tarfile.TarInfo(name)
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


def verify_batch_uploads(root, request, connect, auth):
    destination = root / "batch upload +%20"
    fields = headers(destination, "tar")
    data = os.urandom(2 * 1024 * 1024 + 13)
    archive = tar([("first.txt", b"first"), ("folder/data", data)])
    for invalid in ({"method": "tar"}, {"targetPath": "!", "method": "tar"},
                    {"targetPath": fields["targetPath"]}, {**fields, "method": "unknown"}):
        assert request(ENDPOINT, invalid, b"")[0] == 400, invalid
    assert request(ENDPOINT, {**fields, "username": "", "Token": ""}, b"")[0] == 401
    assert not destination.exists()
    assert request(ENDPOINT, fields, b"not an archive")[0] == 400
    assert request(ENDPOINT, {**fields, "method": "zip"}, archive)[0] == 400
    assert not (destination / "first.txt").exists()
    # A complete HTTP message can still carry an incomplete archive.
    assert request(ENDPOINT, fields, archive[:300000])[0] == 400
    assert (destination / "first.txt").read_bytes() == b"first"

    # Split HTTP chunks across tar headers. Padding after the tar end must be
    # consumed before the next request on this same TLS connection.
    conn = connect()
    try:
        conn.request("POST", ENDPOINT, iter([archive[:3], archive[3:], bytes(2 * 1024 * 1024)]),
                     {**auth, **fields, "remoteId": "42"}, encode_chunked=True)
        response = conn.getresponse()
        assert response.status == 200 and response.read() == b""
        sock = conn.sock
        assert sock is not None
        conn.request("GET", "/service/capabilities", headers=auth)
        response = conn.getresponse()
        assert conn.sock is sock and response.status == 200 and response.read()
    finally:
        conn.close()
    assert (destination / "folder/data").read_bytes() == data

    # Like the Java sender, write ZIP64 to a non-seekable stream, with a data descriptor.
    class SequentialZip(io.BytesIO):
        def seek(self, *args):
            raise io.UnsupportedOperation("sequential stream")

    stream = SequentialZip()
    with zipfile.ZipFile(stream, "w", compression=zipfile.ZIP_DEFLATED) as zipped:
        with zipped.open("原始名称.bin", "w", force_zip64=True) as member:
            member.write(data)
    status, _, reply = request(ENDPOINT, headers(destination, "zip"), stream.getvalue())
    assert (status, reply) == (200, b"")
    assert (destination / "原始名称.bin").read_bytes() == data

    duplicate = tar([("first.txt", b"older"), ("first.txt", b"last"), ("原始名称.txt", b"utf8")])
    assert request(ENDPOINT, fields, duplicate)[0] == 200
    assert (destination / "first.txt").read_bytes() == b"last"
    assert (destination / "原始名称.txt").read_bytes() == b"utf8"
    assert (destination / "folder/data").read_bytes() == data
    conflict = tar([("first.txt", b"updated"), ("folder", b"file")])
    assert request(ENDPOINT, fields, conflict)[0] == 409
    assert (destination / "first.txt").read_bytes() == b"updated"
    assert (destination / "folder/data").read_bytes() == data

    def concurrent_upload(index):
        body = tar([(f"parallel/{index}", str(index).encode())])
        return request(ENDPOINT, fields, body)[0]

    with ThreadPoolExecutor(6) as pool:
        assert list(pool.map(concurrent_upload, range(6))) == [200] * 6
    for index in range(6):
        assert (destination / "parallel" / str(index)).read_bytes() == str(index).encode()

    partial = root / "interrupted batch"
    conn = connect()
    try:
        conn.putrequest("POST", ENDPOINT)
        for key, value in {**auth, **headers(partial, "tar"), "Expect": "100-continue",
                           "Content-Length": str(len(archive))}.items():
            conn.putheader(key, value)
        conn.endheaders()
        with conn.sock.makefile("rb") as reader:
            assert reader.readline().split()[1] == b"100"
            while (line := reader.readline()) != b"\r\n":
                assert line
        conn.send(archive[:300000])
        deadline = time.monotonic() + 10
        current_file = partial / "folder/data"
        while time.monotonic() < deadline:
            if current_file.is_file():
                break
            time.sleep(0.02)
        else:
            raise AssertionError("No partial file appeared while the HTTP body was open")
        assert (partial / "first.txt").read_bytes() == b"first"
    finally:
        conn.close()
    assert request(ENDPOINT, headers(partial, "tar"), duplicate)[0] == 200
    assert (partial / "first.txt").read_bytes() == b"last"
    saved = (partial / "folder/data").read_bytes()
    assert 0 < len(saved) < len(data) and data.startswith(saved)
    print("PASS: batch receive, overwrite, conflicts, concurrent extraction, chunks, keep-alive, "
          "100 Continue, truncated input and directly written partial files")
