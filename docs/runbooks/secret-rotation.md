# Workload-fetched signer secret rotation

## Detection and symptoms

Trigger on `CentralEngineSecretExpiryCritical`, `CentralEngineSecretExpiryWarning`, `central_secret_seconds_to_expiry < 900` (immediate), expiry under seven days, readiness reasons `secret_unavailable` or `signer_unavailable`, failed `signer_loaded` / missing `signer_rotation` audit evidence, or compromise suspicion.

The engine resolves the version-pinned `HL_SIGNER_SECRET_REF` through an authenticated local AF_UNIX provider at `HL_SECRET_PROVIDER_ENDPOINT=unix:/run/central-engine/secret-provider.sock`, with `HL_WORKLOAD_IDENTITY_AUDIENCE=central-engine` and `HL_SECRET_PROVIDER_TIMEOUT_MS=5000`. There is no environment, file, bearer-token, or public-network fallback.

## Immediate safe containment

1. For compromise, identity mismatch, expiry inside 15 minutes, or provider authentication failure, close ingress immediately:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
2. For confirmed compromise or `central_signer_identity_mismatch_total` increase, stop the engine and invoke `mainnet-emergency-stop.md` on mainnet:
   ```sh
   sudo systemctl stop central-engine.service
   ```
3. Freeze orders, deploys, failover, restore, and concurrent rotations. Page security/identity, trading, secret-provider, and audit owners.
4. Revoke the compromised provider version using the provider’s approved control plane. Do not copy or fetch the secret manually.

## Prerequisites

- Approved change/incident ID, two-person authorization, expected public signer address/account/network binding, and rollback owner.
- A new immutable provider version already staged and authorized only for the `central-engine` workload audience and local service peer.
- Healthy single writer, durable store/audit, private egress, reconciliation, and enough time for controlled drain/restart.
- Root-owned `/etc/central-engine/central-engine.env` containing policy/reference only; no secret material.

## Ordered diagnosis and preflight

1. Capture only non-secret status:
   ```sh
   sudo install -d -m 0700 "$IR"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   sudo systemctl show central-engine.service -p ActiveState -p SubState -p Result -p EnvironmentFiles >"$IR/unit.txt"
   sudo journalctl -u central-engine.service --since '-30 min' --no-pager >"$IR/engine.journal"
   ```
   Review the journal only in the restricted directory; report any suspected leakage without copying it.
2. Validate presence and permissions, never values:
   ```sh
   sudo stat -c '%n %U:%G %a' /etc/central-engine/central-engine.env /run/central-engine/secret-provider.sock
   sudo grep -q '^HL_SIGNER_SECRET_REF=' /etc/central-engine/central-engine.env
   sudo grep -q '^HL_SECRET_PROVIDER_ENDPOINT=unix:/run/central-engine/secret-provider.sock$' /etc/central-engine/central-engine.env
   sudo grep -q '^HL_WORKLOAD_IDENTITY_AUDIENCE=central-engine$' /etc/central-engine/central-engine.env
   sudo grep -q '^HL_SECRET_PROVIDER_TIMEOUT_MS=5000$' /etc/central-engine/central-engine.env
   ```
3. From provider audit/control plane, confirm the requester peer, exact audience, new version state, expiry, authorization, and revocation plan. Do not issue a raw provider request from the shell.
4. Confirm expected signer address matches `HL_AGENT_ADDRESS` and the account/network binding. Address/fingerprint comparison is allowed; private-key comparison is not.
5. Confirm no ambiguous backlog and current health:
   ```sh
   curl --silent --show-error http://127.0.0.1:8081/metrics | sed -n '/central_durable_request_state\|central_unresolved_recovery_records\|central_audit_healthy\|central_store_healthy\|central_lease_held/p'
   ```

## Planned rotation and recovery

1. Close admission and let the bounded 25-second drain complete:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   sudo systemctl stop central-engine.service
   systemctl is-active central-engine.service central-engine-proxy.service
   ```
2. Through approved configuration management, atomically change **only** `HL_SIGNER_SECRET_REF` from the old pinned version to the new pinned version. Never use an unversioned/latest reference and never put the secret itself in the env file.
3. Validate policy file ownership/mode and provider authorization again. Keep old version available but not selected until rollback window closes, unless it is compromised (then revoke it).
4. Start exactly one engine while proxy remains stopped:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error http://127.0.0.1:8081/ready
   ```
5. Confirm `signer_loaded` and `signer_rotation` transactional audit events reference only signer address/fingerprint and deployment metadata. Confirm provider audit shows one authorized fetch for the pinned version.
6. After invariants hold, start proxy:
   ```sh
   sudo systemctl start central-engine-proxy.service
   ```
7. After the observation/rollback window, revoke the superseded version and verify it can no longer be resolved by the workload.

## Verification and invariants

- `/ready` is HTTP 200 and `central_ready == 1`; `/live` alone is insufficient.
- `central_secret_seconds_to_expiry` is above the policy threshold, and no new secret/signer readiness failure occurs.
- Derived signer address exactly matches the configured `HL_AGENT_ADDRESS`, account, and `HL_NETWORK`; no increase in `central_signer_identity_mismatch_total` or `central_network_identity_mismatch_total`.
- Store, audit, lease, full fence token, recovery backlog, risk, private egress, upstream, and reconciliation guards are healthy.
- Old version is revoked after the window; no secret value exists in environment, files, journal, audit event, metrics, or evidence.

## Rollback and escalation

If the new version fails before orders resume and the old one is not compromised, stop both units, atomically restore the old pinned reference through configuration management, and repeat startup verification. Never roll back to an expired/revoked/compromised value. If identity differs, provider auth fails, or leakage is suspected, remain stopped and escalate P0 to security/identity and trading.

## Evidence retention and redaction

Retain change ID, provider version identifiers/fingerprints, public signer address, authorization decision, expiry timestamps, unit/readiness results, audit sequence/hash for `signer_rotation`, deployment ID, and revocation confirmation. Version references may reveal topology; restrict them. Never capture secret values, provider response bodies, workload assertions/tokens, private keys, signed actions, TLS keys, shell history, or environment dumps. Purge/rotate any evidence sink that received secret material under security direction.

## Forbidden actions

- Never print, `cat`, echo, diff, copy, decode, hash from the shell, or log the signer secret.
- Never place a key/token in `central-engine.env`, systemd environment, command line, ticket, chat, or evidence bundle.
- Never use an unpinned reference, public provider endpoint, file/env token fallback, bearer fallback, or bypass workload audience/peer authentication.
- Never rotate while blindly replaying work, force a lease, roll back epoch, bypass audit/readiness, or enable public/plaintext client fallback.
