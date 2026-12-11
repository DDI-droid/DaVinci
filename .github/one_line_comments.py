"""Fails when any comment in the repo's own files runs past one line."""
import subprocess
import sys
from pathlib import Path

SLASH = {".cpp", ".hpp", ".h", ".c", ".cc", ".mm", ".m", ".slang", ".swift", ".metal", ".glsl", ".hlsl"}
HASH = {".cmake", ".py", ".sh", ".yml", ".yaml", ".toml"}
SKIP = ("third_party/",)


def comment_mark(path):
    if path.name == "CMakeLists.txt" or path.suffix in HASH:
        return "#"
    return "//" if path.suffix in SLASH else None


def is_comment(line, mark, number):
    text = line.lstrip()
    return text.startswith(mark) and not (number == 1 and text.startswith("#!"))


def problems(path, mark):
    found, start, run = [], 0, 0
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    for number, line in enumerate(lines + [""], 1):
        if mark == "//" and "/*" in line and "*/" not in line:
            found.append(f"{path}:{number}: a /* comment spans lines")
        if number <= len(lines) and is_comment(line, mark, number):
            start, run = (start if run else number), run + 1
            continue
        if run >= 2:
            found.append(f"{path}:{start}-{start + run - 1}: a comment of {run} lines")
        run = 0
    return found


def main():
    files = subprocess.run(["git", "ls-files"], capture_output=True, text=True, check=True).stdout.split()
    found = []
    for name in files:
        path = Path(name)
        mark = comment_mark(path)
        if mark and not name.startswith(SKIP) and path.is_file():
            found += problems(path, mark)
    print("\n".join(found) or "every comment is one line")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
