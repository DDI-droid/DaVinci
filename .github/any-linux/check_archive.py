"""Fails when a file of the unpacked archive asks for more than glibc 2.28, or for a library neither carried nor the C library's."""
import re
import subprocess
import sys
from pathlib import Path

GLIBC = (2, 28)
# The C library's own files, the loader's included.
C_LIBRARY = re.compile(r"(lib(c|m|dl|pthread|rt|util|resolv)|ld-linux-(x86-64|aarch64))\.so\.\d+")
# Slang's release uses the machine's C++ library, which the node must not carry: one as old as glibc 2.28's own, GCC 8's, is enough.
MACHINE_CXX = {"libstdc++.so.6", "libgcc_s.so.1"}
MACHINE_GLIBCXX = (3, 4, 25)
# What davinci-compositor draws with, which is the machine's own.
MACHINE_GRAPHICS = {"libEGL.so.1", "libGLESv2.so.2", "libgbm.so.1"}
CXX_SYMBOL = re.compile(r"_ZN?K?S[tabdios]|_ZT[ISV]N?St|__cxa_|__gxx_|_Unwind_")


def readelf(option, path):
    return subprocess.run(["readelf", "-W", option, path], capture_output=True, text=True, check=True).stdout


def number(version):
    return tuple(int(part) for part in version.split("."))


def is_elf(path):
    with path.open("rb") as file:
        return file.read(4) == b"\x7fELF"


def exported_cxx(path):
    symbols = (line.split() for line in readelf("--dyn-syms", path).splitlines())
    return [s[7] for s in symbols if len(s) >= 8 and s[0][:-1].isdigit() and s[6] != "UND" and CXX_SYMBOL.match(s[7])]


def problems(root, path):
    dynamic = readelf("-d", path)
    needs = readelf("-V", path).partition("Version needs section")[2]
    paths = [p for found in re.findall(r"\((?:RPATH|RUNPATH)\).*\[(.*)\]", dynamic) for p in found.split(":")]
    asked = re.findall(r"\(NEEDED\).*\[(.*)\]", dynamic)
    glibc = max((number(v) for v in re.findall(r"Name: GLIBC_([\d.]+)", needs)), default=())
    glibcxx = max((number(v) for v in re.findall(r"Name: GLIBCXX_([\d.]+)", needs)), default=())
    print(f"{path.relative_to(root)}: glibc {'.'.join(map(str, glibc))}, asks for {' '.join(asked)}, looks in {':'.join(paths) or 'nothing of its own'}")
    relative = path.relative_to(root)
    parts = relative.parts
    glibc_input = (len(parts) == 6 and parts[:2] == ("headers", "targets") and parts[2] in ("x64", "arm64")
                   and parts[3:5] == ("sysroot", "lib64") and re.fullmatch(r"lib[A-Za-z0-9_]+-2\.28\.so", path.name))
    if glibc > GLIBC or ("GLIBC_PRIVATE" in needs and not glibc_input):
        yield f"asks for glibc {'.'.join(map(str, glibc))}"
    for place in paths:
        if not place.startswith("$ORIGIN"):
            yield f"looks for libraries in {place}, a fixed path"
    for library in asked:
        carried = any((path.parent / p.replace("$ORIGIN", ".") / library).exists() for p in paths)
        if path.name.startswith("libslang") and library in MACHINE_CXX:
            if carried:
                yield f"would bring the carried {library} into the node, in front of the machine's"
            if glibcxx > MACHINE_GLIBCXX:
                yield f"asks for a newer C++ library than GCC 8's: {'.'.join(map(str, glibcxx))}"
        elif not carried and not C_LIBRARY.fullmatch(library) and not (path.name == "davinci-compositor" and library in MACHINE_GRAPHICS):
            yield f"asks for {library}, which is neither carried nor part of the C library"
    if path.name in ("davinci-node", "davinci-compositor", "libVkLayer_davinci_hook.so") and (exported := exported_cxx(path)):
        yield f"puts {len(exported)} symbols of its C++ library in front of the machine's, {exported[0]} among them"


def main():
    root = Path(sys.argv[1])
    files = sorted(p for p in root.rglob("*") if p.is_file() and not p.is_symlink() and is_elf(p))
    found = [f"{p.relative_to(root)} {what}" for p in files for what in problems(root, p)]
    print("\n".join(found) or f"{len(files)} files ask for nothing a glibc 2.28 system lacks")
    return 1 if found or not files else 0


if __name__ == "__main__":
    sys.exit(main())
