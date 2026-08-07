# Writer lease and fencing incident

## Detection, symptoms, and safety model

`central-engine.service` is the only writer. It owns `/var/lib/central-engine/state/orders.sqlite3.writer.lock`, the durable account lease, and the full fence token `(fence_epoch,fence_counter)`. `central-engine-proxy.service` only forwards authenticated mTLS traffic to `/run/central-engine/client.sock`; it is never a writer.

Treat any of these as an incident: `CentralEngineWriterOverlap`, `CentralEngineFencedWrite`, `CentralEngineLeaseUnavailable`, `CentralEngineLeaseRenewalFailure`, `central_lease_held != 1`, `central_lease_seconds_remaining < 15`, an increase in `central_lease_signals_total{signal="fenced"}`, `central_store_errors_total{code="stale_fence"}`, or audit events `lease_renewal_lost` / `fenced_write_rejected`.

## Immediate safe containment

1. Page the trading incident commander and storage owner. Freeze deployment, failover, restore, and automation.
2. Close ingress on **every suspected host**, without deciding which writer is valid:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   curl --fail --silent --show-error http://127.0.0.1:8081/live
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
3. For overlap or a fenced write, stop `central-engine.service` on every suspected host. Do not leave a presumed winner running:
   ```sh
   sudo systemctl stop central-engine.service
   systemctl is-active central-engine.service central-engine-proxy.service
   ```
4. Preserve the encrypted state volume and `/var/lib/central-engine-epoch` in place. Do not detach, clone, mount read/write elsewhere, or start a replacement.

## Prerequisites to diagnose or recover

- Named incident commander, storage owner, and exchange/reconciliation owner.
- Host inventory proving all possible writers and the single writable attachment of `/var/lib/central-engine/state`.
- Root access and a protected evidence directory (`IR=/var/lib/incident/<ticket>`), mode `0700`.
- A maintenance window with client admission closed. Mainnet recovery additionally requires the emergency-stop runbook.

## Ordered diagnosis

1. Record unit state and bounded logs before restarting anything:
   ```sh
   sudo install -d -m 0700 "$IR"
   sudo systemctl show central-engine.service -p Id -p ActiveState -p SubState -p Result -p ExecMainStatus >"$IR/unit.txt"
   sudo systemctl show central-engine-proxy.service -p ActiveState -p SubState >>"$IR/unit.txt"
   sudo journalctl -u central-engine.service --since '-30 min' --no-pager >"$IR/engine.journal"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   ```
2. On every candidate host, prove mount identity and exclusivity:
   ```sh
   findmnt --target /var/lib/central-engine/state
   findmnt --target /var/lib/central-engine-epoch
   sudo lsof /var/lib/central-engine/state/orders.sqlite3 /var/lib/central-engine/state/orders.sqlite3.writer.lock
   ```
   The state source must be `/dev/mapper/*`; the state and epoch sources must differ; exactly one host may have the state filesystem writable.
3. With all engines stopped, inspect metadata read-only:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; SELECT network,fence_epoch,fence_counter,quarantined FROM schema_meta; SELECT fence_epoch,fence_counter,lease_generation,release_reason FROM account_lease;'
   ```
4. Compare the database `fence_epoch` with the separately retained `/var/lib/central-engine-epoch/epoch.ledger` using the approved epoch-ledger tooling. Never print or edit the ledger. Confirm the complete token, not the counter alone.
5. Correlate `lease_acquired`, `lease_renewal_lost`, `lease_released`, and `fenced_write_rejected` audit records with host boot IDs, deployment IDs, and the metrics captured from every host.
6. Establish whether any request reached `submit_armed`, `uncertain`, or `accepted` during overlap:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     "SELECT status,count(*) FROM requests WHERE status IN ('submit_armed','uncertain','accepted') GROUP BY status;"
   ```
   If nonzero, branch to `ambiguous-submission.md` before promotion.

## Recovery

1. Correct the source cause: remove every extra writable volume attachment and disable stale orchestration/deployment targets. Verify all engines remain stopped.
2. Select the survivor only from storage identity, monotonic epoch, complete fence token, and audit evidence—not wall clock or operator preference.
3. If storage was restored or its epoch trails the separate ledger, follow `backup-restore.md`; its restore script must advance and fsync the ledger before restored state can mutate.
4. Start exactly one engine while the proxy stays stopped:
   ```sh
   sudo systemctl start central-engine.service
   systemctl is-active central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error http://127.0.0.1:8081/ready
   ```
5. Allow bounded startup recovery and reconciliation to finish. Do not start another candidate to “see which wins.”
6. After every invariant below holds for the incident observation window, start the proxy:
   ```sh
   sudo systemctl start central-engine-proxy.service
   systemctl is-active central-engine-proxy.service
   ```

## Verification and invariants

- Exactly one `central-engine.service` exists against the account/volume, one writable state attachment, and one `.writer.lock` owner.
- `/ready` returns HTTP 200 with state `ready`; `/live` alone is insufficient.
- `central_lease_held == 1`, `central_lease_seconds_remaining >= 15`, and database/current metrics agree on both `central_fence_epoch` and `central_fence_counter`.
- `central_store_healthy == 1`, `central_audit_healthy == 1`, `central_ready == 1`, `central_reconciliation_age_seconds <= 120`, `central_unresolved_recovery_records == 0`, and `central_recovery_queue_depth == 0`.
- No new `central_lease_errors_total`, `central_lease_signals_total{signal="fenced"}`, or `central_store_errors_total{code="stale_fence"}` increments.
- Every accepted outcome remains durably represented and transactionally audited.

## Rollback and escalation

If exclusivity, ledger monotonicity, full-fence equality, audit continuity, or reconciliation cannot be proven, stop proxy and engine and remain unavailable. Escalate P0 to the storage, identity/fencing, audit, and exchange owners. Recovery means fail-closed service restoration; there is no forced-leader rollback.

## Evidence retention and redaction

Retain unit state, mount device IDs, host boot IDs, deployment IDs, metric snapshots, ledger verification result, audit sequence/hash, and reconciliation counts under the incident retention policy. Hash principal/request/client-order identifiers before export. Do not collect signer material, provider responses, bearer/workload tokens, TLS keys, raw signed actions, full order payloads, or the ledger contents. Restrict the evidence directory and record its checksums.

## Forbidden actions

- Never force, delete, shorten, or fabricate a lease; never delete `.writer.lock`.
- Never decrement, replace, copy, restore, or hand-edit `epoch.ledger`.
- Never compare or restore only `fence_counter`; the full token is mandatory.
- Never replay a `submit_armed`, `uncertain`, or `accepted` request.
- Never bypass audit, reconciliation, `/ready`, mTLS, the Unix socket, or private egress.
- Never expose port `8081` or add TCP/plaintext/public fallback.
