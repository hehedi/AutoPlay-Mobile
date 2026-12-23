#!/usr/bin/env bash
set -euo pipefail
cd "$1"
out="$PWD/toolchain"
mkdir -p "$out"
for package in "$PWD"/downloads/*.deb; do
    dpkg-deb --fsys-tarfile "$package" | python3 -c '
import shutil, sys, tarfile
from pathlib import Path
dest = Path(sys.argv[1])
wanted = {"clang", "lld", "llvm-ar", "llvm-nm", "llvm-objcopy", "llvm-readelf"}
with tarfile.open(fileobj=sys.stdin.buffer, mode="r|") as archive:
    for item in archive:
        path = Path(item.name)
        is_tool = str(path.parent) == "usr/lib/llvm-20/bin" and path.name in wanted
        is_library = str(path.parent) == "usr/lib/x86_64-linux-gnu" and path.name.startswith(("libclang", "libLLVM"))
        if item.isfile() and (is_tool or is_library):
            target = dest / path
            target.parent.mkdir(parents=True, exist_ok=True)
            with archive.extractfile(item) as source, target.open("wb") as sink:
                shutil.copyfileobj(source, sink)
' "$out"
done
cd "$out/usr/lib/llvm-20/bin"
cp -f lld ld.lld
cp -f llvm-ar llvm-ranlib
cp -f llvm-objcopy llvm-strip
export LD_LIBRARY_PATH="$out/usr/lib/x86_64-linux-gnu"
./clang --version
./ld.lld --version
./llvm-ar --version
