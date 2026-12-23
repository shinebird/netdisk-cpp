"""Check the embedded file manager and native clients against one loopback TLS server."""
import argparse
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile
import zipfile

from native_files import Files
from server import process


def run(root, exe, grpc):
    f = Files(root, exe, exe, grpc)
    folder = root / "网页目录"
    folder.mkdir()
    for i in range(10000):
        (folder / f"文档{i}.txt").touch()
    small = root / "属性"
    small.mkdir()
    (small / "空目录").mkdir()
    thousand = small / "千项"
    thousand.mkdir()
    for i in range(1000):
        (thousand / f"条目{i}").touch()
    (small / "普通文件.txt").write_text("test", encoding="utf-8")
    (small / "另一个.txt").touch()
    tree = root / "名称搜索"
    for name in ("Report A", "Report B"):
        nested = tree / name
        nested.mkdir(parents=True)
        (nested / "Report.txt").write_bytes(name.encode() + b"x" * 377)
    for i in range(215):
        (tree / "Report A" / f"Doc{i}.TXT").touch()
    links = root / "link-ui"
    links.mkdir()
    body = links / "实际文件"
    body.write_bytes(b"n" * 377)
    (links / "alias").symlink_to(body.name)
    (links / "hard").hardlink_to(body)
    (links / "copy").write_bytes(body.read_bytes())
    with process(f.base, root):
        f.login()
        rows = f.run("ls", "--path", folder)
        assert len(rows) == 10000
        if grpc:
            other = f.run("ls", "--path", folder, protocol="grpc")
            assert len(other) == len(rows)
            assert {r["fileName"]: r for r in other} == {r["fileName"]: r for r in rows}
        expected = root / "expected.json"
        expected.write_text(json.dumps(rows, ensure_ascii=False), encoding="utf-8")
        scripts = Path(__file__).resolve().parents[1] / "frontend" / "tests"
        for script, args in [("file-links.mjs", [links, root / "linked.tar"]),
                             ("file-search.mjs", [tree, folder, root / "tree.zip"]),
                             ("file-list.mjs", [folder, small, expected]), ("entry-pages.mjs", [])]:
            subprocess.run(["node", scripts / script, f.origin, "user", *args],
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret}, check=True, timeout=240)
        with tarfile.open(root / "linked.tar") as archive:
            assert set(archive.getnames()) == {"alias", body.name}
            assert archive.getmember("alias").issym() and archive.getmember("alias").linkname == body.name
            assert archive.extractfile(body.name).read() == body.read_bytes()
        with zipfile.ZipFile(root / "tree.zip") as archive:
            assert sorted(archive.namelist()) == ["Report A/Report.txt", "Report B/Report.txt"]
            for name in archive.namelist():
                assert archive.read(name) == (tree / name).read_bytes()
        print("PASS recursive search ZIP, distinct contents and relative paths")
        for count in (1, 2, 100, 1000, 10000):
            names = (["空目录/"] if count == 1 else ["文档0.txt", "文档9999.txt"] if count == 2
                     else [f"文档{i}.txt" for i in range(count)])
            with zipfile.ZipFile(f"{expected}.{count}.zip") as archive:
                assert sorted(archive.namelist()) == sorted(names), count
                assert archive.testzip() is None
        print("PASS browser ZIP contents at 1, 2, 100, 1000 and 10000 entries")
        with tarfile.open(f"{expected}.2.tar") as archive:
            assert sorted(archive.getnames()) == sorted(["空目录", "普通文件.txt"])
            assert archive.getmember("空目录").isdir()
            with archive.extractfile("普通文件.txt") as file:
                assert file.read() == b"test"
        print("PASS browser TAR with mixed directory and file selection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="page-") as directory:
        run(Path(directory), args.exe.resolve(), args.grpc)
