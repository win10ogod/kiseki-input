#!/usr/bin/env python3
"""Create or verify a SHA-256 sidecar for every release package."""
import argparse
import hashlib
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--write-sums", type=Path, help="Optional combined SHA256SUMS.txt file to write after checksum processing")
    args = parser.parse_args()
    entries = sorted(args.directory.iterdir())
    packages = []
    for entry in entries:
        if entry.is_symlink() or not entry.is_file():
            if args.verify:
                raise RuntimeError(f"unexpected non-regular entry in package directory: {entry.name}")
            continue
        if any(entry.name.endswith(suffix) for suffix in (".exe", ".zip", ".pkg", ".deb", ".tar.gz")):
            packages.append(entry)
    if not packages:
        raise RuntimeError("no release packages were produced")
    expected_names = set()
    lines = []
    for package in packages:
        digest = hashlib.sha256()
        with package.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(chunk)
        expected = f"{digest.hexdigest()}  {package.name}\n"
        sidecar = package.with_name(package.name + ".sha256")
        expected_names.add(package.name)
        expected_names.add(sidecar.name)
        if args.verify:
            if not sidecar.is_file() or sidecar.is_symlink():
                raise RuntimeError(f"missing checksum sidecar: {sidecar.name}")
            if sidecar.read_text(encoding="ascii") != expected:
                raise RuntimeError(f"checksum mismatch: {package.name}")
        else:
            sidecar.write_text(expected, encoding="ascii")
        lines.append(expected)
        print(expected, end="")
    if args.verify:
        unexpected = [entry.name for entry in entries if entry.name not in expected_names]
        if unexpected:
            raise RuntimeError(f"unexpected unverified files in package directory: {', '.join(unexpected)}")
    if args.write_sums:
        if args.write_sums.is_symlink():
            raise RuntimeError(f"refusing to write checksum summary through symlink: {args.write_sums}")
        args.write_sums.write_text("".join(lines), encoding="ascii")


if __name__ == "__main__":
    main()
