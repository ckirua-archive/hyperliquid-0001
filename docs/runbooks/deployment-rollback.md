# Deployment rollback

## Detection and symptoms

Use for a release-correlated `CentralEngineAvailabilityBurn`, `CentralEngineP99LatencyHigh`, crash/not-ready regression, new audit/store/reconciliation failure, proxy validation failure, or invariant regression. Rollback changes only pinned executable/config artifacts; it never rewinds durable state, audit, nonce, lease, full fence token, or `/var/lib/central-engine-epoch/epoch.ledger`.

The deployed units are `central-engine.service` (`/usr/local/bin/central-engine`) and `central-engine-proxy.service` (Envoy config `/etc/central-engine/envoy/central-engine.yaml`). Engine policy is `/etc/central-engine/central-engine.env`, risk policy is `HL_RISK_CONFIG_FILE=/etc/central-engine/risk.json`, client ingress is `/run/central-engine/client.sock`, and loopback health is port 8081.

## Immediate safe containment

1. Stop proxy admission:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
2. If store/audit/lease/identity/duplicate/acknowledgement invariants are affected, stop the engine. For a healthy draining engine, use normal SIGTERM through systemd before artifact cutover:
   ```sh
   sudo systemctl stop central-engine.service
   ```
3. Freeze promotion, failover, restores, client retries, and concurrent config/secret changes. Page release, service, trading, reconciliation, and audit owners.
4. On mainnet or identity/unknown-order risk, invoke `mainnet-emergency-stop.md` first.

## Prerequisites

- Incident/change owner and two-person approval for production rollback.
- Previous release is immutable, provenance-attested, signature-verified, built by the pinned GCC 16 Release pipeline, and schema/config compatible with the **current** durable database.
- Current and previous release IDs/checksums/SBOM/provenance, exact config/risk-policy revisions, and migration compatibility decision retained.
- One-writer/storage/epoch invariants and a protected evidence directory.

## Ordered diagnosis and rollback decision

1. Capture current evidence before replacement:
   ```sh
   sudo install -d -m 0700 "$IR"
   sudo systemctl show central-engine.service central-engine-proxy.service -p FragmentPath -p ActiveState -p SubState -p Result -p ExecMainStatus >"$IR/units.txt"
   sudo sha256sum /usr/local/bin/central-engine /etc/central-engine/envoy/central-engine.yaml /etc/central-engine/risk.json >"$IR/deployed.sha256"
   sudo journalctl -u central-engine.service -u central-engine-proxy.service --since '-30 min' --no-pager >"$IR/journal.txt"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   ```
2. Confirm the alert began after the deployment and identify whether engine binary, Envoy config/certificate, env policy, risk policy, provider version reference, or infrastructure changed. Roll back only the causal release set; never mix unproven versions.
3. With engine stopped, inspect compatibility metadata read-only:
   ```sh
   sudo -u central-engine sqlite3 'file:/var/lib/central-engine/state/orders.sqlite3?mode=ro' \
     'PRAGMA quick_check; SELECT schema_version,network,fence_epoch,fence_counter,quarantined FROM schema_meta;'
   ```
4. Count ambiguous and recovery work. If present, require the previous binary to support the current schema and exact canonical outcome/recovery contract; otherwise remain stopped and escalate.
5. Verify previous artifacts offline against approved signatures, checksums, provenance/SBOM, immutable-retention record, and documented database/config compatibility. Do not download an ad-hoc binary onto the host.
6. Validate Envoy rollback candidate before activation:
   ```sh
   sudo /usr/bin/envoy --mode validate -c /etc/central-engine/envoy/central-engine.yaml
   ```

## Recovery / rollback procedure

1. Confirm both units stopped and the encrypted state volume remains attached only here. Do **not** restore any data backup.
2. Through the approved atomic release mechanism, select the complete previously signed release/config set. Do not overwrite files manually or change `HL_ENABLE_LIVE_ORDERS`, `HL_CONFIRM_MAINNET_LIVE_ORDERS`, `HL_PRIVATE_EGRESS_ENABLED`, `HL_NETWORK`, identity, signer reference, risk limits, or epoch paths merely to make startup pass.
3. Run `systemctl daemon-reload` only if the signed unit artifact changed, then start the engine alone:
   ```sh
   sudo systemctl daemon-reload
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error -w '\nHTTP %{http_code}\n' http://127.0.0.1:8081/ready
   ```
4. Let current durable recovery/reconciliation complete under the newly acquired current full fence token. Use `ambiguous-submission.md` for any unresolved work.
5. Verify every invariant and observe the original failing signal over a bounded window. Then start proxy:
   ```sh
   sudo systemctl start central-engine-proxy.service
   systemctl is-active central-engine.service central-engine-proxy.service
   ```
6. Record rollback deployment ID, artifact hashes, compatibility decision, and audited operator action.

## Verification and invariants

- Running hashes equal the approved previous immutable release; signatures/provenance and Envoy validation succeeded.
- No database, audit chain, epoch ledger, nonce, risk reservation, request, or order state was reverted.
- Exactly one writer; one encrypted writable state attachment; separate epoch mount; one lock/lease; current full fence token.
- Store/audit/secret/identity/private-egress/upstream/risk/recovery/reconciliation guards are healthy; backlog is zero.
- `/ready` is HTTP 200 with state `ready`, `central_ready == 1`, and the original alert does not recur before proxy promotion.
- No increase in duplicate submissions, acknowledged-outcome gaps, fenced writes, or identity/network mismatch.

## Rollback and escalation

If the previous release is incompatible, unsigned, unavailable, or fails any invariant, stop both units and remain unavailable. Do not chain older rollbacks. Escalate to release/security/database owners and prepare a reviewed roll-forward against current state. A restore is a separate disaster-recovery operation under `backup-restore.md`, never a shortcut for code rollback.

## Evidence retention and redaction

Retain release IDs, checksums, signature/provenance verification, SBOM references, compatibility decision, unit/journal/metric snapshots, readiness timeline, audit sequence/hash, and approvals in immutable evidence storage. Config checksums are acceptable; do not attach `central-engine.env` or provider references publicly. Never retain secrets, workload tokens, private/TLS keys, signed actions, raw requests/responses, or epoch contents.

## Forbidden actions

- Never restore an older DB/volume/epoch ledger as code rollback; never downgrade schema ad hoc.
- Never deploy an unsigned/local binary, edit the installed executable, mix arbitrary artifact versions, or bypass provenance.
- Never blind replay, force a lease, decrement/replace epoch, edit durable rows, or bypass audit/reconciliation/readiness.
- Never enable unrestricted live orders, expose 8081, use direct/public/plaintext engine access, or add secret/client-auth/private-egress fallback.
