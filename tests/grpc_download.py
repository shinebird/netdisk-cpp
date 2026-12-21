"""Compare native gRPC downloads with HTTPS and the original private fixtures."""
import base64
from contextlib import closing
from hashlib import sha256
import json
import os
from urllib.parse import quote, urlencode


def sparse_file(path):
    # Only write around the 32-bit boundary. Explicitly mark the Windows file
    # sparse before seeking so the test never needs four GiB of physical space.
    boundary = 1 << 32
    with path.open("wb") as output:
        if os.name == "nt":
            import ctypes
            import msvcrt
            handle = ctypes.c_void_p(msvcrt.get_osfhandle(output.fileno()))
            returned = ctypes.c_ulong()
            if not ctypes.windll.kernel32.DeviceIoControl(
                    handle, 0x900C4, None, 0, None, 0, ctypes.byref(returned), None):
                raise ctypes.WinError()
        output.seek(boundary - 13)
        output.write(os.urandom(1024))
    return path


def compare_downloads(root, connect, user_token, admin_token, verify, uploaded=()):
    source = root / "download.bin"
    size = source.stat().st_size
    sparse = sparse_file(root / "sparse.bin")
    boundary = 1 << 32
    maximum = (1 << 64) - 1
    cases = []
    references = []

    def case(path, offset, length, **selection):
        headers = {"username": "user", "Token": user_token, "Netdisk-Download": "file-v1"}
        if "first" in selection:
            headers["Range"] = f"bytes={selection['first']}-{selection.get('last', '')}"
        elif "suffix" in selection:
            headers["Range"] = f"bytes=-{selection['suffix']}"
        encoded = base64.b64encode(quote(str(path), safe="").encode()).decode()
        with closing(connect()) as conn:
            conn.request("GET", "/service/file/download?" + urlencode({"path": encoded}), headers=headers)
            response = conn.getresponse()
            assert response.status == (206 if selection else 200), (selection, response.status)
            if selection:
                assert response.getheader("Content-Range") == (
                    f"bytes {offset}-{offset + length - 1}/{path.stat().st_size}")
            assert int(response.getheader("Content-Length")) == length
            version = response.getheader("Netdisk-File-Version")
            assert version and len(version) == 64
            data = response.read()
        with path.open("rb") as reader:
            reader.seek(offset)
            assert data == reader.read(length)
        cases.append(dict(path=path.as_posix(), offset=offset, length=length,
                          size=path.stat().st_size, version=version, **selection))
        references.append(data)

    case(source, 0, size)
    for path in uploaded:
        case(path, 0, size)
    case(root / "files" / "zero", 0, 0)
    case(root / "files" / "中文 +%20.txt", 0, 7)
    case(source, 0, 1, first=0, last=0)
    case(source, 17, 262144 + 377, first=17, last=17 + 262144 + 376)
    case(source, size - 377, 377, first=size - 377)
    case(source, size - 1, 1, first=size - 1, last=maximum)
    case(source, size - 377, 377, suffix=377)
    case(source, 0, size, suffix=maximum)
    case(sparse, boundary - 32, 97, first=boundary - 32, last=boundary + 64)
    case(sparse, boundary + 53, 377, first=boundary + 53, last=boundary + 429)
    (root / "downloads.json").write_text(json.dumps(cases), encoding="utf-8")

    for token in (user_token, admin_token):
        verify(("download", token))
        for index, reference in enumerate(references):
            result = (root / f"grpc-{index}.bin").read_bytes()
            assert result == reference and sha256(result).digest() == sha256(reference).digest(), index
        resumed = (root / "resumed.bin").read_bytes()
        assert resumed == references[0] and sha256(resumed).digest() == sha256(references[0]).digest()
    print("PASS HTTPS/gRPC byte and SHA-256 comparisons for both roles,", len(cases),
          "cases including sparse >4 GiB, plus cancellation and resume")
