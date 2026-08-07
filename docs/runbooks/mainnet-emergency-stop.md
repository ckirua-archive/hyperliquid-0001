# Mainnet emergency stop

## Declaration and detection

Declare P0 for `CentralEngineIdentityOrNetworkMismatch`, any increase in `central_signer_identity_mismatch_total` or `central_network_identity_mismatch_total`, writer overlap/fenced write, duplicate upstream submission, acknowledged-outcome gap, suspected signer compromise, uncontrolled order flow, risk/kill-switch failure, or inability to determine mainnet exposure.

Mainnet live operation requires all three explicit gates in `/etc/central-engine/central-engine.env`: `HL_NETWORK=mainnet`, `HL_ENABLE_LIVE_ORDERS=1`, and `HL_CONFIRM_MAINNET_LIVE_ORDERS=1`; production egress additionally requires `HL_PRIVATE_EGRESS_ENABLED=1`. Disabling admission is always safer than submitting an unverified cancel or retry.

## Immediate safe containment

1. Declare P0, name incident commander, trading owner, security owner, and scribe. Freeze deployments, failovers, restores, rotations, smoke/soak tests, and client retry.
2. Close public authenticated ingress immediately:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
3. For identity/network mismatch, writer overlap, duplicate submission, audit/store/fence failure, signer compromise, or unknown behavior, stop the writer:
   ```sh
   sudo systemctl stop central-engine.service
   systemctl is-active central-engine.service
   ```
4. Through approved configuration management with two-person authorization, atomically set `HL_ENABLE_LIVE_ORDERS=0` and `HL_CONFIRM_MAINNET_LIVE_ORDERS=0`. Do not change `HL_NETWORK`, identity, signer, risk, endpoint, DB, or epoch values. Keep both units stopped until the installed policy is verified.
5. If account exposure requires exchange-side containment, the named trading owner uses the separately approved mainnet emergency console/control plane: disable account/API trading first, obtain a complete read-only open-order/position/fill snapshot, then cancel only orders proven open for this account. Record exchange order IDs and results. Do not submit market orders or a blind cancel-all.

## Prerequisites for diagnosis or any recovery

- Two-person mainnet authorization and a protected mode-0700 evidence directory.
- Authoritative host/volume inventory proving one writer and one writable encrypted state attachment.
- Read-only mainnet exchange account/history access over the approved private-egress path.
- Security approval if signer/provider/TLS identity is involved; audit/reconciliation owner for every ambiguous request.

## Ordered diagnosis

1. Capture bounded status without leaking configuration values:
   ```sh
   sudo install -d -m 0700 "$IR"
   sudo systemctl show central-engine.service central-engine-proxy.service -p ActiveState -p SubState -p Result -p ExecMainStatus >"$IR/units.txt"
   sudo journalctl -u central-engine.service -u central-engine-proxy.service --since '-1 hour' --no-pager >"$IR/journal.txt"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   findmnt --target /var/lib/central-engine/state >"$IR/state-mount.txt"
   findmnt --target /var/lib/central-engine-epoch >"$IR/epoch-mount.txt"
   ```
2. With engine stopped, validate installed safe gates by exact match:
   ```sh
   sudo grep -q '^HL_NETWORK=mainnet$' /etc/central-engine/central-engine.env
   sudo grep -q '^HL_ENABLE_LIVE_ORDERS=0$' /etc/central-engine/central-engine.env
   sudo grep -q '^HL_CONFIRM_MAINNET_LIVE_ORDERS=0$' /etc/central-engine/central-engine.env
   ```
3. Inspect durable metadata and bound exposure read-only:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; SELECT network,fence_epoch,fence_counter,quarantined FROM schema_meta; SELECT status,count(*) FROM requests GROUP BY status; SELECT disposition,count(*) FROM risk_reservations GROUP BY disposition;'
   ```
4. Prove expected `HL_USER`, public `HL_AGENT_ADDRESS`, signer-derived public address/fingerprint, `HL_NETWORK`, and upstream TLS host all describe the same approved mainnet account. Do not read/fetch the signer secret manually.
5. Compare complete mainnet open orders, fills, cancels, and positions with `requests`, `client_orders`, risk reservations, canonical outcomes, and transactional audit. Follow `ambiguous-submission.md` for every `submit_armed`, `uncertain`, or `accepted` item.
6. Determine cause: client/auth misuse, risk failure, release/config change, writer/lease/fence violation, secret compromise, upstream ambiguity, store/audit failure, or operator action. Branch to the matching runbook without reopening ingress.

## Safe recovery

1. Preserve safe gates (`HL_ENABLE_LIVE_ORDERS=0`, `HL_CONFIRM_MAINNET_LIVE_ORDERS=0`) while repairing the root cause. Revoke compromised signer/provider versions using `secret-rotation.md`; resolve writer/store/audit issues before startup.
2. Start one engine with proxy stopped and live orders disabled so it can validate durable state and perform read-only recovery/reconciliation as supported:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error -w '\nHTTP %{http_code}\n' http://127.0.0.1:8081/ready
   ```
3. Reconcile authoritative exchange state to durable projection. Any unresolved item, audit gap, identity mismatch, or held kill switch blocks promotion.
4. A return to mainnet live trading is a separate reviewed promotion: require incident closure/root cause, fresh risk approval, security/audit approval, signed release/config evidence, complete reconciliation, and two-person authorization. Atomically enable the two live gates through configuration management only then, restart/verify one engine, and start proxy last.
5. Reintroduce a bounded approved client flow; observe all invariants before normal traffic. Never use a diagnostic mainnet order as a health check.

## Verification and invariants

During containment:

- Proxy and engine are inactive when the failure class demands stop; installed live gates are both `0`.
- No new `central_accepted_requests_total`, `submission_emitted` audit event, or upstream order appears after containment time.
- Authoritative exchange snapshot and durable exposure are preserved and reconciled; cancellations are individually evidenced.

Before any promotion:

- Exactly one writer, writable encrypted state mount, lock and lease; full current fence token and monotonic separate epoch ledger.
- Correct mainnet user/agent/signer/network binding; no identity/network mismatch.
- Store/audit/secret/private-egress/upstream/risk/recovery/reconciliation healthy; zero ambiguous backlog; fresh reconciliation.
- `/ready` HTTP 200, `central_ready == 1`, and transactional audit records the operator action. `/live` alone is insufficient.

## Rollback and escalation

Remain stopped if exposure, identity, fence, epoch, audit continuity, or canonical outcomes cannot be proven. Escalate to executive incident command, trading/risk, security/key custody, exchange support, audit/compliance, and storage as applicable. Code rollback uses `deployment-rollback.md`; data restoration uses `backup-restore.md`. Neither authorizes live gates.

## Evidence retention and redaction

Retain exact containment timestamps, approvals, unit/metric/audit sequence and hashes, public account/signer fingerprints, release/config checksums, authoritative exchange snapshot hashes, proven order IDs/cancel results, full-fence counters, and decisions in signed/encrypted immutable storage. Hash client/request identifiers outside restricted custody. Never capture signer/TLS keys, provider responses, workload tokens, signed actions, raw payloads, environment dumps, or epoch ledger contents.

## Forbidden actions

- Never place a test/market order, unrestricted cancel-all, blind replay, retry with a new ID, or direct unsupervised exchange mutation.
- Never change `HL_NETWORK` to hide mismatch, bypass risk/kill switch/audit/readiness, or enable either live gate alone.
- Never force/delete a lease, delete `.writer.lock`, edit durable rows, compare only fence counter, or roll back/restore/edit the epoch ledger.
- Never fetch/log a secret, expose port 8081, connect publicly/directly to the engine, or add plaintext, bearer, secret-provider, client-auth, or egress fallback.
