# Durable SQLite store outage

## Detection and symptoms

Trigger on `CentralEngineStoreUnavailable`, `central_store_healthy == 0`, `central_ready == 0` with readiness reason `durable_store_unavailable`, or an increase in `central_store_errors_total{boundary=~"reserve|risk|arm|terminal_commit|recovery_claim|recovery_commit|epoch_install",code=~"busy|io|full|corrupt|account_mismatch|stale_fence|invalid_transition|invalid_record|divergent_outcome|unavailable"}`. Filesystem I/O errors, a full encrypted volume, failed `PRAGMA quick_check`, or a missing writer lock are also incidents.

The database is `/var/lib/central-engine/state/orders.sqlite3`; its account-scoped lock is `/var/lib/central-engine/state/orders.sqlite3.writer.lock`. `/var/lib/central-engine-epoch/epoch.ledger` is separate monotonic fencing state, not application-backup content.

## Immediate safe containment

1. Close ingress, then stop the writer to prevent further attempted mutations:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   sudo systemctl stop central-engine.service
   systemctl is-active central-engine.service central-engine-proxy.service
   ```
2. Freeze deploy, failover, backup pruning, restore, filesystem repair, and volume automation. Page storage, database, reconciliation, audit, and trading owners.
3. Preserve the existing state and epoch mounts. If corruption or media failure is suspected, prohibit any read/write attachment outside the designated host.

## Prerequisites

- All possible writers confirmed stopped; no process owns the database or `.writer.lock`.
- Protected incident directory and current device/mount inventory.
- Storage owner approval before filesystem actions; restore owner approval before invoking Wave 10 restore.
- For restart: one writable encrypted state volume, separate non-restored epoch volume, correct account/network/signer identity, and private egress.

## Ordered diagnosis

1. Capture unit and kernel evidence:
   ```sh
   sudo install -d -m 0700 "$IR"
   sudo systemctl show central-engine.service -p Result -p ExecMainStatus -p ActiveState -p SubState >"$IR/unit.txt"
   sudo journalctl -u central-engine.service --since '-1 hour' --no-pager >"$IR/engine.journal"
   sudo journalctl -k --since '-1 hour' --no-pager >"$IR/kernel.journal"
   findmnt --target /var/lib/central-engine/state >"$IR/state-mount.txt"
   findmnt --target /var/lib/central-engine-epoch >"$IR/epoch-mount.txt"
   df -h /var/lib/central-engine/state /var/lib/central-engine-epoch >"$IR/space.txt"
   df -i /var/lib/central-engine/state /var/lib/central-engine-epoch >"$IR/inodes.txt"
   ```
2. Verify the state mount source is encrypted (`/dev/mapper/*`), differs from the epoch mount, and is writable on only this host. Check owner/mode without changing them:
   ```sh
   sudo stat -c '%n %U:%G %a %s' /var/lib/central-engine/state /var/lib/central-engine/state/orders.sqlite3 /var/lib/central-engine-epoch/epoch.ledger
   sudo lsof /var/lib/central-engine/state/orders.sqlite3 /var/lib/central-engine/state/orders.sqlite3.writer.lock
   ```
3. With the engine stopped, run non-mutating SQLite checks:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; PRAGMA foreign_key_check; SELECT schema_version,network,fence_epoch,fence_counter,quarantined FROM schema_meta;'
   ```
   Any output other than `ok` from `quick_check`, any foreign-key row, or `quarantined=1` blocks restart.
4. Classify the failure from the metric label and logs: capacity/inodes, permissions/read-only mount, busy/extra writer, I/O/media, corrupt DB, account mismatch, stale fence, or invalid/divergent record. Do not treat `busy` as permission to delete a lock.
5. Count ambiguous/recovery work read-only:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     "SELECT status,count(*) FROM requests WHERE status IN ('submit_armed','uncertain','accepted') GROUP BY status; SELECT disposition,count(*) FROM risk_reservations WHERE disposition='submission_unknown';"
   ```
6. Verify the epoch ledger with the approved ledger/Wave 10 tooling without printing it. Compare the complete database fence token and ledger epoch; never infer validity from modification time.

## Recovery

- Capacity/permissions/mount incident: remove only unrelated, approved data outside both state directories; restore the declared mount and ownership through configuration management. Do not delete SQLite WAL/SHM/lock files by hand.
- Extra writer: use `writer-lease.md`; do not choose a survivor locally.
- Corruption/media/account/epoch incident: use `backup-restore.md`. The Wave 10 restore must verify signature/encryption/checksums and account/network binding, exclude the epoch ledger, and strictly advance+fsync that ledger before any restored mutation.

After the source cause is fixed:

1. Keep proxy stopped; start one engine:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error http://127.0.0.1:8081/ready
   ```
2. Allow startup recovery/reconciliation to complete. Follow `ambiguous-submission.md` for any ambiguous rows.
3. Start the proxy only after all invariants hold:
   ```sh
   sudo systemctl start central-engine-proxy.service
   ```

## Verification and invariants

- `PRAGMA quick_check` returns exactly `ok`; `PRAGMA foreign_key_check` returns no rows.
- `central_store_healthy == 1`, `central_audit_healthy == 1`, `central_lease_held == 1`, and no new store errors.
- The runtime and transactional store agree on full `(fence_epoch,fence_counter)`; the epoch ledger is monotonic and separately retained.
- `central_unresolved_recovery_records == 0`, `central_recovery_queue_depth == 0`, no ambiguous risk dispositions, and reconciliation age is at most 120 seconds.
- `/ready` is HTTP 200 with state `ready` and `central_ready == 1` before proxy promotion.

## Rollback and escalation

If integrity, exclusive attachment, identity binding, audit continuity, full fencing, or reconciled outcomes cannot be proven, keep both units stopped. Escalate immediately on corruption, divergent outcome, account mismatch, stale fence, or lost media. Restore only through the signed/encrypted backup process; “rollback” never means copying an old DB over a live one.

## Evidence retention and redaction

Retain unit/kernel logs, mount device IDs, capacity/inode output, file metadata, check results, schema/fence counters, error metric deltas, backup/restore IDs, audit root/sequence, and recovery counts. Store no database copy in the ticket. Do not export `encoded_event`, response JSON, raw requests, credentials, signer data, provider responses, TLS keys, or `epoch.ledger`; use approved encrypted evidence storage and hashes.

## Forbidden actions

- Never delete `.writer.lock`, `-wal`, or `-shm`; never run `VACUUM`, `.recover`, writable `PRAGMA`, or ad-hoc SQL on production.
- Never force a lease, attach the state volume read/write twice, or bypass `ExecCondition`.
- Never restore, replace, edit, decrement, or copy `epoch.ledger` from application backup.
- Never replay ambiguous submissions, bypass transactional audit/reconciliation/readiness, or expose public/plaintext fallback.
