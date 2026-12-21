"""Check the embedded file manager and native clients against one loopback TLS server."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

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
        for script, args in [("file-list.mjs", [folder, small, expected]), ("entry-pages.mjs", [])]:
            subprocess.run(["node", scripts / script, f.origin, "user", *args],
                           env={**f.env, "NETDISK_TEST_PASSWORD": f.secret}, check=True, timeout=240)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--grpc", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="netdisk-file-page-") as directory:
        run(Path(directory), args.exe.resolve(), args.grpc)
