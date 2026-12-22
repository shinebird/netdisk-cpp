"""Relative archive selection on real loopback TLS servers, including older binaries."""
import argparse
from contextlib import closing
from io import BytesIO
import json
from pathlib import Path
import sys
import tempfile
import zipfile

from native_archive_download import ENDPOINT, MIB, sha
from native_download import Downloads
from native_files import file_service
from server import process


def selection(base, *paths):
    return {"tree": {"basePath": str(base), "paths": list(map(str, paths))}}


def http(f, auth, cases, good, expected):
    with closing(f.connect()) as conn:
        conn.request("GET", "/service/capabilities", headers=auth)
        caps = json.loads(conn.getresponse().read())
        assert caps["archiveTree"] == {"version": 1, "maxSelections": 10000, "maxRequestBytes": MIB}
    for data, code in cases + [(good, 200)]:
        body = json.dumps(data, ensure_ascii=False, separators=(",", ":")).encode()
        if code == 200:
            body = body.ljust(MIB)
        with closing(f.connect()) as conn:
            # Oversize requests are refused from Content-Length before any body is read.
            headers = {**auth, "Content-Type": "application/json", "Content-Length": str(len(body))}
            conn.request("POST", ENDPOINT, b"" if len(body) > MIB else body, headers)
            response = conn.getresponse()
            assert response.status == code, (code, response.status, str(data)[:200])
            if code == 200:
                assert response.getheader("Netdisk-Archive-Layout") == "relative"
                verify(response.read(), expected)
    print("PASS HTTPS tree selection, containment, conflicts and exact size limits")


def verify(payload, expected):
    with zipfile.ZipFile(BytesIO(payload)) as archive:
        assert sorted(archive.namelist()) == sorted(expected), archive.namelist()
        for name, value in expected.items():
            assert archive.read(name) == value


def rpc(f, auth, cases, good, expected):
    import grpc
    from google.protobuf import message_factory

    service = file_service(f)
    method = service.methods_by_name["DownloadArchive"]
    message = message_factory.GetMessageClass(method.input_type)
    response = message_factory.GetMessageClass(method.output_type)
    codes = {400: grpc.StatusCode.INVALID_ARGUMENT, 403: grpc.StatusCode.PERMISSION_DENIED,
             404: grpc.StatusCode.NOT_FOUND, 409: grpc.StatusCode.ALREADY_EXISTS,
             413: grpc.StatusCode.RESOURCE_EXHAUSTED}
    metadata = (("authorization", "Bearer " + auth["Token"]),)
    credentials = grpc.ssl_channel_credentials(Path(f.env["SSL_CERT_FILE"]).read_bytes())
    with grpc.secure_channel(f"127.0.0.1:{f.rpc}", credentials) as channel:
        call = channel.unary_stream("/" + service.full_name + "/DownloadArchive",
                                    request_serializer=message.SerializeToString,
                                    response_deserializer=response.FromString)
        for data, code in cases + [(good, 200)]:
            tree = data["tree"]
            request = message(tree=dict(base_path=tree["basePath"], paths=tree["paths"]),
                              paths=data.get("paths", []))
            try:
                result = list(call(request, metadata=metadata, timeout=60))
            except grpc.RpcError as error:
                assert error.code() == codes.get(code), (code, error, str(data)[:200])
                continue
            assert code == 200 and result[0].header.relative_paths
            verify(b"".join(part.chunk.data for part in result[1:]), expected)
    print("PASS gRPC tree status mapping, layout acknowledgement and contents")


def native(f, protocol, base, first, second, empty):
    args = ("download", "--archive", "--relative-to", base, "--source", first)
    for extra in [("--source", first.parent), ("--source", base), ("--source", f.root / "missing")]:
        f.call(*args, *extra, protocol=protocol, error=True)
    assert not list(f.destination.iterdir())
    with tempfile.TemporaryDirectory(dir=f.root) as out:
        original = f.destination
        f.destination = Path(out)
        try:
            result, = f.call(*args, "--extract", "--source", second, "--source", empty,
                             protocol=protocol)
            assert result["state"] == "EXTRACTED"
            for source in first, second:
                assert sha(f.destination / source.relative_to(base)) == sha(source)
            assert (f.destination / empty.relative_to(base)).is_dir()
        finally:
            f.destination = original
    print("PASS CLI relative extraction and rejection before publication", protocol)


def run(f, grpc):
    base = f.root / "资料"
    first, second = [base / name / "报告.txt" for name in ("甲", "乙")]
    for item in (first, second):
        item.parent.mkdir(parents=True)
        item.write_bytes(item.parent.name.encode() + b"x" * 377)
    empty = base / "乙" / "空目录"
    empty.mkdir()
    hidden = first.parent / ".netdisk-upload-hidden.part"
    hidden.write_bytes(b"hidden")
    sibling = f.root / "资料备份"
    sibling.mkdir()
    outside = sibling / "报告.txt"
    outside.write_bytes(b"outside")
    link = first.parent / "link"
    if sys.platform == "win32":
        import _winapi
        _winapi.CreateJunction(str(sibling), str(link))
    else:
        link.symlink_to(sibling, target_is_directory=True)
    expected = {"甲/": b"", "甲/报告.txt": first.read_bytes(),
                "乙/报告.txt": second.read_bytes(), "乙/空目录/": b""}
    good = selection(base, second.as_posix(), first.parent, empty, second)
    cases = [(selection(base), 400), (selection(base, base), 400),
             (selection(base, "relative"), 400), (selection("root", first), 400),
             (selection(first, first), 400), (selection(base, str(first) + "\0"), 400),
             (selection(base, first.parent / ".." / "乙"), 400),
             (selection(base, first, first.parent), 409),
             (selection(base, first.parent, first), 409),
             (selection(base, hidden), 403), (selection(base, link / outside.name), 403),
             (selection(link, link / outside.name), 403), (selection(base, outside), 403),
             (selection(base, first, base / "absent"), 404),
             ({**good, "paths": [str(first)]}, 400),
             (selection(base, *(["x"] * 10001)), 413), (selection(base, "x" * MIB), 413)]
    if sys.platform == "win32":
        cases.append((selection(base, "Z:/outside"), 403))
        good["tree"]["paths"].append(str(second).upper())
    headers = [({"paths": [], **good}, 400), ({"tree": None}, 400),
               ({"tree": {**good["tree"], "alias": "bad"}}, 400),
               ({"tree": {"basePath": str(base)}}, 400)]
    with process(f.base, f.root):
        auth = f.login()
        http(f, auth, cases + headers, good, expected)
        if grpc:
            rpc(f, auth, cases, good, expected)
        for protocol in (["http", "grpc"] if grpc else ["http"]):
            native(f, protocol, base, first, second, empty)
        f.call("download", "--relative-to", base, "--source", first, error=True)
        f.call("download", "--archive", "--extract", "--relative-to", base,
               "--source", f.origin + "/direct", error=True)
        # Count explicit selections before deduplication. The parent directory may be long.
        short = f.root / "x"
        short.write_bytes(b"one")
        boundary = selection(f.root, *([short] * 10000))
        if len(json.dumps(boundary, separators=(",", ":")).encode()) <= MIB:
            http(f, auth, [], boundary, {"x": b"one"})
            if grpc:
                rpc(f, auth, [], boundary, {"x": b"one"})


def compatibility(exe, old, grpc):
    for server, client in ((old, exe), (exe, old)):
        with tempfile.TemporaryDirectory() as temp:
            f = Downloads(Path(temp), server, client, grpc)
            source = f.root / "old.txt"
            source.write_bytes(b"flat")
            with process(f.base, f.root):
                for protocol in (["http", "grpc"] if grpc else ["http"]):
                    args = ("download", "--archive", "--source", source)
                    if server == old:
                        f.call(*args, "--relative-to", f.root, protocol=protocol, error=True)
                        assert not list(f.destination.iterdir())
                    row, = f.call(*args, protocol=protocol)
                    archive = Path(row["path"])
                    verify(archive.read_bytes(), {"old.txt": b"flat"})
                    archive.unlink()
        print("PASS old server" if server == old else "PASS old client", "flat interoperability")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    binary = args.exe.resolve()
    with tempfile.TemporaryDirectory() as folder:
        run(Downloads(Path(folder), binary, binary, args.grpc), args.grpc)
    if args.previous:
        compatibility(binary, args.previous.resolve(), args.grpc)
