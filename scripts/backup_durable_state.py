#!/usr/bin/env python3
"""Create a verified online snapshot of the central-engine SQLite database."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import stat
import subprocess
import tempfile
from typing import Any

MANIFEST_VERSION = 1
SCHEMA_VERSION = 3
MAX_DATABASE_BYTES = 64 * 1024 * 1024 * 1024
MAX_HOOK_SECONDS = 300
REQUIRED_TABLES = frozenset(
    {
        "schema_meta",
        "requests",
        "client_orders",
        "risk_reservations",
        "reconciliation_evidence",
        "account_lease",
        "audit_chain",
        "audit_records",
        "recovery_baseline",
        "recovery_ambiguities",
        "recovery_projection_outbox",
        "recovery_checkpoint",
    }
)
FINGERPRINT = re.compile(r"[0-9a-f]{64}\Z")
NETWORK = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}\Z")


class BackupFailure(Exception):
    def __init__(self, category: str) -> None:
        super().__init__(category)
        self.category = category


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Create an online-safe, verified SQLite durable-state backup."
    )
    parser.add_argument("--database", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--network", required=True)
    parser.add_argument("--account-fingerprint", required=True)
    parser.add_argument("--epoch-ledger", help="Excluded path; accepted only to prove path separation.")
    parser.add_argument("--encrypt-command", help="Secure executable; paths are supplied in HL_BACKUP_* env vars.")
    parser.add_argument("--sign-command", help="Secure executable; paths are supplied in HL_SIGN_* env vars.")
    parser.add_argument("--signature")
    parser.add_argument("--hook-timeout-seconds", type=int, default=60)
    parser.add_argument("--max-database-bytes", type=int, default=MAX_DATABASE_BYTES)
    return parser


def _absolute(path: str) -> Path:
    value = Path(path)
    if not value.is_absolute():
        raise BackupFailure("path_policy_failed")
    return value


def _secure_parent(path: Path) -> None:
    parent = path.parent
    try:
        info = parent.lstat()
    except OSError as exc:
        raise BackupFailure("path_policy_failed") from exc
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o022:
        raise BackupFailure("path_policy_failed")


def _secure_input(path: Path, *, maximum: int, private: bool = True) -> os.stat_result:
    try:
        info = path.lstat()
    except OSError as exc:
        raise BackupFailure("input_rejected") from exc
    forbidden = 0o077 if private else 0o022
    if (
        not stat.S_ISREG(info.st_mode)
        or info.st_uid != os.geteuid()
        or info.st_mode & forbidden
        or info.st_size <= 0
        or info.st_size > maximum
    ):
        raise BackupFailure("input_rejected")
    return info
def _secure_executable(path: Path) -> None:
    try:
        info = path.lstat()
    except OSError as exc:
        raise BackupFailure("hook_failed") from exc
    if (
        not stat.S_ISREG(info.st_mode)
        or info.st_uid not in {0, os.geteuid()}
        or info.st_mode & 0o022
        or info.st_mode & 0o111 == 0
        or info.st_size <= 0
        or info.st_size > 16 * 1024 * 1024
    ):
        raise BackupFailure("hook_failed")




def _new_temp(destination: Path) -> tuple[int, Path]:
    _secure_parent(destination)
    if destination.exists() or destination.is_symlink():
        raise BackupFailure("output_exists")
    descriptor, name = tempfile.mkstemp(prefix=f".{destination.name}.", dir=destination.parent)
    os.fchmod(descriptor, 0o600)
    return descriptor, Path(name)


def _fsync_file(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise BackupFailure("output_rejected")
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def _fsync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def _publish(temporary: Path, destination: Path) -> None:
    _fsync_file(temporary)
    if destination.exists() or destination.is_symlink():
        raise BackupFailure("output_exists")
    os.replace(temporary, destination)
    os.chmod(destination, 0o600, follow_symlinks=False)
    _fsync_directory(destination.parent)


def _sha256(path: Path, maximum: int) -> tuple[str, int]:
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    digest = hashlib.sha256()
    total = 0
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise BackupFailure("input_rejected")
        while True:
            block = os.read(descriptor, 1024 * 1024)
            if not block:
                break
            total += len(block)
            if total > maximum:
                raise BackupFailure("size_limit_exceeded")
            digest.update(block)
    finally:
        os.close(descriptor)
    if total == 0:
        raise BackupFailure("input_rejected")
    return digest.hexdigest(), total


def _validate_database(
    database: Path, network: str, fingerprint: str
) -> dict[str, Any]:
    uri = f"file:{database.as_posix()}?mode=ro"
    try:
        connection = sqlite3.connect(uri, uri=True, timeout=5.0)
        try:
            integrity = connection.execute("PRAGMA integrity_check").fetchall()
            if integrity != [("ok",)]:
                raise BackupFailure("integrity_failed")
            if connection.execute("PRAGMA foreign_key_check").fetchone() is not None:
                raise BackupFailure("integrity_failed")
            tables = {
                row[0]
                for row in connection.execute(
                    "SELECT name FROM sqlite_schema WHERE type='table' AND name NOT LIKE 'sqlite_%'"
                )
            }
            if not REQUIRED_TABLES.issubset(tables):
                raise BackupFailure("schema_failed")
            rows = connection.execute(
                "SELECT schema_version,network,signer_account_fingerprint,"
                "fence_epoch,fence_counter,durable_sequence,quarantined "
                "FROM schema_meta WHERE singleton=1"
            ).fetchall()
            if len(rows) != 1:
                raise BackupFailure("schema_failed")
            version, stored_network, stored_fingerprint, epoch, counter, sequence, quarantined = rows[0]
            if version != SCHEMA_VERSION:
                raise BackupFailure("schema_failed")
            if stored_network != network or stored_fingerprint != fingerprint:
                raise BackupFailure("account_binding_failed")
            if (
                not isinstance(epoch, int)
                or isinstance(epoch, bool)
                or epoch < 0
                or not isinstance(counter, int)
                or isinstance(counter, bool)
                or counter < 0
                or not isinstance(sequence, int)
                or sequence < 0
                or quarantined != 0
            ):
                raise BackupFailure("schema_failed")
            audit = connection.execute(
                "SELECT sequence,record_hash FROM audit_chain WHERE singleton=1"
            ).fetchall()
            if len(audit) != 1 or audit[0][0] < 0 or len(audit[0][1]) != 32:
                raise BackupFailure("integrity_failed")
            last = connection.execute(
                "SELECT audit_sequence,record_hash FROM audit_records ORDER BY audit_sequence DESC LIMIT 1"
            ).fetchone()
            if (last is None and (audit[0][0] != 0 or audit[0][1] != bytes(32))) or (
                last is not None and (last[0] != audit[0][0] or last[1] != audit[0][1])
            ):
                raise BackupFailure("integrity_failed")
            duplicate_requests = connection.execute(
                "SELECT 1 FROM requests GROUP BY principal_id,request_id "
                "HAVING count(*)<>1 LIMIT 1"
            ).fetchone()
            duplicate_client_orders = connection.execute(
                "SELECT 1 FROM client_orders GROUP BY principal_id,client_order_id "
                "HAVING count(*)<>1 LIMIT 1"
            ).fetchone()
            if duplicate_requests is not None or duplicate_client_orders is not None:
                raise BackupFailure("identity_consistency_failed")
            counts = {
                table: connection.execute(f'SELECT count(*) FROM "{table}"').fetchone()[0]
                for table in sorted(REQUIRED_TABLES)
            }
            return {
                "schema_version": version,
                "fence_token": {"epoch": epoch, "counter": counter},
                "durable_sequence": sequence,
                "row_counts": counts,
            }
        finally:
            connection.close()
    except BackupFailure:
        raise
    except sqlite3.Error as exc:
        raise BackupFailure("sqlite_failed") from exc


def _online_snapshot(source: Path, destination: Path, source_info: os.stat_result) -> None:
    source_uri = f"file:{source.as_posix()}?mode=ro"
    try:
        source_db = sqlite3.connect(source_uri, uri=True, timeout=5.0)
        target_db = sqlite3.connect(destination)
        try:
            source_db.backup(target_db, pages=256, sleep=0.01)
        finally:
            target_db.close()
            source_db.close()
    except sqlite3.Error as exc:
        raise BackupFailure("snapshot_failed") from exc
    try:
        after = source.lstat()
    except OSError as exc:
        raise BackupFailure("snapshot_failed") from exc
    if not stat.S_ISREG(after.st_mode) or (after.st_dev, after.st_ino) != (
        source_info.st_dev,
        source_info.st_ino,
    ):
        raise BackupFailure("snapshot_failed")


def _hook(executable: Path, environment: dict[str, str], timeout: int) -> None:
    _secure_executable(executable)
    try:
        result = subprocess.run(
            [os.fspath(executable)],
            env={**os.environ, **environment},
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise BackupFailure("hook_failed") from exc
    if result.returncode != 0:
        raise BackupFailure("hook_failed")


def _canonical(document: dict[str, Any]) -> bytes:
    return (json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n").encode("utf-8")


def _write_all(descriptor: int, payload: bytes) -> None:
    view = memoryview(payload)
    while view:
        written = os.write(descriptor, view)
        if written <= 0:
            raise BackupFailure("write_failed")
        view = view[written:]
    os.fsync(descriptor)


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    temporaries: list[Path] = []
    category = "validation_failed"
    try:
        if not NETWORK.fullmatch(args.network) or not FINGERPRINT.fullmatch(args.account_fingerprint):
            raise BackupFailure("validation_failed")
        if not 1 <= args.max_database_bytes <= MAX_DATABASE_BYTES:
            raise BackupFailure("validation_failed")
        if not 1 <= args.hook_timeout_seconds <= MAX_HOOK_SECONDS:
            raise BackupFailure("validation_failed")
        database = _absolute(args.database)
        output = _absolute(args.output)
        manifest = _absolute(args.manifest)
        signature = _absolute(args.signature) if args.signature else None
        ledger = _absolute(args.epoch_ledger) if args.epoch_ledger else None
        paths = [database, output, manifest] + ([signature] if signature else [])
        if len(set(paths)) != len(paths) or output == Path(f"{database}.writer.lock"):
            raise BackupFailure("path_policy_failed")
        if ledger is not None and (ledger in paths or ledger == Path(f"{database}.writer.lock")):
            raise BackupFailure("epoch_exclusion_failed")
        if bool(args.sign_command) != bool(signature):
            raise BackupFailure("validation_failed")
        source_info = _secure_input(database, maximum=args.max_database_bytes)
        _secure_parent(database)

        snapshot_fd, snapshot = _new_temp(output)
        os.close(snapshot_fd)
        temporaries.append(snapshot)
        _online_snapshot(database, snapshot, source_info)
        os.chmod(snapshot, 0o600)
        snapshot_meta = _validate_database(snapshot, args.network, args.account_fingerprint)
        database_checksum, database_size = _sha256(snapshot, args.max_database_bytes)

        encrypted = args.encrypt_command is not None
        artifact_source = snapshot
        if encrypted:
            encrypted_fd, encrypted_temp = _new_temp(output)
            os.close(encrypted_fd)
            temporaries.append(encrypted_temp)
            _hook(
                _absolute(args.encrypt_command),
                {
                    "HL_BACKUP_INPUT": os.fspath(snapshot),
                    "HL_BACKUP_OUTPUT": os.fspath(encrypted_temp),
                },
                args.hook_timeout_seconds,
            )
            os.chmod(encrypted_temp, 0o600)
            artifact_source = encrypted_temp
        artifact_checksum, artifact_size = _sha256(
            artifact_source, args.max_database_bytes + 16 * 1024 * 1024
        )

        document: dict[str, Any] = {
            "manifest_version": MANIFEST_VERSION,
            "created_at": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
            "artifact": {
                "encrypted": encrypted,
                "sha256": artifact_checksum,
                "size": artifact_size,
            },
            "database": {
                "sha256": database_checksum,
                "size": database_size,
                **snapshot_meta,
            },
            "account": {
                "network": args.network,
                "signer_account_fingerprint": args.account_fingerprint,
            },
            "excluded": ["epoch_ledger", "writer_lock"],
            "signature": {"external": args.sign_command is not None},
        }
        manifest_fd, manifest_temp = _new_temp(manifest)
        temporaries.append(manifest_temp)
        try:
            _write_all(manifest_fd, _canonical(document))
        finally:
            os.close(manifest_fd)

        signature_temp: Path | None = None
        if args.sign_command:
            assert signature is not None
            signature_fd, signature_temp = _new_temp(signature)
            os.close(signature_fd)
            temporaries.append(signature_temp)
            _hook(
                _absolute(args.sign_command),
                {
                    "HL_SIGN_INPUT": os.fspath(manifest_temp),
                    "HL_SIGN_OUTPUT": os.fspath(signature_temp),
                },
                args.hook_timeout_seconds,
            )
            os.chmod(signature_temp, 0o600)
            _sha256(signature_temp, 16 * 1024 * 1024)

        _publish(artifact_source, output)
        temporaries.remove(artifact_source)
        _publish(manifest_temp, manifest)
        temporaries.remove(manifest_temp)
        if signature_temp is not None and signature is not None:
            _publish(signature_temp, signature)
            temporaries.remove(signature_temp)
        category = "success"
        print(
            json.dumps(
                {
                    "success": True,
                    "category": category,
                    "artifact_sha256": artifact_checksum,
                    "database_sha256": database_checksum,
                    "encrypted": encrypted,
                    "signed": args.sign_command is not None,
                    "excluded": ["epoch_ledger", "writer_lock"],
                },
                sort_keys=True,
                separators=(",", ":"),
            )
        )
        return 0
    except BackupFailure as exc:
        category = exc.category
    except Exception:
        category = "internal_failure"
    finally:
        for temporary in temporaries:
            try:
                temporary.unlink()
            except OSError:
                pass
    print(json.dumps({"success": False, "category": category}, sort_keys=True, separators=(",", ":")))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
