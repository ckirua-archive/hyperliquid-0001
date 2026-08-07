#!/usr/bin/env python3
"""Strictly restore central-engine SQLite state without restoring its epoch ledger."""
from __future__ import annotations

import argparse
import fcntl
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
MAX_MANIFEST_BYTES = 1024 * 1024
MAX_HOOK_SECONDS = 300
MAX_SQLITE_EPOCH = (1 << 63) - 1
SERVICE_NAME = "central-engine.service"
LEDGER_MAGIC = "HL-EPOCH-LEDGER-1"
FINGERPRINT = re.compile(r"[0-9a-f]{64}\Z")
NETWORK = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}\Z")
SHA256 = re.compile(r"[0-9a-f]{64}\Z")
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


class RestoreFailure(Exception):
    def __init__(self, category: str) -> None:
        super().__init__(category)
        self.category = category


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Restore a verified SQLite snapshot under the exclusive writer lock."
    )
    parser.add_argument("--backup", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--database", required=True)
    parser.add_argument("--epoch-ledger", required=True)
    parser.add_argument("--network", required=True)
    parser.add_argument("--account-fingerprint", required=True)
    parser.add_argument("--signature")
    parser.add_argument("--verify-command", help="Secure executable using HL_VERIFY_* env vars.")
    parser.add_argument("--decrypt-command", help="Secure executable using HL_BACKUP_* env vars.")
    parser.add_argument("--service-stopped-command", help="Secure executable returning zero only when the service is stopped.")
    parser.add_argument("--state", help="Blocked restore-state evidence path (default: <database>.restore-state.json).")
    parser.add_argument("--require-signature", action="store_true")
    parser.add_argument("--require-encryption", action="store_true")
    parser.add_argument("--promote", action="store_true", help="Always refused; promotion belongs to startup recovery.")
    parser.add_argument("--hook-timeout-seconds", type=int, default=60)
    parser.add_argument("--max-database-bytes", type=int, default=MAX_DATABASE_BYTES)
    return parser


def _absolute(path: str) -> Path:
    value = Path(path)
    if not value.is_absolute():
        raise RestoreFailure("path_policy_failed")
    return value


def _secure_parent(path: Path) -> None:
    try:
        info = path.parent.lstat()
    except OSError as exc:
        raise RestoreFailure("path_policy_failed") from exc
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o022:
        raise RestoreFailure("path_policy_failed")


def _secure_input(
    path: Path, *, maximum: int, private: bool = True, allow_empty: bool = False
) -> os.stat_result:
    try:
        info = path.lstat()
    except OSError as exc:
        raise RestoreFailure("input_rejected") from exc
    forbidden = 0o077 if private else 0o022
    if (
        not stat.S_ISREG(info.st_mode)
        or info.st_uid != os.geteuid()
        or info.st_mode & forbidden
        or (not allow_empty and info.st_size <= 0)
        or info.st_size > maximum
    ):
        raise RestoreFailure("input_rejected")
    return info
def _secure_executable(path: Path) -> None:
    try:
        info = path.lstat()
    except OSError as exc:
        raise RestoreFailure("hook_failed") from exc
    if (
        not stat.S_ISREG(info.st_mode)
        or info.st_uid not in {0, os.geteuid()}
        or info.st_mode & 0o022
        or info.st_mode & 0o111 == 0
        or info.st_size <= 0
        or info.st_size > 16 * 1024 * 1024
    ):
        raise RestoreFailure("hook_failed")




def _read_bounded(path: Path, maximum: int) -> bytes:
    _secure_input(path, maximum=maximum)
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    chunks: list[bytes] = []
    total = 0
    try:
        while True:
            chunk = os.read(descriptor, min(1024 * 1024, maximum + 1 - total))
            if not chunk:
                break
            total += len(chunk)
            if total > maximum:
                raise RestoreFailure("size_limit_exceeded")
            chunks.append(chunk)
    finally:
        os.close(descriptor)
    return b"".join(chunks)


def _sha256(path: Path, maximum: int) -> tuple[str, int]:
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    digest = hashlib.sha256()
    total = 0
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise RestoreFailure("input_rejected")
        while True:
            block = os.read(descriptor, 1024 * 1024)
            if not block:
                break
            total += len(block)
            if total > maximum:
                raise RestoreFailure("size_limit_exceeded")
            digest.update(block)
    finally:
        os.close(descriptor)
    if total == 0:
        raise RestoreFailure("input_rejected")
    return digest.hexdigest(), total


def _new_temp(destination: Path) -> tuple[int, Path]:
    _secure_parent(destination)
    descriptor, name = tempfile.mkstemp(prefix=f".{destination.name}.", dir=destination.parent)
    os.fchmod(descriptor, 0o600)
    return descriptor, Path(name)


def _fsync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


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
        raise RestoreFailure("hook_failed") from exc
    if result.returncode != 0:
        raise RestoreFailure("hook_failed")


def _service_stopped(executable: Path | None, timeout: int) -> None:
    if executable is not None:
        _hook(executable, {"HL_SERVICE_NAME": SERVICE_NAME}, timeout)
        return
    try:
        result = subprocess.run(
            ["systemctl", "show", "--property=ActiveState", "--value", SERVICE_NAME],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            timeout=timeout,
            check=False,
            text=True,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise RestoreFailure("service_state_unverified") from exc
    if result.returncode != 0 or result.stdout.strip() not in {"inactive", "failed"}:
        raise RestoreFailure("service_not_stopped")


def _load_manifest(path: Path) -> tuple[dict[str, Any], str]:
    raw = _read_bounded(path, MAX_MANIFEST_BYTES)
    checksum = hashlib.sha256(raw).hexdigest()
    try:
        document = json.loads(raw)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise RestoreFailure("manifest_failed") from exc
    if not isinstance(document, dict) or set(document) != {
        "manifest_version",
        "created_at",
        "artifact",
        "database",
        "account",
        "excluded",
        "signature",
    }:
        raise RestoreFailure("manifest_failed")
    artifact = document.get("artifact")
    database = document.get("database")
    account = document.get("account")
    signature = document.get("signature")
    if (
        document.get("manifest_version") != MANIFEST_VERSION
        or not isinstance(document.get("created_at"), str)
        or document.get("excluded") != ["epoch_ledger", "writer_lock"]
        or not isinstance(artifact, dict)
        or set(artifact) != {"encrypted", "sha256", "size"}
        or not isinstance(artifact.get("encrypted"), bool)
        or not SHA256.fullmatch(artifact.get("sha256", ""))
        or not isinstance(artifact.get("size"), int)
        or isinstance(artifact.get("size"), bool)
        or artifact["size"] <= 0
        or not isinstance(database, dict)
        or set(database) != {
            "sha256",
            "size",
            "schema_version",
            "fence_token",
            "durable_sequence",
            "row_counts",
        }
        or not SHA256.fullmatch(database.get("sha256", ""))
        or not isinstance(database.get("size"), int)
        or isinstance(database.get("size"), bool)
        or database["size"] <= 0
        or database.get("schema_version") != SCHEMA_VERSION
        or not isinstance(database.get("fence_token"), dict)
        or set(database["fence_token"]) != {"epoch", "counter"}
        or not isinstance(database.get("durable_sequence"), int)
        or not isinstance(database.get("row_counts"), dict)
        or not isinstance(account, dict)
        or set(account) != {"network", "signer_account_fingerprint"}
        or not isinstance(signature, dict)
        or set(signature) != {"external"}
        or not isinstance(signature.get("external"), bool)
    ):
        raise RestoreFailure("manifest_failed")
    token = database["fence_token"]
    for value in (token.get("epoch"), token.get("counter"), database["durable_sequence"]):
        if not isinstance(value, int) or isinstance(value, bool) or value < 0 or value >= MAX_SQLITE_EPOCH:
            raise RestoreFailure("manifest_failed")
    if set(database["row_counts"]) != REQUIRED_TABLES or any(
        not isinstance(count, int) or isinstance(count, bool) or count < 0
        for count in database["row_counts"].values()
    ):
        raise RestoreFailure("manifest_failed")
    return document, checksum


def _validate_database(
    database: Path, network: str, fingerprint: str, expected: dict[str, Any] | None
) -> dict[str, Any]:
    try:
        connection = sqlite3.connect(f"file:{database.as_posix()}?mode=ro", uri=True, timeout=5.0)
        try:
            if connection.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
                raise RestoreFailure("integrity_failed")
            if connection.execute("PRAGMA foreign_key_check").fetchone() is not None:
                raise RestoreFailure("integrity_failed")
            tables = {
                row[0]
                for row in connection.execute(
                    "SELECT name FROM sqlite_schema WHERE type='table' AND name NOT LIKE 'sqlite_%'"
                )
            }
            if not REQUIRED_TABLES.issubset(tables):
                raise RestoreFailure("schema_failed")
            rows = connection.execute(
                "SELECT schema_version,network,signer_account_fingerprint,"
                "fence_epoch,fence_counter,durable_sequence,quarantined "
                "FROM schema_meta WHERE singleton=1"
            ).fetchall()
            if len(rows) != 1:
                raise RestoreFailure("schema_failed")
            version, stored_network, stored_fingerprint, epoch, counter, sequence, quarantined = rows[0]
            if version != SCHEMA_VERSION or quarantined != 0:
                raise RestoreFailure("schema_failed")
            if stored_network != network or stored_fingerprint != fingerprint:
                raise RestoreFailure("account_binding_failed")
            if any(
                not isinstance(value, int)
                or isinstance(value, bool)
                or value < 0
                or value >= MAX_SQLITE_EPOCH
                for value in (epoch, counter, sequence)
            ):
                raise RestoreFailure("schema_failed")
            duplicate_requests = connection.execute(
                "SELECT 1 FROM requests GROUP BY principal_id,request_id "
                "HAVING count(*)<>1 LIMIT 1"
            ).fetchone()
            duplicate_client_orders = connection.execute(
                "SELECT 1 FROM client_orders GROUP BY principal_id,client_order_id "
                "HAVING count(*)<>1 LIMIT 1"
            ).fetchone()
            if duplicate_requests is not None or duplicate_client_orders is not None:
                raise RestoreFailure("identity_consistency_failed")
            counts = {
                table: connection.execute(f'SELECT count(*) FROM "{table}"').fetchone()[0]
                for table in sorted(REQUIRED_TABLES)
            }
            audit = connection.execute(
                "SELECT sequence,record_hash FROM audit_chain WHERE singleton=1"
            ).fetchall()
            last = connection.execute(
                "SELECT audit_sequence,record_hash FROM audit_records ORDER BY audit_sequence DESC LIMIT 1"
            ).fetchone()
            if len(audit) != 1 or len(audit[0][1]) != 32 or (
                last is None and (audit[0][0] != 0 or audit[0][1] != bytes(32))
            ) or (last is not None and (last[0] != audit[0][0] or last[1] != audit[0][1])):
                raise RestoreFailure("integrity_failed")
            metadata = {
                "schema_version": version,
                "fence_token": {"epoch": epoch, "counter": counter},
                "durable_sequence": sequence,
                "row_counts": counts,
            }
            if expected is not None and metadata != {
                key: expected[key]
                for key in ("schema_version", "fence_token", "durable_sequence", "row_counts")
            }:
                raise RestoreFailure("manifest_failed")
            return metadata
        finally:
            connection.close()
    except RestoreFailure:
        raise
    except sqlite3.Error as exc:
        raise RestoreFailure("sqlite_failed") from exc


def _observe_existing_epoch(
    database: Path, network: str, fingerprint: str
) -> int | None:
    if not database.exists():
        return None
    try:
        connection = sqlite3.connect(
            f"file:{database.as_posix()}?mode=ro", uri=True, timeout=5.0
        )
        try:
            row = connection.execute(
                "SELECT network,signer_account_fingerprint,fence_epoch "
                "FROM schema_meta WHERE singleton=1"
            ).fetchone()
        finally:
            connection.close()
    except sqlite3.Error:
        # A corrupt database may be the reason for the restore. The separately
        # checksummed ledger remains authoritative when its old SQLite mirror
        # cannot be inspected.
        return None
    if row is None:
        return None
    if row[0] != network or row[1] != fingerprint:
        raise RestoreFailure("account_binding_failed")
    epoch = row[2]
    if (
        not isinstance(epoch, int)
        or isinstance(epoch, bool)
        or epoch < 0
        or epoch >= MAX_SQLITE_EPOCH
    ):
        raise RestoreFailure("schema_failed")
    return epoch


def _parse_ledger(path: Path, network: str, fingerprint: str) -> int:
    raw = _read_bounded(path, 1024)
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as exc:
        raise RestoreFailure("ledger_failed") from exc
    marker = text.rfind("checksum=")
    if marker < 0:
        raise RestoreFailure("ledger_failed")
    payload = text[:marker]
    checksum = text[marker + len("checksum=") :]
    if checksum.endswith("\n"):
        checksum = checksum[:-1]
    fields = payload.splitlines()
    if (
        hashlib.sha256(payload.encode("ascii")).hexdigest() != checksum
        or len(fields) != 4
        or fields[0] != LEDGER_MAGIC
        or fields[1] != network
        or fields[2] != fingerprint
        or not fields[3].isascii()
        or not fields[3].isdecimal()
        or fields[3].startswith("0")
    ):
        raise RestoreFailure("ledger_failed")
    epoch = int(fields[3])
    if epoch <= 0 or epoch >= MAX_SQLITE_EPOCH:
        raise RestoreFailure("ledger_failed")
    return epoch


def _ledger_bytes(network: str, fingerprint: str, epoch: int) -> bytes:
    payload = f"{LEDGER_MAGIC}\n{network}\n{fingerprint}\n{epoch}\n"
    return (payload + f"checksum={hashlib.sha256(payload.encode('ascii')).hexdigest()}\n").encode("ascii")


def _persist_ledger(path: Path, network: str, fingerprint: str, epoch: int) -> None:
    descriptor, temporary = _new_temp(path)
    try:
        payload = _ledger_bytes(network, fingerprint, epoch)
        view = memoryview(payload)
        while view:
            written = os.write(descriptor, view)
            if written <= 0:
                raise RestoreFailure("ledger_fsync_failed")
            view = view[written:]
        os.fsync(descriptor)
        os.close(descriptor)
        descriptor = -1
        os.replace(temporary, path)
        os.chmod(path, 0o600, follow_symlinks=False)
        _fsync_directory(path.parent)
    except OSError as exc:
        raise RestoreFailure("ledger_fsync_failed") from exc
    finally:
        if descriptor >= 0:
            os.close(descriptor)
        try:
            temporary.unlink()
        except OSError:
            pass


def _copy_bounded(source: Path, destination: Path, maximum: int) -> None:
    source_fd = os.open(source, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    destination_fd = os.open(destination, os.O_WRONLY | os.O_TRUNC | os.O_CLOEXEC | os.O_NOFOLLOW)
    total = 0
    try:
        while True:
            block = os.read(source_fd, 1024 * 1024)
            if not block:
                break
            total += len(block)
            if total > maximum:
                raise RestoreFailure("size_limit_exceeded")
            view = memoryview(block)
            while view:
                written = os.write(destination_fd, view)
                if written <= 0:
                    raise RestoreFailure("restore_write_failed")
                view = view[written:]
        os.fsync(destination_fd)
    finally:
        os.close(source_fd)
        os.close(destination_fd)


def _install_fence(database: Path, network: str, fingerprint: str, epoch: int) -> None:
    try:
        connection = sqlite3.connect(database, timeout=5.0, isolation_level=None)
        try:
            connection.execute("PRAGMA foreign_keys=ON")
            connection.execute("BEGIN IMMEDIATE")
            changed = connection.execute(
                "UPDATE schema_meta SET fence_epoch=?,fence_counter=0 "
                "WHERE singleton=1 AND network=? AND signer_account_fingerprint=? "
                "AND fence_epoch<? AND quarantined=0",
                (epoch, network, fingerprint, epoch),
            ).rowcount
            if changed != 1:
                raise RestoreFailure("fence_install_failed")
            connection.execute(
                "UPDATE recovery_checkpoint SET fence_epoch=?,fence_counter=0,"
                "reconciliation_complete=0 WHERE singleton=1",
                (epoch,),
            )
            connection.commit()
        except Exception:
            connection.rollback()
            raise
        finally:
            connection.close()
    except RestoreFailure:
        raise
    except sqlite3.Error as exc:
        raise RestoreFailure("fence_install_failed") from exc


def _verify_fence(database: Path, epoch: int) -> None:
    try:
        connection = sqlite3.connect(f"file:{database.as_posix()}?mode=ro", uri=True)
        try:
            token = connection.execute(
                "SELECT fence_epoch,fence_counter FROM schema_meta WHERE singleton=1"
            ).fetchone()
            checkpoint = connection.execute(
                "SELECT fence_epoch,fence_counter,reconciliation_complete "
                "FROM recovery_checkpoint WHERE singleton=1"
            ).fetchone()
            if token != (epoch, 0) or (
                checkpoint is not None and checkpoint != (epoch, 0, 0)
            ):
                raise RestoreFailure("fence_mirror_failed")
            if connection.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
                raise RestoreFailure("integrity_failed")
        finally:
            connection.close()
    except RestoreFailure:
        raise
    except sqlite3.Error as exc:
        raise RestoreFailure("fence_mirror_failed") from exc


def _acquire_writer_lock(database: Path) -> int:
    lock = Path(f"{database}.writer.lock")
    _secure_parent(lock)
    flags = os.O_RDWR | os.O_CREAT | os.O_CLOEXEC | os.O_NOFOLLOW
    try:
        descriptor = os.open(lock, flags, 0o600)
        os.fchmod(descriptor, 0o600)
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise RestoreFailure("writer_lock_failed")
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return descriptor
    except (OSError, BlockingIOError) as exc:
        try:
            os.close(descriptor)
        except (OSError, UnboundLocalError):
            pass
        raise RestoreFailure("writer_lock_failed") from exc


def _atomic_state(path: Path, document: dict[str, Any]) -> None:
    if path.is_symlink():
        raise RestoreFailure("path_policy_failed")
    if path.exists():
        _secure_input(path, maximum=MAX_MANIFEST_BYTES)
    descriptor, temporary = _new_temp(path)
    try:
        payload = (json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n").encode("utf-8")
        view = memoryview(payload)
        while view:
            written = os.write(descriptor, view)
            if written <= 0:
                raise RestoreFailure("write_failed")
            view = view[written:]
        os.fsync(descriptor)
        os.close(descriptor)
        descriptor = -1
        os.replace(temporary, path)
        os.chmod(path, 0o600, follow_symlinks=False)
        _fsync_directory(path.parent)
    finally:
        if descriptor >= 0:
            os.close(descriptor)
        try:
            temporary.unlink()
        except OSError:
            pass


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    temporaries: list[Path] = []
    lock_descriptor: int | None = None
    category = "validation_failed"
    try:
        if args.promote:
            raise RestoreFailure("promotion_refused")
        if os.environ.get("HL_PRIVATE_EGRESS_ENABLED") != "0":
            raise RestoreFailure("private_egress_not_blocked")
        if not NETWORK.fullmatch(args.network) or not FINGERPRINT.fullmatch(args.account_fingerprint):
            raise RestoreFailure("validation_failed")
        if not 1 <= args.max_database_bytes <= MAX_DATABASE_BYTES:
            raise RestoreFailure("validation_failed")
        if not 1 <= args.hook_timeout_seconds <= MAX_HOOK_SECONDS:
            raise RestoreFailure("validation_failed")
        backup = _absolute(args.backup)
        manifest_path = _absolute(args.manifest)
        database = _absolute(args.database)
        ledger = _absolute(args.epoch_ledger)
        signature = _absolute(args.signature) if args.signature else None
        state = _absolute(args.state) if args.state else Path(f"{database}.restore-state.json")
        if len({backup, manifest_path, database, ledger, state}) != 5:
            raise RestoreFailure("path_policy_failed")
        if ledger == Path(f"{database}.writer.lock") or backup == ledger:
            raise RestoreFailure("epoch_exclusion_failed")
        _secure_parent(database)
        _secure_parent(ledger)
        _secure_input(backup, maximum=args.max_database_bytes + 16 * 1024 * 1024)
        _secure_input(manifest_path, maximum=MAX_MANIFEST_BYTES)
        if database.exists() or database.is_symlink():
            _secure_input(database, maximum=args.max_database_bytes)
        _secure_input(ledger, maximum=1024)

        document, manifest_checksum = _load_manifest(manifest_path)
        signed = document["signature"]["external"]
        if args.require_signature and not signed:
            raise RestoreFailure("signature_required")
        if signed:
            if signature is None or not args.verify_command:
                raise RestoreFailure("signature_required")
            _secure_input(signature, maximum=16 * 1024 * 1024)
            _hook(
                _absolute(args.verify_command),
                {
                    "HL_VERIFY_INPUT": os.fspath(manifest_path),
                    "HL_VERIFY_SIGNATURE": os.fspath(signature),
                },
                args.hook_timeout_seconds,
            )
        elif signature is not None or args.verify_command:
            raise RestoreFailure("manifest_failed")

        artifact_checksum, artifact_size = _sha256(
            backup, args.max_database_bytes + 16 * 1024 * 1024
        )
        if (
            artifact_checksum != document["artifact"]["sha256"]
            or artifact_size != document["artifact"]["size"]
        ):
            raise RestoreFailure("checksum_failed")
        encrypted = document["artifact"]["encrypted"]
        if args.require_encryption and not encrypted:
            raise RestoreFailure("encryption_required")
        database_source = backup
        if encrypted:
            if not args.decrypt_command:
                raise RestoreFailure("decryption_required")
            decrypted_fd, decrypted = _new_temp(database)
            os.close(decrypted_fd)
            temporaries.append(decrypted)
            _hook(
                _absolute(args.decrypt_command),
                {
                    "HL_BACKUP_INPUT": os.fspath(backup),
                    "HL_BACKUP_OUTPUT": os.fspath(decrypted),
                },
                args.hook_timeout_seconds,
            )
            os.chmod(decrypted, 0o600)
            database_source = decrypted
        elif args.decrypt_command:
            raise RestoreFailure("manifest_failed")
        database_checksum, database_size = _sha256(database_source, args.max_database_bytes)
        if (
            database_checksum != document["database"]["sha256"]
            or database_size != document["database"]["size"]
        ):
            raise RestoreFailure("checksum_failed")
        if document["account"] != {
            "network": args.network,
            "signer_account_fingerprint": args.account_fingerprint,
        }:
            raise RestoreFailure("account_binding_failed")
        restored_metadata = _validate_database(
            database_source, args.network, args.account_fingerprint, document["database"]
        )

        _service_stopped(
            _absolute(args.service_stopped_command) if args.service_stopped_command else None,
            args.hook_timeout_seconds,
        )
        lock_descriptor = _acquire_writer_lock(database)
        current_ledger_epoch = _parse_ledger(ledger, args.network, args.account_fingerprint)
        existing_database_epoch = _observe_existing_epoch(
            database, args.network, args.account_fingerprint
        )
        if (
            existing_database_epoch is not None
            and existing_database_epoch > current_ledger_epoch
        ):
            raise RestoreFailure("ledger_rollback_detected")
        restored_epoch = restored_metadata["fence_token"]["epoch"]
        if max(current_ledger_epoch, restored_epoch) >= MAX_SQLITE_EPOCH - 1:
            raise RestoreFailure("epoch_exhausted")
        new_epoch = max(current_ledger_epoch, restored_epoch) + 1

        # This fsynced, atomic ledger advance deliberately precedes the first write
        # to any copy of the restored database. A later failure leaves the old
        # database untouched and forces a still newer epoch on retry.
        _persist_ledger(ledger, args.network, args.account_fingerprint, new_epoch)
        if _parse_ledger(ledger, args.network, args.account_fingerprint) != new_epoch:
            raise RestoreFailure("ledger_fsync_failed")

        staging_fd, staging = _new_temp(database)
        os.close(staging_fd)
        temporaries.append(staging)
        _copy_bounded(database_source, staging, args.max_database_bytes)
        _install_fence(staging, args.network, args.account_fingerprint, new_epoch)
        _verify_fence(staging, new_epoch)
        os.chmod(staging, 0o600)
        descriptor = os.open(staging, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
        os.replace(staging, database)
        temporaries.remove(staging)
        _fsync_directory(database.parent)
        _verify_fence(database, new_epoch)

        state_document = {
            "schema_version": 1,
            "manifest_sha256": manifest_checksum,
            "database_sha256_before_fence_install": database_checksum,
            "account_binding": "sha256:"
            + hashlib.sha256(args.account_fingerprint.encode("ascii")).hexdigest()[:16],
            "ledger_epoch_before": current_ledger_epoch,
            "restored_database_epoch": restored_epoch,
            "installed_fence_token": {"epoch": new_epoch, "counter": 0},
            "epoch_ledger_restored": False,
            "writer_lock_excluded": True,
            "service_stopped": True,
            "private_egress_blocked": True,
            "private_admission_blocked": True,
            "readiness_blocked": True,
            "startup_recovery_complete": False,
            "reconciliation_complete": False,
            "promotion_allowed": False,
            "row_counts": restored_metadata["row_counts"],
        }
        _atomic_state(state, state_document)
        category = "success_recovery_required"
        print(
            json.dumps(
                {
                    "success": True,
                    "category": category,
                    "installed_fence_token": {"epoch": new_epoch, "counter": 0},
                    "private_admission_blocked": True,
                    "readiness_blocked": True,
                    "reconciliation_required": True,
                    "promotion_allowed": False,
                },
                sort_keys=True,
                separators=(",", ":"),
            )
        )
        return 0
    except RestoreFailure as exc:
        category = exc.category
    except Exception:
        category = "internal_failure"
    finally:
        if lock_descriptor is not None:
            try:
                fcntl.flock(lock_descriptor, fcntl.LOCK_UN)
                os.close(lock_descriptor)
            except OSError:
                pass
        for temporary in temporaries:
            try:
                temporary.unlink()
            except OSError:
                pass
    print(json.dumps({"success": False, "category": category}, sort_keys=True, separators=(",", ":")))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
