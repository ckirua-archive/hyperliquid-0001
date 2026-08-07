# Crash, restart, and startup recovery

## Detection and symptoms

Trigger on `CentralEngineNotReady`, `CentralEngineReadinessGuardFailed`, `CentralEngineRecoveryBacklog`, abnormal exit/restart of `central-engine.service`, proxy start-pre readiness timeout, `/live` failure, `/ready` HTTP 503, `central_ready == 0`, or increases in `central_recovery_signals_total{signal=~"unresolved|failed"}` / `central_reconciliation_errors_total`.

`central-engine.service` uses `Restart=on-abnormal`; configuration, signer, workload-secret, or identity failures exit nonzero and intentionally require repair. `central-engine-proxy.service` polls `http://127.0.0.1:8081/ready` for a bounded five-minute recovery window before opening public port 443. Process existence and `/live` never mean writable.

## Immediate safe containment

1. Ensure ingress is closed and suppress restart thrash without bypassing diagnosis:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   sudo systemctl stop central-engine.service
   systemctl is-active central-engine.service central-engine-proxy.service
   ```
2. Freeze deploy, failover, restore, client retry, and manual exchange action. Page service, database/reconciliation, lease/fencing, and trading owners.
3. Preserve `/var/lib/central-engine/state`, `/var/lib/central-engine-epoch`, `/run/central-engine`, and journals. Do not remove a socket, writer lock, WAL, or epoch ledger to make startup pass.

## Prerequisites

- All candidate hosts known and stopped; one writable encrypted state-volume attachment.
- State mount `/var/lib/central-engine/state` and separate epoch mount `/var/lib/central-engine-epoch` satisfy unit `ExecCondition`.
- Correct `/etc/central-engine/central-engine.env`, risk policy, authenticated local secret provider, account/network/signer binding, private egress, durable store/audit, and enough lease lifetime.
- Reconciliation owner available for any `submit_armed`, `uncertain`, or `accepted` row.

## Ordered diagnosis

1. Record exit and startup evidence:
   ```sh
   sudo install -d -m 0700 "$IR"
   sudo systemctl show central-engine.service -p ActiveState -p SubState -p Result -p ExecMainCode -p ExecMainStatus -p NRestarts -p Conditions >"$IR/unit.txt"
   sudo journalctl -u central-engine.service -u central-engine-proxy.service --since '-1 hour' --no-pager >"$IR/journal.txt"
   findmnt --target /var/lib/central-engine/state >"$IR/state-mount.txt"
   findmnt --target /var/lib/central-engine-epoch >"$IR/epoch-mount.txt"
   ```
2. Confirm state source is `/dev/mapper/*`, differs from epoch source, and has only one writable attachment. Check file ownership/mode and lock owner; do not modify:
   ```sh
   sudo stat -c '%n %U:%G %a' /etc/central-engine/central-engine.env /var/lib/central-engine/state /var/lib/central-engine-epoch
   sudo lsof /var/lib/central-engine/state/orders.sqlite3 /var/lib/central-engine/state/orders.sqlite3.writer.lock
   ```
3. If the database can be read safely with engine stopped:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; SELECT schema_version,network,fence_epoch,fence_counter,quarantined FROM schema_meta; SELECT status,count(*) FROM requests GROUP BY status;'
   ```
4. Check the exact readiness reason in the last `/ready` body/metrics: `configuration_invalid`, `signer_unavailable`, `signer_identity_mismatch`, `authentication_unavailable`, `secret_unavailable`, `durable_store_unavailable`, `audit_unavailable`, `writer_lock_unavailable`, `writer_lease_unavailable`, `writer_lease_lost`, `fence_stale`, `private_egress_unavailable`, `upstream_unavailable`, `recovery_failed`, `recovery_work_unowned`, `recovery_work_unresolved`, `initial_reconciliation_failed`, `reconciliation_stale`, `recovery_checkpoint_failed`, `projection_lagged`, `risk_unavailable`, `kill_switch_engaged`, `draining`, `stopped`, or `internal_failure`.
5. Branch to the source runbook: writer/lease/fence, durable store, audit, secret rotation, resource pressure, or ambiguous submission. Configuration/identity mismatch is never transient.
6. Confirm startup bounds remain `HL_RECOVERY_PAGE_LIMIT=64`, `HL_RECOVERY_MAX_PAGES=64`, `HL_RECOVERY_MAX_ATTEMPTS=10`, `HL_RECOVERY_CLAIM_MS=30000`, `HL_DURABILITY_RETRY_LIMIT=10`; do not enlarge them during an incident.

## Recovery

1. Repair the identified dependency/config/storage cause through its approved owner. Preserve the database and epoch ledger.
2. Start exactly one engine while proxy remains stopped:
   ```sh
   sudo systemctl reset-failed central-engine.service
   sudo systemctl start central-engine.service
   systemctl is-active central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error -w '\nHTTP %{http_code}\n' http://127.0.0.1:8081/ready
   ```
3. Observe bounded recovery. The writer must acquire the local lock and account lease, validate/advance fencing as designed, claim recovery work under the full fence token, obtain complete upstream snapshots, transactionally commit recovery/audit, and reconcile projections before readiness.
4. If recovery is unresolved or reaches a configured page/attempt bound, stop and diagnose. Never loop restarts to reset a claim or bound.
5. When every invariant holds, start the proxy and verify it remains active after its readiness precheck:
   ```sh
   sudo systemctl start central-engine-proxy.service
   systemctl is-active central-engine-proxy.service
   ```

## Verification and invariants

- `/live` is HTTP 200 and `/ready` is HTTP 200 with `state=ready`; `central_ready == 1`.
- Exactly one writer/volume/lock/lease exists; `central_lease_held == 1`, remaining lifetime >=15 seconds, and the full `central_fence_epoch`/`central_fence_counter` is current.
- `central_store_healthy == 1`, `central_audit_healthy == 1`, no identity/network mismatch, and private egress/upstream/risk guards are healthy.
- `central_unresolved_recovery_records == 0`, `central_recovery_queue_depth == 0`, no `submit_armed`/`uncertain`/`submission_unknown` backlog, and reconciliation age <=120 seconds.
- Audit contains coherent `readiness_transition` and `recovery_transition` records; no acknowledged outcome is missing or duplicated.

## Rollback and escalation

For a release regression, use `deployment-rollback.md`; retain current state and epoch. Escalate P0 on overlap, stale fence, duplicate submission, corruption, audit gap, identity mismatch, or mainnet uncertainty. If recovery cannot reach all invariants inside its bounded window, keep both units stopped. Availability pressure is not permission to override readiness.

## Evidence retention and redaction

Retain unit exit properties, bounded journals, mount/device identity, crash time/host boot/deployment ID, readiness reason timeline, metric deltas, SQLite check/count output, audit root/sequence, and recovery/reconciliation result. Do not collect cores (the unit has `LimitCORE=0`), environments, secrets, provider responses, signed actions, TLS keys, raw requests/responses, or ledger contents. Hash client/request identifiers and encrypt/restrict evidence.

## Forbidden actions

- No restart loop, readiness override, manual recovery-claim edit, direct SQL, lock/WAL/socket deletion, or `kill -9` as first action.
- No blind replay, request-ID substitution, forced lease, fence-counter-only comparison, or epoch rollback/edit/restore.
- No audit bypass, incomplete reconciliation promotion, public port 8081, direct TCP engine listener, plaintext/bearer/client-auth fallback, or public egress workaround.
