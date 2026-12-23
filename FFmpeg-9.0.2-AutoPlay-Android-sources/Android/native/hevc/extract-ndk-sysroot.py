"""Extract just the verified r30 Android sysroot and compiler resource files for API 26."""

from argparse import ArgumentParser
from pathlib import Path, PurePosixPath
import shutil
import zipfile


def main() -> None:
    parser = ArgumentParser()
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    root = PurePosixPath("android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64")
    triples = {"aarch64-linux-android", "x86_64-linux-android"}
    count = 0
    with zipfile.ZipFile(args.archive) as archive:
        for entry in archive.infolist():
            path = PurePosixPath(entry.filename)
            if entry.is_dir() or not path.is_relative_to(root):
                continue
            parts = path.relative_to(root).parts
            if (
                parts[:3] == ("sysroot", "usr", "include")
                or parts[:4] == ("lib", "clang", "21", "include")
                or parts[:5] == ("lib", "clang", "21", "lib", "linux")
                and parts[-1].startswith("libclang_rt.builtins-")
                or parts[:3] == ("sysroot", "usr", "lib")
                and len(parts) >= 5
                and parts[3] in triples
                and (parts[4] in {"26", "libunwind.a", "libc++_static.a", "libc++_shared.so"} or len(parts) == 5)
            ):
                destination = args.output.joinpath(*parts)
                destination.parent.mkdir(parents=True, exist_ok=True)
                with archive.open(entry) as source, destination.open("wb") as target:
                    shutil.copyfileobj(source, target)
                count += 1
    print(f"Extracted {count} Android NDK r30 sysroot/resource files")


if __name__ == "__main__":
    main()
