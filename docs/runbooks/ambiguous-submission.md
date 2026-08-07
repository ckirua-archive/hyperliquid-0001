# Ambiguous upstream submission

## Detection and symptoms

The sole `central-engine.service` persists intent before emission. `submit_armed`, `uncertain`, and unresolved `accepted` rows are reconciliation work, never permission to submit again. Trigger on `CentralEngineDuplicateUpstreamSubmission`, `CentralEngineAmbiguousSubmissionBacklog`, `CentralEngineRecoveryFailure`, `CentralEngineReconciliationExpired`, an increase in `central_duplicate_upstream_submissions_total`, `central_recovery_signals_total{signal=~"unresolved|failed"}`, `central_reconciliation_errors_total`, or audit event `reconciliation_ambiguity`. Upstream timeout/disconnect after signing or emission is ambiguous even if the client saw an error.

## Immediate safe containment

1. Stop authenticated ingress; leave the engine running only if it is healthy enough to reconcile:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   curl --silent --show-error http://127.0.0.1:8081/live
   ```
2. Engage the approved kill switch if ambiguity is growing or duplicate submission is observed. Do not send cancel-all until the exchange snapshot and durable projection are reconciled.
3. Freeze deploys, retries, restore, failover, and client replay. Page the trading, reconciliation, risk, and audit owners.
4. If the store, audit sink, or lease is unhealthy, also stop `central-engine.service` and use the corresponding outage runbook.

## Prerequisites

- Dedicated incident and a protected mode-0700 evidence directory.
- Read-only exchange account/order/history access through the approved private-egress path.
- Proven account/network/signer binding and one writer lease.
- Exact correlation keys: hashed principal, request ID, client order ID, action hash, nonce, and durable sequence. Do not paste a signed action or signer secret into a ticket.

## Ordered diagnosis

1. Capture state without changing it:
   ```sh
   sudo install -d -m 0700 "$IR"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   sudo journalctl -u central-engine.service --since '-30 min' --no-pager >"$IR/engine.journal"
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     "SELECT status,count(*) FROM requests GROUP BY status; SELECT disposition,count(*) FROM risk_reservations GROUP BY disposition;" >"$IR/state-counts.txt"
   ```
2. Confirm `central_store_healthy == 1`, `central_audit_healthy == 1`, `central_lease_held == 1`, `central_lease_seconds_remaining >= 15`, and full `central_fence_epoch`/`central_fence_counter` continuity. Otherwise stop the engine; reconciliation cannot safely commit.
3. Bound the affected set:
   ```sh
   sudo -u central-engine sqlite3 -header -column 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     "SELECT request_id,client_order_id,status,attempt_no,nonce,hex(action_hash) AS action_hash,exchange_order_id,reconcile_attempts FROM requests WHERE status IN ('submit_armed','uncertain','accepted') ORDER BY updated_at_ms;"
   ```
   Store this only in the restricted incident directory; redact/hash identifiers before sharing.
4. For each row, query authoritative exchange open orders, fills, cancels, and order history using client-order ID/action hash/account binding. Require a complete, freshness-bounded, pagination-complete snapshot; absence in one endpoint is not proof of non-submission.
5. Correlate durable sequence and audit events in order: `durable_reservation`, `risk_decision`, `signing_decision`, `submission_emitted`, then either `canonical_outcome_committed`/`response_made_durable` or `reconciliation_ambiguity`.
6. Diagnose transport generation, snapshot generation, pagination completeness, and `central_reconciliation_errors_total{code=...}`. Contradictory or incomplete evidence remains ambiguous.

## Recovery

1. Repair private egress/upstream access while admission remains closed; do not alter request rows manually.
2. Let the same single writer claim and reconcile the durable work under its current full fence token. Restart only if the process is failed or stuck and `crash-restart.md` prerequisites are satisfied:
   ```sh
   sudo systemctl start central-engine.service
   watch -n 2 'curl --silent --show-error http://127.0.0.1:8081/metrics | sed -n "/central_unresolved_recovery_records\|central_recovery_queue_depth\|central_reconciliation_age_seconds\|central_ready /p"'
   ```
3. A definitive exchange observation may commit the existing canonical outcome and matching risk transition. An indeterminate observation must remain `uncertain`/`submission_unknown` and keep readiness closed.
4. Do not release risk reservation merely because no immediate exchange match was found. Resolve only from authoritative complete evidence.
5. Start `central-engine-proxy.service` only after the verification invariants hold and incident command approves.

## Verification and invariants

- `central_durable_request_state{state=~"submit_armed|uncertain|accepted"} == 0`, `central_durable_order_state{state=~"submit_armed|uncertain"} == 0`, and `central_risk_disposition{state="submission_unknown"} == 0` for the affected set.
- `central_unresolved_recovery_records == 0`, `central_recovery_queue_depth == 0`, `central_reconciliation_age_seconds <= 120`, and no new reconciliation failure signals.
- Every emitted action has `attempt_no = 1`; `central_duplicate_upstream_submissions_total` does not increase.
- Each terminal outcome, risk disposition, client-order projection, response, and audit chain record agrees transactionally.
- `/ready` is HTTP 200 and `central_ready == 1`; `/live` does not authorize promotion.

## Rollback and escalation

If authoritative evidence is incomplete or contradictory, keep ingress closed and the ambiguous reservation held. Escalate P0 for duplicate evidence; P1 for unresolved backlog or upstream unavailability. Include exchange support with correlation hashes only. Roll back a deployment only through `deployment-rollback.md`; rollback never rewinds the database, fence, nonce, or epoch.

## Evidence retention and redaction

Retain metric deltas, relevant audit sequence/hash, durable-state counts, action-hash/correlation hashes, snapshot generation/freshness/pagination proof, exchange response hashes, deployment ID, and incident decisions. Redact account aliases as policy requires and hash request/principal/client-order IDs outside the restricted evidence store. Never retain credentials, provider payloads, signer key material, signed actions, cookies/tokens, or unnecessary raw order bodies.

## Forbidden actions

- No blind replay, client resend, retry with a new request ID, or direct exchange resubmission.
- No manual SQL update/delete, outcome fabrication, reservation release, nonce reuse, or evidence cherry-picking.
- No forced lease, epoch rollback, audit bypass, or readiness override.
- No mainnet diagnostic order, unrestricted live-order test, cancel-all before reconciliation, or public/plaintext fallback.
