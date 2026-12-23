"""Extract exact FFmpeg sources concurrently on the NAS, without reusing a desktop build tree."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PurePosixPath
import tarfile


def unpack_part(archive: Path, target: Path, part: str) -> int:
    groups = {"codec": {"libavcodec"}, "rest": None}
    only = groups[part]
    count = 0
    pending = []

    def write(path: Path, payload: bytes) -> None:
        if path.is_file() and path.stat().st_size == len(payload) and path.read_bytes() == payload:
            return
        path.write_bytes(payload)

    with tarfile.open(archive, "r|xz") as stream, ThreadPoolExecutor(max_workers=24) as workers:
        directories = set()
        for member in stream:
            relative = PurePosixPath(member.name)
            if ".." in relative.parts or relative.parts[0] != "ffmpeg-9.0.2":
                raise ValueError(f"Unexpected FFmpeg archive path: {member.name}")
            if len(relative.parts) < 2 or not member.isfile():
                continue
            folder = relative.parts[1]
            if (only is None and folder == "libavcodec") or (only is not None and folder not in only):
                continue
            path = target.joinpath(*relative.parts)
            if path.parent not in directories:
                path.parent.mkdir(parents=True, exist_ok=True)
                directories.add(path.parent)
            with stream.extractfile(member) as content:
                pending.append(workers.submit(write, path, content.read()))
            count += 1
            if len(pending) >= 192:
                for write_result in pending:
                    write_result.result()
                pending.clear()
        for write_result in pending:
            write_result.result()
    return count


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("archive", type=Path)
    parser.add_argument("target", type=Path)
    parser.add_argument("part", choices=("codec", "rest"))
    args = parser.parse_args()
    count = unpack_part(args.archive, args.target, args.part)
    (args.target / f"source-{args.part}.ready").write_text(f"{count} verified files\n", encoding="ascii")
    print(f"{args.part}: {count} verified FFmpeg archive files")


if __name__ == "__main__":
    main()
