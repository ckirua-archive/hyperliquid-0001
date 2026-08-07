# Durable-state backup and restore

## Scope, detection, and safety model

Wave 10 provides exactly `scripts/backup_durable_state.py` and `scripts/restore_durable_state.py`. They protect `/var/lib/central-engine/state/orders.sqlite3`. They **exclude** `/var/lib/central-engine-epoch/epoch.ledger` and `/var/lib/central-engine/state/orders.sqlite3.writer.lock` by design. Trigger backup response on `CentralEngineBackupStale`, `central_backup_age_seconds > 600`, `central_backup_verification_success == 0`, or failed external signing/encryption/retention. Trigger restore planning only for proven database loss/corruption or an approved isolated drill; `CentralEngineRestoreDrillStale` means schedule a drill, not restore production.

A backup is an online SQLite snapshot, never a file copy of a live DB/WAL. A restore is not promotion: it advances the separately retained epoch first, installs a complete fence token, forces recovery/reconciliation incomplete, and emits `promotion_allowed=false`.

## Immediate safe containment

For failed backup, keep service running only if store/audit/lease health is intact; freeze backup pruning and page backup/storage owners. For suspected state loss/corruption or any restore:

```sh
sudo systemctl stop central-engine-proxy.service
sudo systemctl stop central-engine.service
systemctl is-active central-engine.service central-engine-proxy.service
```

Freeze deploy, failover, volume clone, retention deletion, and client retry. Preserve the current encrypted state mount, separate epoch mount, external backup object, manifest, signature, and audit-root export. Set both live-order gates to `0` through approved configuration management for production recovery.

## Prerequisites

### Backup

- Signed release checkout containing the exact Wave 10 script; secure absolute output/manifest/signature paths on an owner-only filesystem, all nonexistent.
- Independently approved `NETWORK` and lowercase 64-hex `ACCOUNT_FINGERPRINT` for the account binding.
- Approved owner-controlled encryption and signing executables. The encryption hook receives only `HL_BACKUP_INPUT`/`HL_BACKUP_OUTPUT`; signing receives only `HL_SIGN_INPUT`/`HL_SIGN_OUTPUT`. Hooks must not use shell interpolation, stdout/stderr, or credentials in arguments.
- Encrypted, signed, immutable external object retention configured; backup artifact and manifest must not remain as an unprotected local retention strategy.

### Restore

- P0/change owner, storage/database, fencing, audit, reconciliation, trading, and security approvals; two-person control.
- `central-engine.service` stopped on all candidate hosts, proxy stopped, private egress blocked, and one writable encrypted state attachment.
- Existing separate `/var/lib/central-engine-epoch/epoch.ledger` intact and verified. It must never come from the backup/clone.
- Approved backup, manifest, external signature, verifier, decryptor, expected network/fingerprint, and immutable audit-root lineage.
- Protected owner-only restore workspace and enough space. Paths and hook executables are absolute, regular, owner-controlled, and not group/world writable.

## Online backup procedure

1. Confirm health and binding before backup:
   ```sh
   curl --fail --silent --show-error http://127.0.0.1:8081/ready
   curl --silent --show-error http://127.0.0.1:8081/metrics | sed -n '/central_store_healthy\|central_audit_healthy\|central_lease_held\|central_fence_epoch\|central_fence_counter/p'
   findmnt --target /var/lib/central-engine/state
   findmnt --target /var/lib/central-engine-epoch
   ```
   Require state and epoch to be different mounts and the state source to be encrypted.
2. Set owner-only absolute destinations and approved hook executable paths in the operator session. Do not put hook credentials or keys in arguments/environment. Run from the signed release checkout:
   ```sh
   umask 077
   test -n "${NETWORK:?approved network required}"
   test -n "${ACCOUNT_FINGERPRINT:?approved 64-hex fingerprint required}"
   test -n "${BACKUP_FILE:?absolute new backup path required}"
   test -n "${MANIFEST_FILE:?absolute new manifest path required}"
   test -n "${SIGNATURE_FILE:?absolute new signature path required}"
   test -n "${ENCRYPT_HOOK:?absolute approved executable required}"
   test -n "${SIGN_HOOK:?absolute approved executable required}"
   sudo -u central-engine ./scripts/backup_durable_state.py \
     --database /var/lib/central-engine/state/orders.sqlite3 \
     --output "$BACKUP_FILE" --manifest "$MANIFEST_FILE" \
     --network "$NETWORK" --account-fingerprint "$ACCOUNT_FINGERPRINT" \
     --epoch-ledger /var/lib/central-engine-epoch/epoch.ledger \
     --encrypt-command "$ENCRYPT_HOOK" \
     --sign-command "$SIGN_HOOK" --signature "$SIGNATURE_FILE" \
     --hook-timeout-seconds 60
   ```
3. The script uses SQLite online backup, validates schema v3, `PRAGMA integrity_check`, foreign keys, account/network, quarantine state, complete fence token, audit head, identities, row counts, and checksums. It refuses output overwrite and records exclusions `epoch_ledger` and `writer_lock`.
4. Upload artifact, manifest, and external signature through the approved encrypted external-storage channel; enable immutable retention. Verify stored-object checksums and signature independently, then remove local staging only under retention policy after remote verification.
5. Record the backup ID/manifest hash, external object version/retention proof, complete fence token, audit root/sequence, and `backup_completed` audit/export evidence. Confirm `central_backup_verification_success == 1` and freshness updates.

## Ordered restore diagnosis and selection

1. Capture unit/mount/database evidence and establish why restore is necessary. Do not restore over a transient mount, permissions, capacity, lease, or release problem.
2. Select the newest immutable backup whose external signature, encryption, checksum, network/fingerprint, audit root, schema, and retention lineage all verify. A newer unverified artifact is unusable.
3. Prove both units stopped, private ingress closed, `HL_PRIVATE_EGRESS_ENABLED=0` for the restore process, one writable state attachment, and a separate existing epoch ledger.
4. Retain the pre-restore state device/object under incident hold. Do not copy its epoch ledger into the restore set.

## Restore procedure: exact exclusion and epoch advance sequence

1. Through configuration management, keep `HL_ENABLE_LIVE_ORDERS=0`, `HL_CONFIRM_MAINNET_LIVE_ORDERS=0`, and private egress disabled. Confirm service stopped:
   ```sh
   test "$(systemctl show -p ActiveState --value central-engine.service)" != active
   findmnt --target /var/lib/central-engine/state
   findmnt --target /var/lib/central-engine-epoch
   sudo lsof /var/lib/central-engine/state/orders.sqlite3 /var/lib/central-engine/state/orders.sqlite3.writer.lock
   ```
2. Set approved absolute paths/hooks. The verify hook receives `HL_VERIFY_INPUT`/`HL_VERIFY_SIGNATURE`; decrypt receives `HL_BACKUP_INPUT`/`HL_BACKUP_OUTPUT`; an optional stop hook receives `HL_SERVICE_NAME=central-engine.service`. Run from the signed release checkout:
   ```sh
   umask 077
   test -n "${NETWORK:?approved network required}"
   test -n "${ACCOUNT_FINGERPRINT:?approved fingerprint required}"
   test -n "${BACKUP_FILE:?absolute backup path required}"
   test -n "${MANIFEST_FILE:?absolute manifest path required}"
   test -n "${SIGNATURE_FILE:?absolute signature path required}"
   test -n "${VERIFY_HOOK:?absolute approved executable required}"
   test -n "${DECRYPT_HOOK:?absolute approved executable required}"
   HL_PRIVATE_EGRESS_ENABLED=0 sudo -u central-engine --preserve-env=HL_PRIVATE_EGRESS_ENABLED \
     ./scripts/restore_durable_state.py \
     --backup "$BACKUP_FILE" --manifest "$MANIFEST_FILE" \
     --signature "$SIGNATURE_FILE" --verify-command "$VERIFY_HOOK" --require-signature \
     --decrypt-command "$DECRYPT_HOOK" --require-encryption \
     --database /var/lib/central-engine/state/orders.sqlite3 \
     --epoch-ledger /var/lib/central-engine-epoch/epoch.ledger \
     --network "$NETWORK" --account-fingerprint "$ACCOUNT_FINGERPRINT" \
     --state /var/lib/central-engine/state/orders.sqlite3.restore-state.json \
     --hook-timeout-seconds 60
   ```
   Do not pass `--promote`; it is always refused. Without `--service-stopped-command`, the script checks exact `central-engine.service` through systemd.
3. Confirm the script’s strict order from its signed output/state:
   - verify signed manifest, encrypted artifact/checksums, schema/account binding, SQLite integrity/foreign keys, complete restored fence, audit head, and row identities read-only;
   - prove service stopped and private egress blocked; acquire `/var/lib/central-engine/state/orders.sqlite3.writer.lock`;
   - parse the **existing separate** ledger; compute `new_epoch = max(existing_ledger_epoch, restored_database_epoch) + 1`;
   - atomically write and fsync `epoch.ledger` and fsync `/var/lib/central-engine-epoch` **before any restored database mutation**;
   - stage the restored DB, then in the first `BEGIN IMMEDIATE` mirror the exact full token `(new_epoch,0)` into `schema_meta` and `recovery_checkpoint`, set `reconciliation_complete=0`, verify, atomically replace the DB, and fsync its directory;
   - write restore state with `epoch_ledger_restored=false`, `startup_recovery_complete=false`, `reconciliation_complete=false`, `private_admission_blocked=true`, `readiness_blocked=true`, and `promotion_allowed=false`.
4. Any failure after ledger advance is fail-safe: do not decrement it. Repair the stated category and rerun the whole script, which must advance to a still newer epoch.

## Recovery, verification, and promotion

1. Keep proxy and both live-order gates closed. Keep private egress blocked through completion of the restore command. Verify the restore-state file is owner-only and says `promotion_allowed=false`; verify SQLite read-only:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA integrity_check; PRAGMA foreign_key_check; SELECT network,fence_epoch,fence_counter,quarantined FROM schema_meta; SELECT fence_epoch,fence_counter,reconciliation_complete FROM recovery_checkpoint;'
   ```
   Integrity must be `ok`, foreign-key output empty, quarantine `0`, and both full tokens equal `(new_epoch,0)`.
2. To perform required startup recovery, authorize private **read/reconciliation** connectivity through the normal reviewed private-egress control while `HL_ENABLE_LIVE_ORDERS=0`, `HL_CONFIRM_MAINNET_LIVE_ORDERS=0`, and the proxy remains stopped. Set `HL_PRIVATE_EGRESS_ENABLED=1` through configuration management; do not introduce a public endpoint or unrestricted route.
3. Start exactly one engine, proxy stopped. Startup must acquire a new valid lease/fence, run bounded recovery, obtain complete upstream snapshots, reconcile every durable/ambiguous/risk/audit projection, and write transactional `restore_completed`/recovery evidence:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error -w '\nHTTP %{http_code}\n' http://127.0.0.1:8081/ready
   ```
4. Require `central_store_healthy == 1`, `central_audit_healthy == 1`, `central_lease_held == 1`, full runtime/store fence equality, zero unresolved/recovery/ambiguous backlog, fresh reconciliation <=120 seconds, and no duplicate/ack gap/fenced-write/identity mismatch.
5. Only after recovery and reconciliation are transactionally complete may incident command authorize normal deployment promotion. Live-order gates require their separate reviewed promotion. Start proxy last and require `/ready` HTTP 200.
6. For an isolated drill, never attach production writable state, never enable production egress/live gates, and destroy the isolated restored DB under policy while retaining redacted proof. Update `central_restore_drill_age_seconds` only from verified drill evidence.

## Rollback and escalation

There is no epoch rollback. If restore validation, ledger fsync, full-token mirror, audit continuity, startup recovery, or reconciliation fails, stop both units and preserve all artifacts. Escalate P0 to storage/fencing/database/audit/trading/security. Re-run from a verified backup only; each attempt advances the retained ledger. Never reinstall the pre-restore database without running the same strict restore protocol.

## Evidence retention and redaction

Retain manifest/signature/object version, checksums, hook executable hashes, script/release ID, immutable-retention proof, expected binding, row counts, audit root/sequence, old/restored/installed **numeric** fence tokens, restore-state, verification output, approvals, and recovery/reconciliation proof in signed/encrypted evidence storage. Never retain encryption/signing keys, hook credentials, provider tokens/responses, signer/TLS material, raw requests/responses, signed actions, or ledger contents. Hash client/order/request identifiers.

## Forbidden actions

- Never `cp` a live SQLite DB/WAL, filesystem-snapshot it without SQLite coordination, or upload an unsigned/unencrypted artifact.
- Never include, restore, clone, replace, edit, decrement, or copy `epoch.ledger`; never restore `.writer.lock`.
- Never bypass signature/encryption/account/integrity/service-stop/private-egress checks, use `--promote`, or hand-edit restore state.
- Never mutate restored DB before strict ledger advance+file/directory fsync; never mirror only a counter or mismatched fence.
- Never blind replay, force a lease, bypass audit/recovery/reconciliation/readiness, enable unrestricted live orders, or add public/plaintext/secret fallback.
