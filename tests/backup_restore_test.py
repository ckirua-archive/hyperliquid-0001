#!/usr/bin/env python3
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
BACKUP = ROOT / "scripts" / "backup_durable_state.py"
RESTORE = ROOT / "scripts" / "restore_durable_state.py"
NETWORK = "testnet"
FINGERPRINT = "4" * 64


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


RESTORE_MODULE = _load("restore_durable_state_for_test", RESTORE)


def _mode_600(path: Path) -> None:
    path.chmod(0o600)


def _create_database(path: Path, epoch: int, request_id: str = "request-1") -> sqlite3.Connection:
    connection = sqlite3.connect(path)
    connection.executescript(
        """
        PRAGMA journal_mode=WAL;
        PRAGMA foreign_keys=ON;
        CREATE TABLE schema_meta(
          singleton INTEGER PRIMARY KEY,
          schema_version INTEGER NOT NULL,
          network TEXT NOT NULL,
          signer_account_fingerprint TEXT NOT NULL,
          fence_epoch INTEGER NOT NULL,
          fence_counter INTEGER NOT NULL,
          durable_sequence INTEGER NOT NULL,
          quarantined INTEGER NOT NULL
        ) STRICT;
        CREATE TABLE requests(
          principal_id TEXT NOT NULL,
          request_id TEXT NOT NULL,
          status TEXT NOT NULL,
          PRIMARY KEY(principal_id,request_id)
        ) WITHOUT ROWID, STRICT;
        CREATE TABLE client_orders(
          principal_id TEXT NOT NULL,
          client_order_id TEXT NOT NULL,
          PRIMARY KEY(principal_id,client_order_id),
          UNIQUE(client_order_id)
        ) WITHOUT ROWID, STRICT;
        CREATE TABLE risk_reservations(reservation_id TEXT PRIMARY KEY) STRICT;
        CREATE TABLE reconciliation_evidence(evidence_id INTEGER PRIMARY KEY) STRICT;
        CREATE TABLE account_lease(
          singleton INTEGER PRIMARY KEY,
          holder BLOB NOT NULL,
          host_boot BLOB NOT NULL,
          fence_epoch INTEGER NOT NULL,
          fence_counter INTEGER NOT NULL,
          lease_generation INTEGER NOT NULL,
          acquired_at_ticks INTEGER NOT NULL,
          renewed_at_ticks INTEGER NOT NULL,
          expires_at_ticks INTEGER NOT NULL,
          takeover_not_before_ticks INTEGER NOT NULL,
          release_reason INTEGER
        ) STRICT;
        CREATE TABLE audit_chain(
          singleton INTEGER PRIMARY KEY,
          sequence INTEGER NOT NULL,
          record_hash BLOB NOT NULL
        ) STRICT;
        CREATE TABLE audit_records(
          audit_sequence INTEGER PRIMARY KEY,
          record_hash BLOB NOT NULL
        ) STRICT;
        CREATE TABLE recovery_baseline(
          principal_id TEXT NOT NULL,
          request_id TEXT NOT NULL,
          fence_epoch INTEGER NOT NULL,
          fence_counter INTEGER NOT NULL,
          snapshot_generation INTEGER NOT NULL,
          PRIMARY KEY(principal_id,request_id)
        ) WITHOUT ROWID, STRICT;
        CREATE TABLE recovery_ambiguities(
          principal_id TEXT NOT NULL,
          request_id TEXT NOT NULL,
          PRIMARY KEY(principal_id,request_id)
        ) WITHOUT ROWID, STRICT;
        CREATE TABLE recovery_projection_outbox(durable_sequence INTEGER PRIMARY KEY) STRICT;
        CREATE TABLE recovery_checkpoint(
          singleton INTEGER PRIMARY KEY,
          fence_epoch INTEGER NOT NULL,
          fence_counter INTEGER NOT NULL,
          lifecycle_generation INTEGER NOT NULL,
          transport_generation INTEGER NOT NULL,
          snapshot_generation INTEGER NOT NULL,
          reconciliation_complete INTEGER NOT NULL
        ) STRICT;
        """
    )
    connection.execute(
        "INSERT INTO schema_meta VALUES(1,3,?,?,?,?,?,0)",
        (NETWORK, FINGERPRINT, epoch, 7, 11),
    )
    connection.execute("INSERT INTO audit_chain VALUES(1,0,?)", (bytes(32),))
    connection.execute(
        "INSERT INTO recovery_checkpoint VALUES(1,?,?,?,?,?,1)",
        (epoch, 7, 2, 3, 4),
    )
    connection.execute(
        "INSERT INTO requests VALUES('principal',?,'uncertain')", (request_id,)
    )
    connection.commit()
    _mode_600(path)
    return connection


def _ledger_bytes(epoch: int) -> bytes:
    payload = f"HL-EPOCH-LEDGER-1\n{NETWORK}\n{FINGERPRINT}\n{epoch}\n"
    return (payload + f"checksum={hashlib.sha256(payload.encode()).hexdigest()}\n").encode()


def _write_ledger(path: Path, epoch: int) -> None:
    path.write_bytes(_ledger_bytes(epoch))
    _mode_600(path)


def _ledger_epoch(path: Path) -> int:
    return int(path.read_text(encoding="ascii").splitlines()[3])


def _hook(path: Path, body: str) -> None:
    path.write_text("#!/usr/bin/env python3\n" + body, encoding="utf-8")
    path.chmod(0o700)


class BackupRestoreTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.root.chmod(0o700)
        self.source = self.root / "source.sqlite3"
        self.backup = self.root / "snapshot.bin"
        self.manifest = self.root / "snapshot.json"
        self.signature = self.root / "snapshot.sig"
        self.target = self.root / "restored.sqlite3"
        self.ledger = self.root / "epoch.ledger"
        self.state = self.root / "restore-state.json"
        self.encrypt = self.root / "encrypt.py"
        self.decrypt = self.root / "decrypt.py"
        self.sign = self.root / "sign.py"
        self.verify = self.root / "verify.py"
        self.stopped = self.root / "stopped.py"
        _hook(
            self.encrypt,
            "import os, pathlib\n"
            "data=pathlib.Path(os.environ['HL_BACKUP_INPUT']).read_bytes()\n"
            "pathlib.Path(os.environ['HL_BACKUP_OUTPUT']).write_bytes(b'ENC1'+data[::-1])\n",
        )
        _hook(
            self.decrypt,
            "import os, pathlib, sys\n"
            "data=pathlib.Path(os.environ['HL_BACKUP_INPUT']).read_bytes()\n"
            "sys.exit(2) if not data.startswith(b'ENC1') else None\n"
            "pathlib.Path(os.environ['HL_BACKUP_OUTPUT']).write_bytes(data[4:][::-1])\n",
        )
        _hook(
            self.sign,
            "import hashlib, os, pathlib\n"
            "data=pathlib.Path(os.environ['HL_SIGN_INPUT']).read_bytes()\n"
            "pathlib.Path(os.environ['HL_SIGN_OUTPUT']).write_text(hashlib.sha256(data).hexdigest())\n",
        )
        _hook(
            self.verify,
            "import hashlib, os, pathlib, sys\n"
            "data=pathlib.Path(os.environ['HL_VERIFY_INPUT']).read_bytes()\n"
            "sig=pathlib.Path(os.environ['HL_VERIFY_SIGNATURE']).read_text()\n"
            "sys.exit(0 if hashlib.sha256(data).hexdigest()==sig else 3)\n",
        )
        _hook(self.stopped, "raise SystemExit(0)\n")

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def _run(self, script: Path, arguments: list[str], *, egress: str | None = None):
        environment = os.environ.copy()
        if egress is not None:
            environment["HL_PRIVATE_EGRESS_ENABLED"] = egress
        return subprocess.run(
            [sys.executable, os.fspath(script), *arguments],
            env=environment,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=15,
            check=False,
        )

    def _backup_args(self, *, encrypted: bool = True, signed: bool = True) -> list[str]:
        result = [
            "--database", os.fspath(self.source),
            "--output", os.fspath(self.backup),
            "--manifest", os.fspath(self.manifest),
            "--network", NETWORK,
            "--account-fingerprint", FINGERPRINT,
            "--epoch-ledger", os.fspath(self.ledger),
        ]
        if encrypted:
            result += ["--encrypt-command", os.fspath(self.encrypt)]
        if signed:
            result += [
                "--sign-command", os.fspath(self.sign),
                "--signature", os.fspath(self.signature),
            ]
        return result

    def _restore_args(self, *, encrypted: bool = True, signed: bool = True) -> list[str]:
        result = [
            "--backup", os.fspath(self.backup),
            "--manifest", os.fspath(self.manifest),
            "--database", os.fspath(self.target),
            "--epoch-ledger", os.fspath(self.ledger),
            "--network", NETWORK,
            "--account-fingerprint", FINGERPRINT,
            "--service-stopped-command", os.fspath(self.stopped),
            "--state", os.fspath(self.state),
        ]
        if encrypted:
            result += ["--decrypt-command", os.fspath(self.decrypt), "--require-encryption"]
        if signed:
            result += [
                "--signature", os.fspath(self.signature),
                "--verify-command", os.fspath(self.verify),
                "--require-signature",
            ]
        return result

    def _make_plain_backup(self, epoch: int = 4) -> sqlite3.Connection:
        source_connection = _create_database(self.source, epoch)
        _write_ledger(self.ledger, max(1, epoch))
        result = self._run(BACKUP, self._backup_args(encrypted=False, signed=False))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return source_connection

    def test_online_encrypted_signed_success_and_blocked_promotion_state(self) -> None:
        connection = _create_database(self.source, 4)
        _write_ledger(self.ledger, 9)
        # This committed WAL row is visible to SQLite's online backup even though
        # the source connection remains open throughout snapshot creation.
        connection.execute("INSERT INTO requests VALUES('principal','wal-row','reserved')")
        connection.commit()
        ledger_before = self.ledger.read_bytes()
        backup_result = self._run(BACKUP, self._backup_args())
        self.assertEqual(backup_result.returncode, 0, backup_result.stdout + backup_result.stderr)
        self.assertEqual(self.ledger.read_bytes(), ledger_before)
        self.assertFalse(Path(f"{self.source}.writer.lock").exists())
        self.assertEqual(self.backup.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.manifest.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.signature.stat().st_mode & 0o777, 0o600)

        restore_result = self._run(RESTORE, self._restore_args(), egress="0")
        self.assertEqual(restore_result.returncode, 0, restore_result.stdout + restore_result.stderr)
        self.assertEqual(_ledger_epoch(self.ledger), 10)
        self.assertEqual(self.target.stat().st_mode & 0o777, 0o600)
        with sqlite3.connect(self.target) as restored:
            self.assertEqual(
                restored.execute("SELECT fence_epoch,fence_counter FROM schema_meta").fetchone(),
                (10, 0),
            )
            self.assertEqual(
                restored.execute(
                    "SELECT fence_epoch,fence_counter,reconciliation_complete FROM recovery_checkpoint"
                ).fetchone(),
                (10, 0, 0),
            )
            self.assertEqual(
                restored.execute("SELECT count(*) FROM requests WHERE request_id='wal-row'").fetchone(),
                (1,),
            )
        state = json.loads(self.state.read_text())
        self.assertFalse(state["epoch_ledger_restored"])
        self.assertTrue(state["private_admission_blocked"])
        self.assertTrue(state["readiness_blocked"])
        self.assertFalse(state["startup_recovery_complete"])
        self.assertFalse(state["reconciliation_complete"])
        self.assertFalse(state["promotion_allowed"])
        connection.close()

    def test_artifact_and_manifest_tamper_are_atomic(self) -> None:
        connection = _create_database(self.source, 4)
        _write_ledger(self.ledger, 8)
        self.assertEqual(self._run(BACKUP, self._backup_args()).returncode, 0)
        target_connection = _create_database(self.target, 20, "target-kept")
        target_connection.close()
        target_before = self.target.read_bytes()
        ledger_before = self.ledger.read_bytes()
        payload = bytearray(self.backup.read_bytes())
        payload[len(payload) // 2] ^= 1
        self.backup.write_bytes(payload)
        _mode_600(self.backup)
        result = self._run(RESTORE, self._restore_args(), egress="0")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "checksum_failed")
        self.assertEqual(self.target.read_bytes(), target_before)
        self.assertEqual(self.ledger.read_bytes(), ledger_before)
        self.assertFalse(self.state.exists())

        # Restoring the artifact but changing the signed manifest is rejected by
        # the external verification hook before ledger or target mutation.
        self.backup.unlink()
        self.manifest.unlink()
        self.signature.unlink()
        self.assertEqual(self._run(BACKUP, self._backup_args()).returncode, 0)
        manifest = json.loads(self.manifest.read_text())
        manifest["database"]["durable_sequence"] += 1
        self.manifest.write_text(json.dumps(manifest), encoding="utf-8")
        _mode_600(self.manifest)
        result = self._run(RESTORE, self._restore_args(), egress="0")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "hook_failed")
        self.assertEqual(self.target.read_bytes(), target_before)
        self.assertEqual(self.ledger.read_bytes(), ledger_before)
        connection.close()

    def test_rollback_uses_epoch_strictly_above_current_ledger(self) -> None:
        connection = self._make_plain_backup(epoch=3)
        _write_ledger(self.ledger, 41)
        newer = _create_database(self.target, 50, "newer-target")
        newer.close()
        target_before = self.target.read_bytes()
        refused = self._run(
            RESTORE,
            self._restore_args(encrypted=False, signed=False),
            egress="0",
        )
        self.assertNotEqual(refused.returncode, 0)
        self.assertEqual(
            json.loads(refused.stdout)["category"], "ledger_rollback_detected"
        )
        self.assertEqual(self.target.read_bytes(), target_before)
        self.assertEqual(_ledger_epoch(self.ledger), 41)
        self.target.unlink()
        result = self._run(
            RESTORE,
            self._restore_args(encrypted=False, signed=False),
            egress="0",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(_ledger_epoch(self.ledger), 42)
        with sqlite3.connect(self.target) as restored:
            self.assertEqual(restored.execute("SELECT fence_epoch,fence_counter FROM schema_meta").fetchone(), (42, 0))
        connection.close()

    def test_permissions_symlink_and_writer_lock_are_enforced(self) -> None:
        connection = _create_database(self.source, 2)
        _write_ledger(self.ledger, 2)
        self.source.chmod(0o666)
        result = self._run(BACKUP, self._backup_args(encrypted=False, signed=False))
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "input_rejected")
        self.assertFalse(self.backup.exists())
        self.source.chmod(0o600)
        self.assertEqual(
            self._run(BACKUP, self._backup_args(encrypted=False, signed=False)).returncode,
            0,
        )
        real_manifest = self.root / "real-manifest.json"
        self.manifest.replace(real_manifest)
        self.manifest.symlink_to(real_manifest)
        result = self._run(
            RESTORE, self._restore_args(encrypted=False, signed=False), egress="0"
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "input_rejected")
        self.manifest.unlink()
        real_manifest.replace(self.manifest)

        lock_path = Path(f"{self.target}.writer.lock")
        lock_path.touch(mode=0o600)
        with lock_path.open("r+") as held:
            import fcntl

            fcntl.flock(held.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            result = self._run(
                RESTORE, self._restore_args(encrypted=False, signed=False), egress="0"
            )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "writer_lock_failed")
        self.assertEqual(_ledger_epoch(self.ledger), 2)
        connection.close()

    def test_interruption_after_fsynced_ledger_keeps_database_atomic_and_retry_advances(self) -> None:
        connection = self._make_plain_backup(epoch=4)
        old_target = self.root / "old.sqlite3"
        old_connection = _create_database(old_target, 4, "old-target")
        old_connection.close()
        old_target.replace(self.target)
        target_before = self.target.read_bytes()
        arguments = self._restore_args(encrypted=False, signed=False)
        with mock.patch.dict(os.environ, {"HL_PRIVATE_EGRESS_ENABLED": "0"}, clear=False):
            with mock.patch.object(
                RESTORE_MODULE,
                "_install_fence",
                side_effect=RESTORE_MODULE.RestoreFailure("injected_interruption"),
            ):
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    code = RESTORE_MODULE.main(arguments)
        self.assertEqual(code, 1)
        self.assertEqual(json.loads(output.getvalue())["category"], "injected_interruption")
        self.assertEqual(_ledger_epoch(self.ledger), 5)
        self.assertEqual(self.target.read_bytes(), target_before)
        self.assertFalse(self.state.exists())

        retry = self._run(RESTORE, arguments, egress="0")
        self.assertEqual(retry.returncode, 0, retry.stdout + retry.stderr)
        self.assertEqual(_ledger_epoch(self.ledger), 6)
        with sqlite3.connect(self.target) as restored:
            self.assertEqual(restored.execute("SELECT fence_epoch FROM schema_meta").fetchone(), (6,))
        connection.close()

    def test_promotion_and_unblocked_egress_are_refused_without_mutation(self) -> None:
        connection = self._make_plain_backup(epoch=4)
        ledger_before = self.ledger.read_bytes()
        arguments = self._restore_args(encrypted=False, signed=False)
        result = self._run(RESTORE, arguments + ["--promote"], egress="0")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "promotion_refused")
        self.assertEqual(self.ledger.read_bytes(), ledger_before)
        self.assertFalse(self.target.exists())
        result = self._run(RESTORE, arguments, egress="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(json.loads(result.stdout)["category"], "private_egress_not_blocked")
        self.assertEqual(self.ledger.read_bytes(), ledger_before)
        connection.close()


if __name__ == "__main__":
    unittest.main()
