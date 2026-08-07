#!/usr/bin/env python3
"""Build central-engine in independent clean roots and require identical bytes."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
from typing import Iterable


_IGNORED_DIRECTORIES = frozenset(
    {
        ".git",
        ".hg",
        ".svn",
        ".cache",
        ".pytest_cache",
        "__pycache__",
        "build",
        "build-cxx26",
        "dist",
        "out",
    }
)
_PASSTHROUGH_ENVIRONMENT = (
    "CC",
    "CXX",
    "PKG_CONFIG_PATH",
    "CMAKE_PREFIX_PATH",
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "engine",
        help="engine CMake source directory (default: <repo>/engine)",
    )
    parser.add_argument("--cmake", default="cmake", help="CMake executable")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    parser.add_argument(
        "--artifact-dir",
        type=Path,
        help="optional directory receiving the verified executable and evidence",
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


def _git_files(source: Path) -> list[Path] | None:
    if not (source / ".git").exists() or shutil.which("git") is None:
        return None
    result = subprocess.run(
        [
            "git",
            "-C",
            str(source),
            "ls-files",
            "--cached",
            "--others",
            "--exclude-standard",
            "-z",
        ],
        check=True,
        stdout=subprocess.PIPE,
        env={"LC_ALL": "C", "PATH": os.environ.get("PATH", "/usr/bin:/bin")},
    )
    return sorted(
        (Path(os.fsdecode(name)) for name in result.stdout.split(b"\0") if name),
        key=lambda path: path.as_posix().encode("utf-8"),
    )


def _walk_files(source: Path) -> list[Path]:
    files: list[Path] = []
    for root, directories, names in os.walk(source, topdown=True, followlinks=False):
        directories[:] = sorted(
            directory
            for directory in directories
            if directory not in _IGNORED_DIRECTORIES
            and not directory.startswith("cmake-build-")
            and not directory.startswith("build-")
        )
        root_path = Path(root)
        files.extend((root_path / name).relative_to(source) for name in sorted(names))
    return files


def source_files(source: Path) -> list[Path]:
    files = _git_files(source)
    if files is None:
        files = _walk_files(source)
    if not files:
        raise RuntimeError("source tree contains no files")
    for relative in files:
        if relative.is_absolute() or ".." in relative.parts:
            raise RuntimeError(f"unsafe source path: {relative}")
    return files


def _copy_source(source: Path, destination: Path, files: Iterable[Path], epoch: int) -> None:
    destination.mkdir(parents=True, mode=0o755)
    source_root = source.resolve()
    for relative in files:
        original = source / relative
        copied = destination / relative
        copied.parent.mkdir(parents=True, exist_ok=True)
        info = original.lstat()
        if stat.S_ISLNK(info.st_mode):
            target = os.readlink(original)
            resolved = (original.parent / target).resolve()
            if resolved != source_root and source_root not in resolved.parents:
                raise RuntimeError(f"source symlink escapes the source tree: {relative}")
            copied.symlink_to(target)
            os.utime(copied, (epoch, epoch), follow_symlinks=False)
        elif stat.S_ISREG(info.st_mode):
            shutil.copyfile(original, copied, follow_symlinks=False)
            copied.chmod(0o755 if info.st_mode & 0o111 else 0o644)
            os.utime(copied, (epoch, epoch), follow_symlinks=False)
        else:
            raise RuntimeError(f"source entry is not a regular file or symlink: {relative}")


def _source_manifest(source: Path, files: Iterable[Path]) -> str:
    manifest = hashlib.sha256()
    for relative in files:
        path = source / relative
        if path.is_symlink():
            entry_hash = hashlib.sha256(
                b"symlink\0" + os.fsencode(os.readlink(path))
            ).hexdigest()
        else:
            entry_hash = digest(path)
        manifest.update(entry_hash.encode("ascii"))
        manifest.update(b"  ")
        manifest.update(relative.as_posix().encode("utf-8"))
        manifest.update(b"\n")
    return manifest.hexdigest()


def _build_environment(epoch: str, private_root: Path) -> dict[str, str]:
    home = private_root / "home"
    temporary = private_root / "tmp"
    home.mkdir(parents=True, mode=0o700)
    temporary.mkdir(parents=True, mode=0o700)
    environment = {
        "HOME": str(home),
        "LANG": "C",
        "LC_ALL": "C",
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
        "PYTHONHASHSEED": "0",
        "SOURCE_DATE_EPOCH": epoch,
        "TMPDIR": str(temporary),
        "TZ": "UTC",
        "ZERO_AR_DATE": "1",
    }
    for name in _PASSTHROUGH_ENVIRONMENT:
        if name in os.environ:
            environment[name] = os.environ[name]
    return environment


def build_once(source: Path, build: Path, cmake: str, jobs: int, epoch: str) -> Path:
    environment = _build_environment(epoch, build.parent / "private")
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
    try:
        info = binary.lstat()
    except FileNotFoundError as error:
        raise RuntimeError(f"build did not produce expected executable: {binary}") from error
    if not stat.S_ISREG(info.st_mode) or not info.st_mode & stat.S_IXUSR:
        raise RuntimeError(f"build output is not a regular executable: {binary}")
    return binary


def _reject_embedded_paths(binary: Path, paths: Iterable[Path]) -> None:
    contents = binary.read_bytes()
    leaked = [str(path) for path in paths if os.fsencode(str(path)) in contents]
    if leaked:
        raise RuntimeError("build output embeds non-deterministic absolute path metadata")


def _write_evidence(
    artifact_dir: Path,
    binary: Path,
    binary_hash: str,
    source_manifest_hash: str,
    epoch: int,
) -> None:
    artifact_dir.mkdir(parents=True, exist_ok=True)
    if artifact_dir.is_symlink():
        raise RuntimeError("artifact directory must not be a symlink")
    output = artifact_dir / "central-engine"
    shutil.copyfile(binary, output, follow_symlinks=False)
    output.chmod(0o755)
    os.utime(output, (epoch, epoch), follow_symlinks=False)
    checksum = artifact_dir / "central-engine.sha256"
    checksum.write_text(f"{binary_hash}  central-engine\n", encoding="ascii")
    report = {
        "artifact": "central-engine",
        "build_count": 2,
        "byte_for_byte_identical": True,
        "executable_sha256": binary_hash,
        "fixed_source_date_epoch": epoch,
        "metadata_checked": ["embedded_absolute_paths", "regular_executable_mode"],
        "path_variation_checked": True,
        "schema_version": 1,
        "source_manifest_sha256": source_manifest_hash,
    }
    report_path = artifact_dir / "reproducibility-report.json"
    report_path.write_text(
        json.dumps(report, indent=2, sort_keys=True, separators=(",", ": ")) + "\n",
        encoding="utf-8",
    )
    for evidence in (checksum, report_path):
        evidence.chmod(0o644)
        os.utime(evidence, (epoch, epoch), follow_symlinks=False)


def main() -> int:
    args = parse_args()
    source = args.source.resolve()
    if args.jobs < 1:
        raise ValueError("--jobs must be at least 1")
    if not (source / "CMakeLists.txt").is_file():
        raise FileNotFoundError(f"not a CMake source tree: {source}")

    epoch_text = os.environ.get("SOURCE_DATE_EPOCH", "")
    if not epoch_text.isdecimal():
        raise RuntimeError("SOURCE_DATE_EPOCH must be set to Unix seconds")
    epoch = int(epoch_text)
    if epoch < 1 or epoch > 253402300799:
        raise RuntimeError("SOURCE_DATE_EPOCH is outside the supported range")

    files = source_files(source)
    source_manifest_hash = _source_manifest(source, files)
    with tempfile.TemporaryDirectory(prefix="central-engine-repro-") as temporary:
        root = Path(temporary)
        first_root = root / "build-one"
        second_root = root / "independent-build-root-with-different-length"
        first_source = first_root / "source"
        second_source = second_root / "source-copy"
        _copy_source(source, first_source, files, epoch)
        _copy_source(source, second_source, files, epoch)
        if _source_manifest(first_source, files) != source_manifest_hash:
            raise RuntimeError("first clean source snapshot differs from its manifest")
        if _source_manifest(second_source, files) != source_manifest_hash:
            raise RuntimeError("second clean source snapshot differs from its manifest")

        first = build_once(first_source, first_root / "output", args.cmake, args.jobs, epoch_text)
        second = build_once(
            second_source, second_root / "different-output-path", args.cmake, args.jobs, epoch_text
        )
        first_hash = digest(first)
        second_hash = digest(second)
        print(f"build_a_sha256={first_hash}")
        print(f"build_b_sha256={second_hash}")
        if first_hash != second_hash:
            print("error: central-engine builds are not byte-for-byte reproducible", file=sys.stderr)
            return 1
        first_mode = stat.S_IMODE(first.stat().st_mode)
        second_mode = stat.S_IMODE(second.stat().st_mode)
        if first_mode != second_mode:
            raise RuntimeError("build output executable modes are not reproducible")
        _reject_embedded_paths(
            first,
            (
                source,
                first_root,
                second_root,
                first_source,
                second_source,
                first.parent,
                second.parent,
            ),
        )
        _reject_embedded_paths(
            second,
            (
                source,
                first_root,
                second_root,
                first_source,
                second_source,
                first.parent,
                second.parent,
            ),
        )

        if args.artifact_dir:
            artifact_dir = args.artifact_dir.resolve()
            if artifact_dir == source or source in artifact_dir.parents:
                raise RuntimeError("artifact directory must be outside the source tree")
            _write_evidence(
                artifact_dir,
                first,
                first_hash,
                source_manifest_hash,
                epoch,
            )

    print(f"source_manifest_sha256={source_manifest_hash}")
    print("reproducible=true")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(1) from error
