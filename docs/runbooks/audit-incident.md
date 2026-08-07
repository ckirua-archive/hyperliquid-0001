# Transactional audit incident

## Detection and symptoms

Trigger on `CentralEngineDurableAcknowledgementGap`, `CentralEngineAuditUnavailable`, `CentralEngineObservabilityDrop`, `CentralEngineAuditRootExportStale`, `central_audit_healthy == 0`, increases in `central_audit_signals_total{signal=~"failed|dropped"}`, `central_audit_failures_total{code=~"invalid_event_type|invalid_decision|missing_required_field|invalid_field|field_too_long|invalid_utf8|forbidden_content|too_many_details|invalid_outcome|sink_unavailable|sink_rejected|receipt_mismatch"}`, `central_acknowledged_outcome_missing_total`, or a missing/mismatched audit chain root.

Structured operational-log drops (`central_observability_drops_total`) are evidence-loss incidents but are distinct from the transactional `audit_records` chain. An acknowledged durable mutation without its matching transactional audit receipt is P0.

## Immediate safe containment
1. Close ingress; record engine readiness separately because stopping the proxy does not change the engine's local readiness:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
2. If `central_audit_healthy == 0`, a receipt mismatch, chain mismatch, or acknowledged-outcome gap exists, stop the writer:
   ```sh
   sudo systemctl stop central-engine.service
   ```
3. Freeze deployment, log retention/pruning, backup deletion, restore, and failover. Page audit/compliance, database, trading, and security owners. Preserve the database and external root exports immutable.

## Prerequisites

- Named incident commander and audit custodian; protected mode-0700 evidence directory.
- All possible writer hosts identified. For chain validation, stop the engine or use the approved online-safe Wave 10 snapshot rather than copying the live SQLite files.
- Access to the immutable external audit-root/export store and release provenance, but not signer or workload credentials.

## Ordered diagnosis

1. Capture bounded operational evidence:
   ```sh
   sudo install -d -m 0700 "$IR"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   sudo journalctl -u central-engine.service --since '-1 hour' --no-pager >"$IR/engine.journal"
   sudo systemctl show central-engine.service -p ActiveState -p SubState -p Result -p ExecMainStatus >"$IR/unit.txt"
   ```
2. With the engine stopped, verify SQLite integrity and chain metadata without exporting event bodies:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; SELECT sequence,hex(record_hash) FROM audit_chain; SELECT count(*),min(audit_sequence),max(audit_sequence) FROM audit_records;'
   ```
3. Use the approved audit-chain verifier against a signed, online-safe snapshot. Verify every `previous_record_hash`/`record_hash`, contiguous `audit_sequence`, the `audit_chain` head, and the last immutable exported root. Never “fix” a mismatch by updating a hash.
4. Bound the gap by counter delta and event class. Required event names include `durable_reservation`, `risk_decision`, `risk_reservation_transition`, `lease_acquired`, `lease_renewal_lost`, `fenced_write_rejected`, `signing_decision`, `submission_emitted`, `canonical_outcome_committed`, `response_made_durable`, `reconciliation_correction`, `reconciliation_ambiguity`, `configuration_validation`, `signer_loaded`, `signer_rotation`, `backup_completed`, `restore_completed`, `readiness_transition`, `recovery_transition`, and `operator_break_glass`.
5. For acknowledgement gaps, correlate `requests.durable_sequence`, canonical outcome, and audit sequence/hash. Do not copy `response_json` or `encoded_event` into chat/tickets.
6. Determine whether the problem is transactional sink failure, validation rejection, receipt mismatch, database corruption, external export failure, monitoring scrape failure, or bounded structured-log drop. A healthy log shipper does not prove transactional audit health.
7. If any credential-like content may have entered an event or evidence system, stop exports, restrict access, invoke security incident response, and rotate using `secret-rotation.md`; do not reproduce the value to prove exposure.

## Recovery

1. Repair capacity, storage, permissions, export destination, or release defect without mutating historical records.
2. For a release defect, perform `deployment-rollback.md`; retain the existing DB/epoch ledger and let the compatible binary recover normally.
3. For corruption or lost DB, follow `backup-restore.md`; require signed/encrypted backup validation and audit-root continuity.
4. Start one engine with proxy stopped. Let recovery and reconciliation append only new, valid audit records:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/ready
   ```
5. Export and sign the new chain head through the approved immutable exporter. Record the incident gap/decision as `operator_break_glass` only through the normal audited operator path; it cannot backfill missing historical truth.
6. Promote `central-engine-proxy.service` only after the audit custodian and incident commander approve every invariant.

## Verification and invariants

- `central_audit_healthy == 1`, `central_store_healthy == 1`, and no new audit failures/signals or acknowledged-outcome gaps.
- SQLite integrity is `ok`; audit sequences are contiguous; calculated chain head equals `audit_chain.record_hash` and the immutable export lineage.
- Every acknowledged mutation has a canonical durable outcome and matching transactional audit record; audit and state mutation share the transaction boundary.
- `central_audit_root_export_age_seconds <= 93600` and the export signature/retention lock validate.
- Recovery backlog is zero, reconciliation is fresh, and `/ready` returns HTTP 200 before ingress resumes.

## Rollback and escalation

A chain mismatch, receipt mismatch, missing acknowledged outcome, or credential exposure is P0. Keep service unavailable until audit/security ownership accepts containment. If continuity cannot be established, preserve the last verified root and explicitly document the untrusted interval; never silently declare a new root authoritative. Code rollback cannot rewrite evidence.

## Evidence retention and redaction

Retain calculated/exported roots, sequence ranges, hashes, verifier version/output, metric deltas, release/deployment ID, unit logs, and custodian decisions in immutable signed/encrypted storage. Share only hashed correlation identifiers. Never retain or print secrets, workload tokens, TLS keys, signed actions, raw requests/responses, provider payloads, `encoded_event`, or unnecessary personal/account data. Record evidence checksums and access history.

## Forbidden actions

- No audit disable flag, sink bypass, acceptance without a durable receipt, hash rewrite, record deletion, gap renumbering, or fabricated event.
- No log-only substitute for transactional audit and no new-root declaration that hides a gap.
- No blind replay, forced lease, epoch rollback, manual SQL repair, readiness override, or public/plaintext fallback.
- Never log a secret or reveal it in diagnostics, tickets, commands, screenshots, or evidence filenames.
