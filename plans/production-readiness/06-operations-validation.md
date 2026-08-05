# Operations and Production Validation Plan

## Objective

Make the central engine operable as a production order service without weakening the canonical request path:

> authenticate `principal_id` → parse → durably reserve `(principal_id, request_id)` and `(principal_id, client_order_id)` → apply server risk → obtain an account-writer fence → sign → submit once → normalize the upstream outcome → commit the same outcome to durable state and audit → respond.

The production operating model is fail-closed. An instance is ready to accept private actions only when configuration is valid, signer identity is verified, the durable identity store is writable, upstream connectivity is healthy, initial reconciliation has succeeded, and that instance owns the sole valid writer lease for the configured Hyperliquid account. Loss or uncertainty in any prerequisite removes readiness and prevents new signing/submission.

This plan supplies measurable service objectives, operational controls, bounded live-validation evidence, failure drills, and an auditable mainnet decision. Build and sanitizer gates remain mandatory release evidence, but cannot substitute for testnet soak, reconciliation, restore, rotation, failover, or rollback evidence.

## Current repository evidence

1. The release workflow already builds and tests Release with a pinned GCC 16 image and reproducible-build mode, then publishes a binary plus SHA-256 for 14 days (`.github/workflows/release-gates.yml:12-53`). Separate jobs run ASan/UBSan and TSan (`.github/workflows/release-gates.yml:55-102`), and the reproducibility job builds twice, compares results through `scripts/verify_reproducible_build.py`, and publishes the verified binary/checksum (`.github/workflows/release-gates.yml:104-133`). These are necessary pre-deployment gates; none exercises a continuously running service, an actual secret manager, a durable-store restore, or live network faults.
2. The existing testnet workflow is manual, protected by an environment and an exact typed confirmation, accepts explicit size/notional ceilings, and has a five-minute job timeout (`.github/workflows/testnet-smoke.yml:3-49`). It injects an engine URL/token and live opt-in from protected secrets, executes one smoke script, and retains a redacted result for seven days (`.github/workflows/testnet-smoke.yml:91-123`). It is a bounded smoke gate, not a soak or chaos harness.
3. The smoke script requires both testnet runtime attestation and two explicit opt-ins, rejects a URL containing `mainnet`, validates positive finite price/size and configured ceilings, and caps its request timeout at 30 seconds (`scripts/testnet_smoke.py:129-160`). It authenticates, pings, verifies `/runtime` reports testnet, places exactly one order, obtains an exchange order ID, and cancels it (`scripts/testnet_smoke.py:162-197`). Its artifact includes timestamp, success/category, hashed correlation IDs, and submitted limits (`scripts/testnet_smoke.py:87-108`, `scripts/testnet_smoke.py:204-219`), but it does not prove sustained SLOs, restart safety, leasing, restore, or partition behavior.
4. The systemd unit currently starts after network-online, reads a local environment file, performs a post-start readiness call, restarts on failure after five seconds, and allows 30 seconds each for start and stop (`deploy/central-engine.service:1-19`). It sets queue depth to 1,000 and constrains file descriptors, tasks, CPU, memory, swap, and OOM behavior (`deploy/central-engine.service:12-13`, `deploy/central-engine.service:26-33`). It does not itself establish account-writer exclusivity, secret-manager retrieval, backup policy, or a deployment drain protocol.
5. Metrics are process-local relaxed-atomic aggregates, and their snapshot is explicitly best-effort (`include/metrics.hpp:12-15`, `include/metrics.hpp:52-59`, `include/metrics.hpp:170-172`). Current fields cover clients, pending/queue depth, reconnects, accepted/rejected requests, timeouts, reconciliation age, ingress/auth/rate limits, upstream request/errors, queue overflow/backpressure, duplicates, malformed input, and aggregate upstream latency (`include/metrics.hpp:96-117`, `include/metrics.hpp:119-168`). Latency exposes samples, min/max, and average rather than mergeable histogram buckets or quantiles (`include/metrics.hpp:18-27`, `include/metrics.hpp:132-139`), so production percentile SLOs require additional telemetry.
6. Queue, reconnect, acceptance, rejection, timeout, pending, and reconciliation gauges/counters already have allocation-free update methods and are included in snapshots (`include/metrics.hpp:283-402`). Metrics can be reset or snapshotted-and-reset (`include/metrics.hpp:414-438`), which means an external time-series backend, not process memory, must be the source for durable operational history.

## Scope

- A single-writer lease and monotonic fencing protocol for each Hyperliquid account.
- Transactional durable audit events with an allowlisted schema, tamper evidence, access control, retention, and explicit redaction.
- Secret-manager-only production credential loading, identity verification, refresh, drain-and-restart rotation, and rotation rehearsal.
- Metrics suitable for counters, gauges, histograms, SLO computation, alerts, and operator dashboards.
- Capacity envelopes for CPU, memory, descriptors, tasks, queue depth, store throughput, and upstream concurrency.
- Encrypted backups, point-in-time recovery, restore fencing, reconciliation, and recurring restore proof for durable identity/order state.
- Serial deployment, no-write canary, bounded first-write promotion, drain, rollback, and schema compatibility policy.
- Protected testnet smoke, soak, chaos, crash/restart, store/upstream partition, secret rotation, backup/restore, and rollback drills.
- Mainnet go/no-go evidence and operator runbooks.

## Explicit non-goals

- Distributed active/active submission, distributed nonce allocation, or multiple concurrent writers for one Hyperliquid account.
- Treating a Kubernetes/systemd leader election signal, a process PID, hostname, connection ID, or load-balancer membership as a durable writer fence.
- Persisting transport-local connection IDs as identity. Durable request identity remains `(principal_id, request_id)` and durable client-order ownership remains `(principal_id, client_order_id)`.
- Replacing server-side risk limits with operational alerts or client-provided limits.
- Automatic mainnet order generation by CI, automatic promotion to mainnet, or an unbounded production load test.
- Logging raw requests, authorization material, private keys, signatures, signed actions, secret-manager payloads, or upstream bodies.
- Claiming that reproducibility, unit tests, or sanitizers validate live upstream behavior, operational recovery, or capacity.
- Hot rotation while writes remain in flight. The conservative first production implementation drains and restarts under the same account lease protocol.

## Target operating design

### 1. Account-writer lease and fencing

#### Data model

The operations-owned lease layer consumes the abstract durable transaction, token, account-binding, and epoch-ledger contract landed by W3-D; operations owns lease enforcement and `FencedSubmissionPermit`, not `FenceToken`, schema, or the durable store interface. Lease acquisition/renewal/release is serialized through that transaction contract while the process holds the advisory lock on `<db>.writer.lock`. W4-O implements and tests this contract against a focused fake durable store, so it has no SQLite implementation or schema prerequisite. W6-D later supplies the sole production SQLite implementation. There is no second authoritative database, network lease service, or distributed control plane. The conceptual lease view stored transactionally by the production implementation is:

```text
AccountWriterLease {
  account_id: bounded string, primary key
  holder_id: UUID                 // unique per process start; not a client identity
  token: FenceToken               // durability-owned; current full token is stored transactionally
  host_boot_id: bounded identifier
  acquired_at: host monotonic-boottime timestamp
  renewed_at: host monotonic-boottime timestamp
  expires_at: host monotonic-boottime timestamp
  takeover_not_before: host monotonic-boottime timestamp
  release_reason: bounded enum/null
}
```

Durability also owns a local durable monotonic epoch ledger outside the application SQLite database and explicitly outside every application-database backup and restore set. It is fencing state on the same single-host durable topology, not a service or alternate application store. Operations restore tooling may orchestrate its API but may never create, restore, decrement, or reconstruct it from an application backup. Under the exclusive writer lock with private-action egress denied, restore reads the restored `schema_meta.fence_epoch` without mutation, advances the ledger to a value strictly greater than both the ledger's highest issued epoch and that restored database epoch, writes and atomically replaces it, and fsyncs the ledger and parent directory. If any step fails, the restored database remains immutable and writes stay disabled. Only after that fsync may the durability API transactionally mirror the resulting full `FenceToken`, including its epoch in `schema_meta.fence_epoch`, into SQLite as the restored generation's first database mutation. A missing, corrupt, or rolled-back ledger blocks restore and all writes. Thus restoring SQLite can never reuse an issued epoch.

#### Interface

```cpp
struct LeaseGrant {
  AccountId account_id;
  Uuid holder_id;
  FenceToken token;  // declared and produced by identity/durability
  SteadyTime expires_at;
  SteadyTime takeover_not_before;
};

class AccountLeaseStore {
 public:
  expected<LeaseGrant, LeaseError> acquire(AccountId, Uuid holder,
                                            seconds ttl,
                                            seconds takeover_quarantine);
  expected<LeaseGrant, LeaseError> renew(const LeaseGrant&, seconds ttl);
  expected<void, LeaseError> release(const LeaseGrant&, ReleaseReason);
  expected<LeaseStatus, LeaseError> inspect(AccountId);
};

class SubmissionFence {
 public:
  expected<FencedSubmissionPermit, FenceError> issue(
      const LeaseGrant&, milliseconds minimum_remaining,
      DurableReservationId);
  expected<void, FenceError> validate_for_enqueue(
      const FencedSubmissionPermit&);
};
```

`AccountLeaseStore` is an operations facade over the W3-D abstract durable transaction/token contract and rejects an account that does not match the store's durable account binding. It does not declare `FenceToken` or issue durability's `SubmissionToken`. `FencedSubmissionPermit` is a move-only, one-use operations proof bound to account, holder, full token, reservation, lease generation, and a host-monotonic deadline. The readiness/recovery workstream supplies `LifecycleWritePermit`; durability supplies `FenceToken`, `SubmissionToken`, the transaction/store and epoch-ledger contracts, and `DurableOutcomeSink`, with W6-D alone supplying their SQLite schema/store implementation; response/state supplies `hyperliquid::NormalizedOrderOutcome`. The gateway enqueue contract consumes all three distinct proofs—`LifecycleWritePermit`, `FencedSubmissionPermit`, and a current `SubmissionToken`—and none substitutes for another.

#### Required semantics and production constants

- The abstract transaction contract permits at most one unexpired grant for one account-bound durable store. While holding `<db>.writer.lock`, `acquire` performs one atomic immediate-write transaction: it succeeds only when there is no grant, a released grant is past quarantine, or the host monotonic-boottime deadline is past both `expires_at` and `takeover_not_before`; success increments `fence_counter`, stores the full current `FenceToken` atomically, and never reuses a token. W6-D realizes that transaction with SQLite `BEGIN IMMEDIATE`; W4-O's focused contract tests use a fake store with the same atomic semantics. A boot-ID change requires a fresh lock, a 10-second startup quarantine, and a new fence before readiness.
- Lease TTL is **30 seconds**, renewal interval **5 seconds**, submission minimum remaining time **15 seconds**, upstream submit hard deadline **10 seconds**, and takeover quarantine **10 seconds after expiry**. These values ensure a fenced permit cannot intentionally outlive the lease and provide a quarantine beyond the maximum upstream attempt. No automatic submit retry is allowed after an ambiguous network outcome; reconciliation resolves it.
- The holder marks itself unready immediately on a failed/timed-out renewal, stops admission of private actions, invalidates unconsumed fenced permits, and begins a 30-second drain. It may record outcomes for already emitted writes under the current durable fence but may not sign or enqueue another action. Three seconds before lease expiry it terminates if shutdown has not completed.
- Lease deadlines use the host monotonic boot clock, never application wall time. Local wall-clock skew affects neither acquisition nor renewal. The fenced permit is checked immediately before signing and again at enqueue; enqueue also consumes a current lifecycle permit and durability `SubmissionToken`.
- Every durable request/order/risk/audit/reconciliation mutation is performed by the durability store and predicates transactionally on the bound account plus both `FenceToken` fields. A stale-token mutation changes zero rows, returns `fenced`, pages the operator, records a local redacted emergency event, and terminates the process.
- The upstream cannot enforce this application token. Safety therefore also requires single-replica volume attachment, the advisory writer lock, and infrastructure isolation: only the promoted writer can reach the private-action endpoint. Promotion revokes the old instance role/egress before quarantine ends. A candidate canary uses read-only credentials or blocked private-action egress.
- Graceful shutdown removes readiness, stops new admission, waits at most 20 seconds for emitted writes to settle/record, reconciles, releases the lease, releases the writer lock last among write resources, and exits. `SIGKILL`, SQLite I/O failure, or uncertain release always requires expiry plus quarantine before takeover.
- Startup order is secret load → signer identity check → open and verify the account-bound SQLite store → acquire writer lock → acquire lease → upstream check → initial reconciliation → ready. Reconciliation failure releases the lease and leaves the process unready.

### 2. Durable audit and redaction

#### Audit schema

Audit rows are append-only and committed in the same transaction as the state transition they describe wherever a durable state transition exists:

```text
AuditRecord {
  audit_sequence: uint64          // SQLite sequence
  audit_id: UUID
  occurred_at: SQLite transaction timestamp
  event_type: AuditEventType
  account_id: bounded string
  principal_id: central::PrincipalId/null
  request_id: printable bytes[1..128]/null
  client_order_id: printable bytes[1..128]/null
  reservation_id: UUID/null
  fence_token: FenceToken/null
  action: place|cancel|modify|query|admin/null
  decision: accepted|risk_rejected|duplicate|fenced|failed|completed
  reason_code: bounded enum
  policy_version: bounded string/null
  signer_address: checksummed address/null
  signer_secret_version: opaque version ID/null
  canonical_outcome_code: bounded enum/null
  exchange_order_id: bounded string/null
  upstream_correlation_hash: HMAC-SHA256/null
  request_digest: SHA-256 of canonical non-secret action fields/null
  service_version: release SHA-256
  deployment_id: bounded string
  details: allowlisted bounded key/value map
  previous_record_hash: SHA-256
  record_hash: SHA-256
}
```

Required events are authentication decision (without credential), durable reserve/dedup hit, risk decision, lease acquired/renewal-lost/released/fenced, signing decision, submit emitted, canonical outcome committed, response made durable, reconciliation correction/ambiguity, configuration validation, signer load/rotation, backup/restore, readiness transition, and operator break-glass action. `connection_id` is deliberately absent.

`central::PrincipalId`, request ID, and client-order ID are retained in the restricted durable audit store because they are necessary to prove ownership and deduplication; each is validated as 1–128 printable bytes before persistence. Metrics labels and general logs receive only a daily-rotated HMAC correlation value; they never receive these identifiers as labels. Audit access is read-only for operators, separately authorized, fully access-logged, encrypted in transit/at rest, retained **400 days**, and exported daily to write-once object storage. A daily signed Merkle/hash-chain root detects deletion or alteration.

The following are prohibited everywhere in audit, logs, metrics, traces, exceptions, crash dumps, and artifacts: authorization headers/tokens, private key or seed, signature, signed JSON/action, secret-manager response, environment dump, raw HTTP/WebSocket headers or body, and unrestricted exception text. `details` is an enum-keyed allowlist; values are UTF-8 validated and capped at 256 bytes. Before persistence, a denylist scanner rejects keys or values matching `private_key`, `secret`, `token`, `authorization`, `signature`, or signed-payload markers. Audit persistence failure fails the associated private action before signing; failure after an emitted write removes readiness until the canonical outcome and audit row are recovered.

### 3. Secret-manager loading and rotation

Production configuration contains only secret references such as `secret://provider/path@version`, expected signer address/account, provider endpoint, and workload identity audience. `EnvironmentFile` may contain non-secret references and limits but no key/token values. The service authenticates to the secret manager through short-lived workload identity; no static bootstrap credential is written to disk.

```cpp
struct SecretRef { Provider provider; std::string path; std::string version; };
struct SecretMaterial {
  LockedBytes bytes;             // non-copyable, mlock where supported, zeroized
  std::string version_id;
  SystemTime expires_at;
};
class SecretProvider {
 public:
  expected<SecretMaterial, SecretError> fetch(const SecretRef&);
  expected<SecretMetadata, SecretError> metadata(const SecretRef&);
};
```

- Startup fetches a version-pinned signer key and upstream credential, constructs the signer, derives its address, constant-time compares it with the configured expected signer address, emits only address/version metadata, and zeroizes transient buffers. A mismatch is a startup failure.
- The process never exposes secret references or version IDs on public endpoints. Operator telemetry exposes only `secret_seconds_to_expiry`, `secret_refresh_success`, and a non-sensitive signer address/account.
- Rotation is a two-person protected operation: create/authorize the new secret version; start a no-write candidate to fetch and verify it; remove readiness and drain the active writer; release or wait for its lease quarantine; revoke active private-action egress; promote the candidate, acquire a new fence, reconcile, then enable bounded writes; finally revoke the old secret. The old version remains recoverable but disabled for 24 hours, then is destroyed according to security policy.
- Short-lived upstream credentials refresh at 50% of lifetime and no later than 15 minutes before expiry. Refresh failure warns at 30 minutes remaining and pages/removes readiness at 15 minutes. Signer private-key rotation always uses drain-and-restart; it is never swapped in an in-flight process.
- Secret-manager unavailability at startup prevents readiness. During runtime, already loaded signer material may be used only until the earlier of credential expiry or the 15-minute safety boundary; it does not justify bypassing refresh or identity checks.

### 4. Telemetry, SLOs, alerts, and dashboards

Metrics use cumulative monotonic counters, gauges, and fixed-bucket histograms exported every 15 seconds. They must survive process churn in the time-series backend. Labels are limited to environment, network, account alias, release, action, normalized outcome class, and reason enum; no principal/request/client-order ID appears as a label.

#### Measurable SLOs

| SLO | Indicator and window | Objective |
|---|---|---|
| Safe durable processing | Eligible authenticated private actions whose reservation is durable before signing and whose canonical outcome is durably committed before a success response, rolling 30 days | **100%**; any violation is an incident, not an error budget |
| Duplicate-submission safety | Duplicate upstream submissions for one `(principal_id, request_id)` or one owned `(principal_id, client_order_id)`, rolling 30 days | **0** |
| Writer exclusivity | Overlap of valid writer grants or stale-fence durable writes, rolling 30 days | **0 seconds / 0 writes** |
| Service availability | Well-formed, authenticated, risk-eligible actions receiving a canonical terminal response or canonical `indeterminate` backed by durable `uncertain` within 5 seconds, excluding planned maintenance, rolling 30 days | **99.90%** |
| End-to-end action latency | Reservation start to canonical response for actions completed without upstream ambiguity, rolling 24 hours | **p95 ≤ 750 ms, p99 ≤ 2 s** |
| Reconciliation freshness | Ready time with last successful reconciliation age ≤ 60 seconds, rolling 30 days | **99.90%**; readiness is removed at 120 seconds |
| Audit completeness | Required state transitions having exactly one linked audit event within their transaction | **100%** |
| Recovery | From detected crash to reconciled ready writer during a drill/incident | **RTO ≤ 5 minutes**, no new private action before reconciliation |
| Backup recovery | Committed state recoverable from encrypted backup/PITR | **RPO ≤ 5 minutes, RTO ≤ 30 minutes**; ambiguous RPO interval is reconciled before writes |

Business/risk rejections and exact duplicate responses do not count against availability if returned within the latency threshold. Authentication failures and malformed inputs are tracked but excluded from the availability denominator. Upstream failures count because clients depend on a controlled canonical result; a separately charted upstream dependency SLI prevents hiding the cause.

#### Paging and ticket alerts

| Severity | Condition | Initial operator action |
|---|---|---|
| P0 page | Two unexpired holders observed, stale-fence write, duplicate upstream submission, acknowledged outcome absent from durable state/audit, signer-address mismatch, or mainnet network mismatch | Disable private-action egress and admission, preserve evidence, reconcile; do not auto-restart into writes |
| P1 page | Lease renewal fails once or remaining lease < 15 s; audit append failure; readiness false > 2 min; reconciliation age > 120 s; durable store unavailable > 30 s; queue overflow > 0 for 1 min; backup age > 10 min; secret expiry < 15 min | Remove readiness, drain/fail closed, follow component runbook |
| P1 page | Five-minute availability < 99.0%, p99 latency > 5 s for 10 min, upstream error ratio > 5% for 5 min with ≥ 20 requests, or durable `uncertain`/risk `submission_unknown` exposure > 0 for 2 min | Stop bounded promotion or roll back after checking ambiguity |
| P2 ticket | Thirty-minute availability < 99.9%, p99 > 2 s for 30 min, queue depth > 50% for 10 min, CPU > 70% for 15 min, memory > 70% of `MemoryHigh` for 15 min, fd/tasks > 60%, secret expiry < 7 days, restore drill older than 35 days | Capacity/maintenance remediation within one business day |
| P2 ticket | Reconciliation age > 60 s for 5 min, backup verification failure, audit export/root missing by 02:00 UTC, or error-budget burn > 2× over 6 h | Investigate before next deployment |

All ratio alerts require a minimum event count and all absence alerts use independent exporter heartbeat/dead-man telemetry. Counter resets are handled with rates, not subtraction of raw snapshots.

#### Dashboard set

1. **Order safety:** requests/reservations/submits/outcomes by normalized class, duplicates, ambiguous submissions, durable `submit_armed`/`uncertain`, canonical `indeterminate`, risk `submission_unknown`, stale-fence attempts, risk decisions, audit transaction failures.
2. **Writer and readiness:** holder/deployment, fence epoch/counter, lease seconds remaining, renew latency/failures, readiness prerequisites, reconciliation age/result, signer address, secret expiry (never secret value/version path).
3. **Traffic and latency:** authenticated eligible denominator, canonical responses, end-to-end and upstream histograms, timeouts, reconnects, active clients, ingress/malformed/auth/rate limits.
4. **Capacity:** queue/pending depth and age, admission/overflow/backpressure, CPU, RSS/heap, fd, tasks/threads, network sockets, SQLite transaction latency/busy time/locks, upstream in-flight count.
5. **Durability and recovery:** backup/PITR age, verification, restore-drill duration/result, audit export/root, WAL/checkpoint age, volume health, state/audit consistency, durable `submit_armed`/`uncertain` reconciliation records.
6. **Release/canary:** release checksum, deployment ID, CI attestation, smoke/soak stage, SLO/error-budget comparison to baseline, rollback markers.

### 5. Resource and queue sizing

The initial production envelope preserves the current unit limits: one CPU, `MemoryHigh=384M`, `MemoryMax=512M`, no swap, `TasksMax=64`, `LimitNOFILE=8192`, and queue depth 1,000 (`deploy/central-engine.service:12-13`, `deploy/central-engine.service:26-33`). Promotion requires a release-build capacity report at 2× forecast peak request rate for 60 minutes with the real durable store and a testnet/stubbed rate-limited upstream:

- p95 CPU < 60% of quota and no 10-second interval > 85%; RSS p99 < 70% of `MemoryHigh` (268 MiB) and no growth > 2% between the second and final 20-minute windows.
- File descriptors < 4,096, tasks < 32, SQLite writer utilization < 70% with no unexpected busy/lock failures, upstream in-flight < 50% of configured bound.
- Queue p99 < 250, oldest queued request < 250 ms, zero queue overflows, and backpressure begins at the configured hard depth rather than allocating beyond it.
- Durable reservation/audit transaction p99 < 100 ms; lease renew p99 < 250 ms; end-to-end SLOs remain satisfied.

For every release, calculate:

```text
queue_limit = min(1000,
                  floor((MemoryHigh - baseline_RSS) * 0.50 /
                        measured_p99_incremental_bytes_per_pending_request))
```

Use the lower of this value and 1,000, round down to a multiple of 50, and reject the release if it is below 100 at forecast peak. Reserve the other 50% of memory headroom for connections, reconciliation, telemetry, and allocator fragmentation. Queue admission is bounded; no dynamic “temporary” expansion is allowed during an incident. Forecast peak must be at most half the demonstrated sustainable throughput, giving 2× throughput headroom. Capacity changes require the same report and testnet soak as code changes.

### 6. Backup and restore of durable identity state

The durability workstream owns the account-bound SQLite schema, atomic identity operations, `FenceToken`, current-token transaction, and local monotonic epoch ledger. Operations owns backup execution, verification, restore isolation, orchestration, and evidence. Application-database backups include principal/request reservations, client-order ownership, `hyperliquid::NormalizedOrderOutcome`, durable `submit_armed`/`uncertain` records, reconciliation records, risk `submission_unknown` exposure, audit rows/hash roots, schema migrations, and the current full fence token stored in SQLite. They exclude private keys, credentials, signed payloads, and the durability-owned epoch ledger; the ledger has an explicit path outside the application database backup/restore manifest and is never overwritten or reconstructed during restore.

- Enable encrypted continuous SQLite WAL/PITR archival with uploads at least every five minutes, daily full snapshots, checksums, immutable object lock, separate backup credentials, and a separate backup failure domain/account. Retain 35 daily snapshots and 12 monthly snapshots. Alert on upload age > 10 minutes or failed verification. This is backup transport, not a replicated writer or lease control plane.
- Verify every snapshot by checksum and automated catalog/schema/account-binding inspection. Once every 30 days, restore the newest snapshot plus WAL into an isolated single-host environment with all private-action egress denied.
- Restore procedure: declare incident and stop admission; revoke old writer egress/workload identity; preserve evidence; acquire the restore host's exclusive writer lock; restore and inspect SQLite read-only; verify schema/account binding/checksums/hash-chain; call the durability ledger API to advance to an epoch strictly greater than both the ledger and restored database; fsync the ledger and its parent directory; only then transactionally mirror the new full `FenceToken` into SQLite as the first restored-database mutation; start no-write; reconcile every request/order and all risk `submission_unknown` exposure in the RPO window; classify durable `submit_armed`/`uncertain` work into canonical `indeterminate` or a definitive outcome; prove `(principal_id, request_id)` and `(principal_id, client_order_id)` uniqueness; acquire a fresh lease; only then re-enable bounded writes.
- No restored response is trusted merely because it existed in a backup. Canonical outcomes from upstream reconciliation update durable state, risk, audit, and client query responses through the same `hyperliquid::NormalizedOrderOutcome`.
- Monthly proof must meet RPO ≤ 5 minutes and RTO ≤ 30 minutes and produce `restore-drill-report.json`, a redacted reconciliation proof, backup IDs/checksums, ledger identity, observed ledger and SQLite tokens before/after advancement, fsync proof, row counts, duplicate scan, timings, approver identities, and a destruction receipt for the restored environment. Injected crashes before every ledger/fsync/SQLite-commit boundary must leave restored SQLite immutable or fenced; rerun must allocate a still larger epoch.

## Ordered implementation slices and ownership

Execution follows producer-before-consumer ordering. W4-O lease work starts after G3, consuming W3-D's abstract durable transaction/token/account-binding/epoch-ledger contract and using a focused fake store in its contract tests; it has no SQLite implementation or schema prerequisite. Audit starts only after transport's `central::PrincipalId`, durability's transaction hook, and response/state's `hyperliquid::NormalizedOrderOutcome` land. Backup/restore tooling starts only after W6-D has landed the SQLite implementation/schema and local epoch-ledger implementation. Operations-only secrets, telemetry, and bounded harness work may proceed independently once their own frozen inputs exist. Runtime integration, the exact W9-P deployment assets, and the final CMake change are explicit handoffs to I, P, and B; they are not operations-owned parallel edits.

| Slice | Owner/files | Implementation and observable exit |
|---|---|---|
| 1. Lease/fence core (W4-O) | **O:** `include/account_lease.hpp`, `src/runtime/account_lease.cpp`, `tests/account_lease_contracts.cpp` | Consume W3-D's abstract durable transaction/token/account-binding/epoch-ledger contract; implement acquire/renew/release/inspect, monotonic deadlines, quarantine, and one-use `FencedSubmissionPermit`. Focused contract tests use a fake durable store implementing the W3-D interface. O defines no token, schema, SQLite implementation, second store, or control plane and does not wait for W6-D. |
| 2. Audit core | **O:** new `include/audit.hpp`, `src/runtime/audit.cpp`, `tests/audit_contracts.cpp` | Implement fixed enums/schema hook, transactional append, hash chain/root, bounded allowlist, denylist scanner, redacted exporter, and state/audit consistency checks. Consume `central::PrincipalId`, D's abstract durable transaction hook/`FenceToken`, and `hyperliquid::NormalizedOrderOutcome`; define no alternatives. |
| 3. Secret provider | **O:** new `include/secret_provider.hpp`, `src/runtime/secret_provider.cpp`, `tests/secret_provider_contracts.cpp` | Implement URI parsing, workload-identity provider, locked/zeroized material, version/expiry metadata, signer-address validation, refresh state, and fake provider. No local-file secret fallback in production mode. |
| 4. Production telemetry | **O:** `include/metrics.hpp`, `src/runtime/observability.cpp`, `include/observability.hpp`, `tests/observability_contracts.cpp`, `tests/phase9_observability_contracts.cpp` | Add cumulative named counters/gauges and fixed histograms for SLI/lease/audit/SQLite/secret/backup data; preserve bounded labels and expose scrape-compatible output. Existing JSON may remain only as a compatibility endpoint if it does not reset counters. |
| 5. Backup/restore tooling (W10-O) | **O:** `scripts/backup_durable_state.py`, `scripts/restore_durable_state.py`, `tests/backup_restore_test.py` | Start only after W6-D's SQLite schema/store and epoch-ledger implementation are green. Orchestrate encrypted SQLite snapshot/PITR, verification, isolated restore, D-owned epoch-ledger advance/fsync, first-mutation token mirror, duplicate/consistency scan, reconciliation gate, and signed redacted report. Tooling refuses private-action egress and may neither include nor reconstruct the ledger. |
| 6. Validation harness (W10-O) | **O:** `scripts/testnet_smoke.py`, `scripts/testnet_soak.py`, `scripts/operations_chaos.py`, `.github/workflows/testnet-smoke.yml`, `.github/workflows/testnet-soak.yml`, `tests/testnet_smoke_test.py`, `tests/testnet_soak_test.py`, `tests/operations_chaos_test.py` | Retain exact smoke opt-ins and redaction; add protected, bounded stages, lease/SQLite/upstream fault injection, artifact schema validation, cleanup/reconciliation proof, and `always()` artifact upload. Never accept mainnet URLs/attestation. Protected-environment settings and approvals are out-of-tree platform evidence, not repository edits. |
| 7. Runtime integration | **Handoff to I only:** `src/app/main.cpp`, `src/runtime/runtime.cpp`, `src/runtime/runtime_wiring.cpp`, `include/runtime.hpp`, `include/runtime_wiring.hpp`, `src/runtime/health.cpp`, `tests/runtime_wiring_contracts.cpp`, `tests/runtime_security_contracts.cpp`, `tests/health_contracts.cpp` | After T/D/R/S/L/O producers land, I integrates secrets → signer identity → account-bound SQLite/store → writer lock/lease → upstream → recovery/reconciliation → readiness and the three-proof gateway path. O supplies interfaces and an add/delete manifest but does not edit these files. |
| 8. Deployment and monitoring (W9-P) | **Handoff to P only:** `deploy/central-engine.service`, `deploy/central-engine.env.example`, `deploy/central-engine-proxy.service`, `deploy/envoy/central-engine.yaml`, `deploy/firewall/central-engine.rules`, `deploy/monitoring/central-engine-alerts.yml`, `deploy/monitoring/central-engine-dashboard.json` | P consumes O's requirements to add secret references, workload identity/network policy, pre-stop drain, serial promotion, dead-man alert, resource settings, dashboards, and alerts. Keep candidate private-action egress blocked; O does not edit `deploy/**`. Any deployment execution/automation beyond these exact repository paths is out-of-tree operator or platform evidence, not a repository edit. |
| 9. Release provenance (W10-O) | **O:** `.github/workflows/release-gates.yml`, `scripts/verify_reproducible_build.py` | Preserve pinned Release, ASan/UBSan, TSan, and byte-reproducibility jobs; generate signed `release-provenance.json` evidence bound to checksum, source revision, migration version, workflow run IDs, and test attestations. The generated bundle and its 400-day immutable release-storage retention are out-of-tree evidence, not additional repository-owned paths. |
| 10. Runbooks and rehearsal (W10-O) | **O:** `docs/runbooks/writer-lease.md`, `docs/runbooks/ambiguous-submission.md`, `docs/runbooks/durable-store-outage.md`, `docs/runbooks/audit-incident.md`, `docs/runbooks/secret-rotation.md`, `docs/runbooks/resource-pressure.md`, `docs/runbooks/crash-restart.md`, `docs/runbooks/backup-restore.md`, `docs/runbooks/deployment-rollback.md`, `docs/runbooks/mainnet-emergency-stop.md` | Write the named runbooks and execute the rehearsals after runtime/deployment interfaces stabilize. Report artifacts, two-person approvals, change-management templates, protected-environment settings, and any deployment automation are out-of-tree operator or platform evidence, not repository edits. |

Build-system registration is a final handoff to **B**, the sole `CMakeLists.txt` owner. O supplies B an out-of-tree add/delete manifest after sources and tests settle; no operations slice edits CMake concurrently.

## Tests and observable contracts

### Lease and safety contracts

- W4-O's focused tests race thirty-two local holders against a fake implementation of the W3-D abstract atomic transaction/token contract and produce exactly one grant; every other acquire is denied. After W6-D lands, SQLite integration and fault tests prove the same result against the account-bound SQLite store under its writer lock. No test or production topology introduces a network coordinator or second writable authoritative store.
- Renewal with wrong holder/token, expired monotonic deadline, mismatched account binding, or old epoch fails without extending the row. Release is idempotent only for the current holder/token and never makes a token reusable.
- A killed holder cannot be replaced before monotonic expiry plus 10-second quarantine. The replacement receives a lexicographically larger durability-owned `FenceToken`.
- SQLite I/O failure makes readiness false before a new sign/enqueue; unconsumed `FencedSubmissionPermit`s are rejected. An already emitted write may only be reconciled and recorded under a valid durable fence.
- Every request/order/risk/audit/reconciliation mutation with a stale token changes zero rows. A forced stale-token attempt emits the P0 signal and terminates the instance.
- Restore tests prove the epoch ledger is absent from every application backup, cannot be recreated from one, and advances/fsyncs before the first restored SQLite mutation. Crashes before ledger advancement, during replace/fsync, and before/after the SQLite token-mirror transaction never admit a reused epoch; recovery either stays fail-closed or advances again to a strictly larger epoch.

### Audit and redaction contracts

- For every required request transition, state row and audit row commit together or neither commits; injected audit failure prevents pre-submit signing.
- Audit hash-chain verification detects modification, deletion, and reorder. Daily root export is immutable and independently verifiable.
- Fixtures containing credentials, private key, signature, signed action, raw headers/body, or denylisted detail keys are rejected before persistence and absent from logs, metrics, traces, artifacts, and exception output.
- Duplicate/replayed requests generate a linked audit decision without a second submit. Persistent IDs remain queryable in restricted audit; exported telemetry uses stable HMAC correlation and bounded labels.

### Secret contracts

- Missing/denied/expired secret, secret-manager timeout, signer mismatch, or mainnet/testnet identity mismatch prevents readiness and submission.
- Buffers are non-copyable and zeroized on success, exception, rotation, and shutdown; crash artifacts are configured not to dump secret-bearing memory.
- Refresh at half-life succeeds without exposing secret metadata publicly. Failure at the 15-minute boundary removes readiness.
- Rotation rehearsal proves the old writer drains and loses egress before the new fence is acquired, new signer identity is reconciled, and old secret is revoked.

### Capacity, observability, and recovery contracts

- Histogram-derived p95/p99 agree with generated observations; counter reset/restart does not create negative rates; forbidden high-cardinality identity labels cannot compile or are rejected.
- Queue reaches its hard bound and rejects before accepting/allocating more work; every admitted unit releases capacity exactly once through success, failure, timeout, and shutdown.
- SIGTERM drains within 30 seconds. SIGKILL at each state-machine boundary restarts into unready reconciliation and never silently resubmits an ambiguous action.
- PITR restore meets RPO/RTO, uniqueness checks pass, audit chain/root verifies, fence epoch increases, private egress remains denied until sign-off, and final upstream reconciliation has no unexplained open order.
- Alert-rule tests inject each P0/P1 condition and prove a page with account alias/deployment/runbook link but no secrets or durable identity values.

### End-to-end canonical-flow contract

A live testnet request proves one `principal_id` owns its request/client-order IDs, reservation precedes risk/signing/submission, the active fence is captured, exactly one upstream action is emitted, one canonical normalized outcome is committed to durable state and audit, and the byte-equivalent outcome fields are returned to the client/query path. Repeating the request after disconnect and after process restart returns the durable outcome without a second upstream action.

## Staged testnet validation and evidence

All stages use a dedicated testnet account, protected environment, explicit approver, engine runtime attestation `network=testnet`, non-marketable limit prices at least 5% away from mid, maximum one open order, cancel deadline 15 seconds, per-order notional ≤ **$5 testnet-equivalent**, total submitted notional ≤ the stage cap, and a final zero-open-order/zero-position reconciliation. Any cleanup ambiguity fails the stage and disables later stages.

1. **Stage 0 — candidate provenance:** all Release tests, ASan/UBSan, TSan, and byte-for-byte reproducibility jobs pass for the exact commit (`.github/workflows/release-gates.yml:17-133`). Produce `central-engine`, `central-engine.sha256`, and signed `release-provenance.json`. These gates authorize testnet deployment only.
2. **Stage 1 — bounded smoke:** run the existing protected one-order place/cancel flow, preserving its explicit confirmation and max-size/notional checks (`.github/workflows/testnet-smoke.yml:73-114`) and redacted artifact (`.github/workflows/testnet-smoke.yml:116-123`). Require successful runtime attestation, canonical durable outcome, audit link, and final reconciliation. Produce `testnet-smoke-result.json`.
3. **Stage 2 — 2-hour functional soak:** at most one place/cancel pair every two minutes, **60 orders / $300 aggregate submitted notional**, mixed sides and supported order actions, forced client disconnect/replay every tenth request, one graceful restart at hour one. Require zero duplicates, zero unexplained orders, 100% audit completeness, availability ≥ 99.9%, p99 ≤ 2 seconds except planned restart, and reconciliation age ≤ 60 seconds while ready.
4. **Stage 3 — 72-hour bounded soak:** at most one place/cancel pair every five minutes, **864 orders / $4,320 aggregate submitted notional**, plus read/query traffic at forecast peak and private actions at forecast average. Require all safety SLOs at 100%/zero violations, availability ≥ 99.9%, latency and reconciliation SLOs met, no leak trend > 2%, capacity headroom targets met, no unresolved action at end, and no P0/P1 alert other than explicitly injected drills. Produce `testnet-soak-summary.json`, raw metrics export, `capacity-report.json`, `audit-consistency-report.json`, and `reconciliation-proof.json`.
5. **Stage 4 — controlled chaos window:** stop order generation before each fault, confirm at most one open order, then execute the drill matrix below with no more than **40 additional place/cancel pairs / $200 aggregate submitted notional**. Reset and reconcile between faults. Produce `chaos-drill-report.json`, `secret-rotation-drill.json`, `restore-drill-report.json`, and `rollback-rehearsal.json`.
6. **Stage 5 — release-candidate rehearsal:** deploy the exact checksum using the production serial procedure to the testnet environment, perform no-write canary, bounded write promotion, drain, rollback to the prior checksum, and roll forward again. Run the smoke after each transition. Require identical durable outcomes, monotonically increasing fences, and zero unreconciled order. Produce `deployment-rehearsal.json`.

Each summary is machine-readable, signed, schema-versioned, bound to commit/binary checksum/config digest/account alias/time range/workflow run IDs, and contains stage limits, counts, SLI numerators/denominators, alert timeline, fault injections, final reconciliation, artifact hashes, and approver roles. Failed attempts are retained alongside successful attempts; rerunning does not erase evidence.

## Operational failure drills

| Drill | Injection | Required observable behavior and pass condition |
|---|---|---|
| Crash before reserve commit | `SIGKILL` during parse/reserve transaction | No reservation or submit exists; restart remains unready until reconciliation, then replay may reserve once. |
| Crash after reserve, before sign | `SIGKILL` after durable reserve | No upstream action; restart identifies reserved/incomplete state, reconciles, then deterministically resumes or records a canonical non-submit outcome once. |
| Crash after network write, before response | Drop response and `SIGKILL` after write marker | No blind retry; durable state is `uncertain`, canonical outcome is `indeterminate`, and risk remains `submission_unknown`; restart queries upstream by owned IDs/action evidence, commits one canonical outcome, replay returns it. |
| Graceful restart | `SIGTERM` with queued and one in-flight action | Readiness drops first, new admissions stop, queue drains, emitted result is recorded, reconciliation succeeds, lease releases, exit ≤ 30 s. |
| SQLite I/O failure | Inject local SQLite busy/I/O/full failure while upstream remains reachable | Renewal failure immediately removes readiness; no new signature/enqueue; unconsumed `FencedSubmissionPermit`s fail; process exits before expiry; takeover waits expiry + quarantine. |
| Upstream partition | Block DNS/TCP and drop submit response separately | Durable state becomes `uncertain`, canonical outcome is `indeterminate`, risk remains `submission_unknown`, the queue stays bounded, and no automatic retry occurs; reconnect/reconciliation resolves all three domains. |
| Split writer attempt | Start two local processes against the same account-bound SQLite volume | Exactly one holds the volume attachment/writer lock and acquires; candidate private-action egress stays blocked; loser cannot sign, enqueue, or mutate; stale-token state write is rejected/P0. |
| Secret-manager outage/expiry | Deny fetch/refresh and advance fake expiry | Startup stays unready; running writer drains at 15-minute safety boundary; no secret appears in output. |
| Signer rotation | Rotate to a pre-authorized testnet key under two-person procedure | No overlapping writers, address/version validation passes, fence increases, reconcile-before-write, old version revoked, smoke succeeds. |
| Queue/resource exhaustion | Drive 2× peak and then exceed bound; constrain memory/fd | Backpressure occurs at configured bound without OOM or fd exhaustion; health remains live, private readiness may fail closed, recovery needs no data repair. |
| Disk/full audit failure | Exhaust audit/SQLite quota or reject audit transaction | Associated action is not signed; readiness drops; alert fires; after remediation, consistency scan is clean. |
| Backup restore | Restore SQLite PITR snapshot into isolated single-host environment | Ledger is not restored; under lock and blocked egress it advances beyond ledger and restored DB epochs and fsyncs before the first SQLite mutation; checksums/audit chain/uniqueness pass, RPO/RTO are met, and egress remains denied until reconciliation proof. |
| Clock skew | Offset application wall clock ±10 minutes | Lease behavior follows host monotonic-boottime deadlines, token ordering is unchanged, readiness does not permit expired local secret metadata. |
| Rollback | Promote candidate, inject SLO regression, drain and deploy prior checksum | Automatic promotion stops; prior compatible binary starts only after fence/quarantine and reconciliation; no schema downgrade or duplicate submit. |

No drill is run against mainnet. Fault tooling requires `network=testnet`, the protected opt-in, a dedicated account allowlist, stage caps, and an automatic 30-minute global stop. The harness always attempts cancel/reconciliation and uploads a redacted failure artifact even when the drill fails.

## Deployment, canary, promotion, and rollback

### Pre-deployment checklist

- [ ] Exact commit has green Release, ASan/UBSan, TSan, and reproducibility runs; checksum and provenance signatures verify.
- [ ] SQLite migration is forward-applied and verified; current and immediately previous binaries are both compatible with the resulting schema. Destructive schema cleanup is prohibited in the same release.
- [ ] Stage 1–5 evidence is successful and less than seven days old for the exact checksum/config schema; open P0/P1 incidents are zero.
- [ ] Capacity report demonstrates 2× peak; backup is < 10 minutes old; a successful restore drill is < 30 days old.
- [ ] Expected account/signer address, network, secret references/expiry, risk policy version, queue/resources, and alert routing are approved by Service Owner, Trading Risk, Security, and SRE.
- [ ] Prior binary/checksum/config and migration compatibility are staged; rollback commander and incident channel are named.

### Serial canary and bounded mainnet promotion

1. Deploy the candidate with private-action egress denied and no writer lease or writable volume attachment. Validate checksum/provenance, configuration, workload identity, signer address, read-only store compatibility, upstream public/read connectivity, dashboards, alerts, and backup freshness.
2. Put the active writer into drain, stop admission, settle/record emitted writes, run final reconciliation, release the lease, revoke its private-action egress, release the writer lock/sole writable volume attachment, and wait for the lease row to be released or for expiry plus quarantine. Never overlap writable active and candidate processes.
3. Attach the sole account-bound SQLite volume to the candidate, acquire `<db>.writer.lock`, acquire a fresh lease/fence through the durability store, and perform initial reconciliation while private-action egress remains denied. Compare account/open-order/durable-state snapshots to the drained writer.
4. Enable private-action egress under a two-person control. Submit one manually approved, non-marketable limit order at the stricter of risk policy or **$5 mainnet notional**, cancel within 15 seconds, and reconcile to zero open order/position delta. Bind its request/client-order IDs to the protected audit record and use only HMAC correlations in the change artifact.
5. Hold for 30 minutes. Go forward only if no P0/P1 alert, all safety SLOs are perfect, availability/latency/reconciliation are within objective, audit/state are consistent, and resource headroom is met. Then enable normal risk ceilings; no automatic volume ramp is needed because server risk remains authoritative.

### Rollback checklist and behavior

- [ ] Trigger rollback on any safety violation, signer/network mismatch, duplicate/ambiguous growth, audit failure, readiness/reconciliation breach, five-minute availability < 99%, p99 > 5 seconds for 10 minutes, or resource saturation. Promotion is stopped automatically; rollback itself requires an operator because order ambiguity must be inspected.
- [ ] Remove readiness and admission, block candidate private-action egress, drain up to 20 seconds, record emitted outcomes, and reconcile. Preserve logs, metrics, lease row, audit roots, config digest, and upstream correlations.
- [ ] Release lease only after a clean reconciliation. If release/store status is uncertain, terminate and wait for expiry plus quarantine; never force-delete the lease.
- [ ] Start the prior verified checksum only if its schema compatibility guard passes. It fetches secrets anew, obtains a strictly larger fence, and reconciles before readiness. Do not restore an old database merely to accommodate an old binary.
- [ ] If the prior binary cannot read the migrated schema, remain fail-closed and roll forward with a corrective release. If durable state is suspect, invoke isolated SQLite PITR restore and the D-owned ledger advance/fsync protocol; never serve from two stores.
- [ ] Run bounded smoke, confirm state/audit uniqueness and zero unexplained order, close or escalate the incident, and produce `production-rollback-report.json`.

## Operator runbooks

Each runbook contains prerequisites, exact observables, fail-closed commands/actions, decision points, evidence capture, escalation roles, and recovery verification. Each is rehearsed on testnet before sign-off:

1. **Writer lease lost / split-writer suspected:** block private egress first, inspect the account-bound SQLite lease and host-monotonic deadlines under the writer lock, preserve tokens/holders, terminate the stale process, wait quarantine, reconcile, and page P0. Never delete/shorten a lease manually.
2. **Ambiguous submission / upstream partition:** stop retries, locate durable `submit_armed`/`uncertain` state and audit correlation, retain risk `submission_unknown`, query upstream/open orders, normalize one `hyperliquid::NormalizedOrderOutcome`, commit all domains under the current fence, verify client replay, then restore readiness.
3. **SQLite store outage:** remove readiness, stop signing, drain already emitted writes into a local redacted incident list only for reconciliation (not as an alternate state store), terminate before lease expiry, recover the account-bound store, reconcile, reacquire.
4. **Audit failure or suspected leakage:** stop private actions, preserve restricted evidence, revoke exposed credential if any, validate state/audit consistency, rebuild signed root, and obtain Security approval before resuming.
5. **Secret-manager outage and credential rotation:** observe expiry boundaries, drain at safety threshold, validate new signer address/version in no-write mode, serially transfer lease/egress, reconcile, revoke old version.
6. **Queue saturation/resource pressure:** keep queue bound fixed, verify backpressure, reduce admission/risk-approved traffic, drain or restart only after ambiguity check, then create capacity change evidence.
7. **Crash/restart:** determine last holder/token and monotonic expiry, wait quarantine if uncertain, start no-write under the writer lock, reconcile reservations/open orders, acquire a fresh fence, then readiness.
8. **Backup restore/PITR:** isolate and revoke old environment, acquire the writer lock with egress blocked, restore/verify SQLite read-only, advance and fsync the D-owned non-restored epoch ledger before the first database mutation, transactionally mirror the current token, reconcile the RPO interval and identity uniqueness, require two-person approval, then bounded promotion.
9. **Deployment rollback:** use the checklist above; verify schema compatibility and old checksum, serial lease transfer, reconcile before/after, bounded smoke, artifact capture.
10. **Mainnet emergency stop:** revoke private-action egress and admission, preserve cancel capability only if explicitly approved by Trading Risk, drain/reconcile, page Service Owner/SRE/Security/Trading Risk, and require a new go/no-go record to resume.

## Mainnet go/no-go evidence and final production sign-off

The change manager assembles one immutable evidence bundle keyed by release SHA-256. Missing, mismatched, expired, or unsigned evidence is an automatic **NO-GO**.

### Named artifacts

- `central-engine` and `central-engine.sha256`
- `release-provenance.json` (commit, toolchain image digest, Release/ASan-UBSan/TSan/reproducibility run IDs and results, source/config/migration digests)
- `testnet-smoke-result.json`
- `testnet-soak-summary.json` plus raw redacted metrics export
- `capacity-report.json`
- `audit-consistency-report.json` and latest signed audit-chain root
- `reconciliation-proof.json`
- `chaos-drill-report.json`
- `secret-rotation-drill.json`
- `restore-drill-report.json`
- `deployment-rehearsal.json`
- `rollback-rehearsal.json`
- `alert-routing-test.json` and dashboard snapshot/export
- `production-change-record.json` (window, account alias, exact config/risk versions, owners, rollback checksum)
- `go-no-go-signoff.json`

### Sign-off checklist

- [ ] **Release Engineering:** checksum/provenance signatures match the deployed binary; Release tests, ASan/UBSan, TSan, and reproducibility all passed for that commit.
- [ ] **Service Owner:** canonical flow and durable identity ownership tests passed; no incomplete placeholder/migration compatibility issue remains.
- [ ] **SRE:** 72-hour soak meets every SLO and headroom target; chaos, crash/restart, partition, alert routing, deployment, and rollback rehearsals passed; dashboards and runbooks are accessible.
- [ ] **Durability Owner/SRE:** verified backup age < 10 minutes; restore drill age < 30 days; RPO/RTO met; ledger exclusion, strictly increasing epoch, pre-mutation fsync, SQLite token mirror, and uniqueness/reconciliation proofs passed.
- [ ] **Security:** workload identity, secret references, signer address, redaction scan, audit access/hash root, rotation/revocation rehearsal, private-egress fencing, and artifact access/retention passed.
- [ ] **Trading Risk:** account/network, server risk policy version, first-order $5 cap, cancel/reconciliation procedure, emergency stop, and final zero-open-order/zero-position testnet proof approved.
- [ ] **Change Manager:** no open P0/P1 incidents, error budget is not exhausted, dependency status is green, candidate/prior checksums and rollback commander are recorded, and two-person mainnet write approval is active.
- [ ] `go-no-go-signoff.json` contains artifact SHA-256 values, release/config/migration/risk versions, testnet account alias, evidence timestamps, explicit `GO`, approval role identities/timestamps/signatures, promotion window, and rollback triggers. It contains no secret or raw durable identity.

CI success without the live artifacts above is a **NO-GO**. Testnet success for a different checksum, configuration schema, signer identity, or risk policy is a **NO-GO**. After the first mainnet write, add `mainnet-canary-result.json` and the final reconciliation proof to the immutable bundle before normal ceilings are enabled.

## Rollout and migration sequence

1. Land canonical contracts in ledger order: transport's `central::PrincipalId`; W3-D's abstract account-bound durable transaction/store interface, `FenceToken`, `SubmissionToken`, and epoch-ledger contract; then the response/state, risk, readiness, lease, gateway, and audit consumers at their assigned waves.
2. From G3, W4-O lands lease/fenced-permit against the W3-D abstractions and proves it with a focused fake store; it neither waits for nor edits SQLite schema/implementation. O-only secrets and later telemetry proceed at their ledger gates.
3. At W6-D, D alone lands the additive SQLite schema/store and epoch-ledger implementation behind the frozen contracts. Backup/restore tooling waits for that implementation and, at W10-O after G9, executes isolated restore/ledger-advance/fsync rehearsal against the exact W9-P deployment assets before any production promotion.
4. I alone integrates runtime shared files once, preserving the canonical flow and all three gateway proofs and making lease/audit failures fail closed. P later owns deployment/monitoring files; B registers settled sources/tests in CMake last.
5. Deploy monitoring and alert rules with no traffic; exercise every page route and dead-man signal.
6. Run Stages 0–5 on testnet. Fixes create a new checksum and restart evidence at Stage 0; evidence is never carried across binary changes. Monitoring-only changes repeat Stages 0, 1, 3, and affected drills.
7. Enable production secret references/workload identity and no-write canary. Perform serial mainnet promotion and bounded first write.
8. Hold 30 minutes, archive canary evidence, then enable normal server risk ceilings. Review SLO/error budget daily for seven days; any safety invariant violation immediately disables writes.
9. After one full release cycle and a successful rollback rehearsal on the additive schema, a later release may remove obsolete schema fields. No compatibility shim remains indefinitely.

## Failure and rollback principles

- **Fail closed on uncertainty:** lease, identity, signer, audit, risk, durable-store, upstream network identity, or reconciliation uncertainty prevents a new sign/write.
- **Never convert ambiguity into retry:** once a network write may have occurred, durable state is `uncertain`, the canonical outcome is `indeterminate`, and risk exposure is `submission_unknown`; only authoritative reconciliation can strengthen those domains.
- **State and response never diverge:** the response uses the same committed `hyperliquid::NormalizedOrderOutcome`; no operational adapter invents another status.
- **No forced leadership:** operators may block egress, terminate, wait, reconcile, or orchestrate the D-owned ledger advance during an isolated restore; they may not create/restore/decrement the ledger, mutate restored SQLite before ledger fsync, delete a lease, reuse a token, bypass quarantine, or bypass signer/network validation.
- **Rollback is serial:** stop/drain/fence candidate, verify compatible prior checksum, obtain a new durability-owned token through the account-bound store, reconcile, then ready. When rollback cannot preserve schema/state safety, remain unavailable and roll forward.
- **Evidence is durable:** incident and failed-drill artifacts are immutable and retained; successful reruns do not overwrite them.

## Dependencies

- **Identity/durability workstream:** owns the account-bound SQLite schema/store and transaction API, bounded keys, atomic reserve/dedup/ownership/outcome state, `FenceToken`, `SubmissionToken`, `DurableOutcomeSink`, current-token transaction, and local durable monotonic epoch ledger. Operations consumes these contracts for lease enforcement, audit participation, and restore orchestration; it does not redefine or own them.
- **Response/state workstream:** owns `hyperliquid::NormalizedOrderOutcome`, the sole seven-outcome representation shared by durable state, audit, client response, query/replay, and reconciliation. Audit consumes it; operations must not remap it.
- **Risk-controls workstream:** owns versioned server risk decisions/reasons and `submission_unknown` exposure before signing. Audit and go/no-go artifacts consume the policy version, decision, and unresolved exposure.
- **Readiness/recovery workstream:** owns `LifecycleWritePermit`, readiness composition, initial/periodic reconciliation, ambiguity resolution, drain lifecycle, and health status. It consumes lease/secret/store/telemetry signals defined here.
- **Transport/security workstream:** supplies authenticated `central::PrincipalId`, workload/network policy, TLS, bounded requests, and absence of connection IDs from durable identity. Audit consumes authenticated principal only.
- Infrastructure remains one process, one Hyperliquid account, one active writer, one account-bound SQLite store on a durable single-writer volume, its advisory lock, and a local D-owned epoch ledger excluded from application-database restores. Required external services are only backup object storage, secret manager, time-series/alert manager, protected CI environments, a dedicated testnet account, and upstream account/read APIs. No distributed database, replicated writer, consensus service, or lease control plane is introduced.

## Risks and resolved operating decisions

| Risk/open decision | Conservative production decision | Residual risk/trigger |
|---|---|---|
| Upstream cannot validate application fence tokens | Single active writer/volume, advisory lock, host-monotonic lease, `FencedSubmissionPermit` lifetime, expiry quarantine, full SQLite fence predicates, and private-action egress revocation are all mandatory | Any evidence that an emitted request can remain in flight > 10 s blocks promotion until TTL/quarantine are increased and drills repeated |
| Local SQLite/volume failure may sacrifice availability | Prefer safety: immediate unready, no new sign/enqueue, terminate before expiry; never fall back to a second store or remote lease service | Availability SLO may burn; never relax fencing or add a distributed control plane to recover it |
| Restore can regress application data/token counters | D-owned local epoch ledger is excluded from application restores, advanced beyond both ledger and restored DB, and fsynced before any restored SQLite mutation; current full token is then mirrored transactionally | Missing/corrupt/non-monotonic ledger blocks restore and writes; it is never recreated from an application backup |
| Audit contains durable client identity | Restrict/encrypt/access-log it, retain 400 days, export only HMAC correlations; prohibit raw payloads/secrets | Security review may mandate longer retention, but never broader fields |
| Current average-only process metric cannot prove percentile SLOs | Add fixed-bucket cumulative histograms and external time-series persistence | Bucket changes are an SLI schema change and require dashboard/alert compatibility review |
| 1,000-entry queue under 512 MiB might be unsafe for future request sizes | Formula caps it using measured p99 memory and reserves 50% headroom; reject capacity evidence below 100 | Traffic/model change requires new capacity report and soak |
| A parallel canary could violate single-writer rule | Canary is read-only with private-action egress blocked; promotion is serial | No active/active experiment on the production account |
| Hot signer rotation adds in-flight identity ambiguity | Drain-and-restart only, with two-person approval and reconciliation | Hot rotation remains out of scope until a separately proved design exists |
| Backup RPO allows an ambiguous five-minute interval | Reconcile the entire interval before writes; never trust restored terminal state blindly | If upstream cannot resolve the interval, remain fail-closed and escalate |
| CI artifact retention is currently short | Copy signed evidence to immutable production release storage for 400 days | CI storage remains convenience, not system of record |
