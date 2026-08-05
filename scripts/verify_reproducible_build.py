#!/usr/bin/env python3
"""Build central-engine twice in clean roots and require identical bytes."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="project source directory (default: repository root)",
    )
    parser.add_argument("--cmake", default="cmake", help="CMake executable")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    parser.add_argument(
        "--artifact-dir",
        type=Path,
        help="optional directory receiving central-engine and its checksum",
    )
    return parser.parse_args()


def run(command: list[str], *, environment: dict[str, str]) -> None:
    print("+ " + " ".join(command), flush=True)
    subprocess.run(command, check=True, env=environment)


def digest(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as binary:
        for chunk in iter(lambda: binary.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def build_once(
    source: Path, build: Path, cmake: str, jobs: int, environment: dict[str, str]
) -> Path:
    run(
        [
            cmake,
            "-S",
            str(source),
            "-B",
            str(build),
            "-G",
            "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DBUILD_TESTING=OFF",
            "-DENABLE_REPRODUCIBLE_BUILD=ON",
        ],
        environment=environment,
    )
    run(
        [cmake, "--build", str(build), "--target", "central-engine", "-j", str(jobs)],
        environment=environment,
    )
    binary = build / "central-engine"
    if not binary.is_file():
        raise RuntimeError(f"build did not produce expected executable: {binary}")
    return binary


def main() -> int:
    args = parse_args()
    source = args.source.resolve()
    if args.jobs < 1:
        raise ValueError("--jobs must be at least 1")
    if not (source / "CMakeLists.txt").is_file():
        raise FileNotFoundError(f"not a CMake source tree: {source}")

    environment = os.environ.copy()
    epoch = environment.get("SOURCE_DATE_EPOCH", "")
    if not epoch.isdecimal():
        raise RuntimeError("SOURCE_DATE_EPOCH must be set to Unix seconds")

    with tempfile.TemporaryDirectory(prefix="central-engine-repro-") as temporary:
        root = Path(temporary)
        first = build_once(source, root / "build-a", args.cmake, args.jobs, environment)
        second = build_once(source, root / "build-b", args.cmake, args.jobs, environment)
        first_hash = digest(first)
        second_hash = digest(second)
        print(f"build_a_sha256={first_hash}")
        print(f"build_b_sha256={second_hash}")
        if first_hash != second_hash:
            print("error: central-engine builds are not byte-for-byte reproducible", file=sys.stderr)
            return 1

        if args.artifact_dir:
            artifact_dir = args.artifact_dir.resolve()
            artifact_dir.mkdir(parents=True, exist_ok=True)
            output = artifact_dir / "central-engine"
            shutil.copyfile(first, output)
            output.chmod(0o755)
            (artifact_dir / "central-engine.sha256").write_text(
                f"{first_hash}  central-engine\n", encoding="ascii"
            )

    print("reproducible=true")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(1) from error
