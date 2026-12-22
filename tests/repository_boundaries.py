"""Check direct dependencies on repository implementations in production sources."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
CONCRETE = re.compile(
    r'#\s*include\s*[<"][^>"]*(?:repository/(?:sqlite|memory)/|SQLiteCpp/|sqlite3\.h)'
    r'|\brepository::(?:database::)?(?:memory|sqlite)\b|\bSQLite::|\bsqlite3_\w+'
    r'|\bNETDISK_REPOSITORY_DATABASE_\w+|\bNetdisk::(?:Repository|Repoistory)::(?:Memory|SQLite)\b'
)


def sources():
    for parent in ("include/netdisk-cpp", "lib", "tools/netdisk"):
        root = ROOT / parent
        for path in root.rglob("*"):
            if path.name != "CMakeLists.txt" and path.suffix not in (".hpp", ".cpp", ".h"):
                continue
            parts = path.relative_to(root).parts
            if parts[0] == "repository" and parts[1] != "generic":
                continue
            yield path


if __name__ == "__main__":
    failures = []
    for file in sources():
        for number, line in enumerate(file.read_text(encoding="utf8").splitlines(), 1):
            match = CONCRETE.search(line.partition("//")[0])
            if match:
                failures.append(f"{file.relative_to(ROOT)}:{number} {match.group()}")
    if failures:
        raise SystemExit("\n".join(failures))
    print("PASS repository implementation dependencies")
