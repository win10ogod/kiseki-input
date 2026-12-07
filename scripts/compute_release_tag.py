#!/usr/bin/env python3
"""Compute and validate the next semantic release tag for GitHub Actions."""
import argparse
import re
import subprocess
import sys

SEMVER_TAG_RE = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)(?:-([0-9A-Za-z.-]+))?$")
STABLE_TAG_RE = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)$")


def normalize_custom_tag(raw: str) -> str:
    value = raw.strip()
    if not value:
        raise ValueError("--version is required when --bump custom is selected")
    if not value.startswith("v"):
        value = "v" + value
    if not SEMVER_TAG_RE.fullmatch(value):
        raise ValueError(f"invalid release version {raw!r}; expected MAJOR.MINOR.PATCH (optional -prerelease)")
    return value


def parse_stable_version(tag: str):
    match = STABLE_TAG_RE.fullmatch(tag.strip())
    if not match:
        return None
    return tuple(int(part) for part in match.groups())


def compute_next_tag(existing_tags, bump: str, custom_version: str = "", initial_version: str = "0.1.0") -> str:
    existing_set = {tag.strip() for tag in existing_tags if tag.strip()}
    if custom_version.strip() or bump == "custom":
        candidate = normalize_custom_tag(custom_version)
    else:
        stable_versions = sorted(
            (parsed for tag in existing_set if (parsed := parse_stable_version(tag)) is not None)
        )
        if not stable_versions:
            base = parse_stable_version(normalize_custom_tag(initial_version))
            if base is None:
                raise ValueError(f"invalid initial version: {initial_version!r}")
            major, minor, patch = base
            candidate = f"v{major + 1}.0.0" if bump == "major" and major == 0 else f"v{major}.{minor}.{patch}"
        else:
            major, minor, patch = stable_versions[-1]
            if bump == "major":
                candidate = f"v{major + 1}.0.0"
            elif bump == "minor":
                candidate = f"v{major}.{minor + 1}.0"
            elif bump == "patch":
                candidate = f"v{major}.{minor}.{patch + 1}"
            else:
                raise ValueError(f"unsupported bump type: {bump!r}")
    if candidate in existing_set:
        raise ValueError(f"release tag already exists: {candidate}")
    return candidate


def read_git_tags() -> list[str]:
    completed = subprocess.run(
        ["git", "tag", "--list", "v*"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    return [line.strip() for line in completed.stdout.splitlines() if line.strip()]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bump", choices=("patch", "minor", "major", "custom"), default="patch")
    parser.add_argument("--version", default="", help="Explicit version (e.g. 0.1.0 or v0.1.0)")
    parser.add_argument("--initial-version", default="0.1.0", help="First tag version when no vX.Y.Z tags exist")
    args = parser.parse_args()
    try:
        tag = compute_next_tag(read_git_tags(), args.bump, args.version, args.initial_version)
    except (ValueError, subprocess.SubprocessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print(tag)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
