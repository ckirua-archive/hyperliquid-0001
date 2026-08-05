# Shared contracts and implementation ownership

## Authority

This is the authoritative implementation handoff for workstreams 01–06. Where their names or bounds differ, this file wins. Future agents must not add aliases, compatibility overloads, parallel DTOs, a second serializer, or a second state taxonomy. A shared contract changes only through the procedure below.

Initial production topology is one process, one Hyperliquid account, one active writer, and one account-bound SQLite store on a durable single-writer volume. Lease and recovery work do not authorize active/active submission.

## Frozen names, bounds, and keys

### Identity

Transport/security solely owns `include/authenticated_connection.hpp`:

```cpp
namespace central {
using ClientId = std::uint64_t;  // socket lifecycle and response routing only

class PrincipalId {
 public:
  static constexpr std::size_t max_size = 128;
  static std::expected<PrincipalId, PrincipalError> parse(std::string_view);
  std::string_view value() const noexcept;
};

struct AuthenticatedConnection {
  ClientId connection_id;
  PrincipalId principal_id;
  AuthMethod method;
  std::string credential_id;
  std::chrono::system_clock::time_point authenticated_at;
  std::chrono::system_clock::time_point reauthenticate_at;
  bool can_submit_orders;
};
}
```

`PrincipalId` is not a `std::string` alias. It is authenticated before application JSON parsing and matches exactly `[A-Za-z0-9][A-Za-z0-9._:@/-]{0,127}` over ASCII, with no whitespace/control/high bytes, backslash, `..` path segment, leading/trailing slash, case folding, percent-escape normalization, or payload override.

Identity/durability solely owns these types in `include/durable_order_store.hpp`:

```cpp
struct RequestKey {
  central::PrincipalId principal_id;
  std::string request_id;
  friend bool operator==(const RequestKey&, const RequestKey&) = default;
};
struct ClientOrderKey {
  central::PrincipalId principal_id;
  std::string client_order_id;
  friend bool operator==(const ClientOrderKey&, const ClientOrderKey&) = default;
};
```

The only durable key shapes are `(principal_id, request_id)` and `(principal_id, client_order_id)`. Account-wide `client_order_id` uniqueness additionally prevents cross-principal takeover. Neither key is reusable or transferable after rejection, cancellation, fill, cache expiry, restart, or migration. Connection ID is absent from persistence, risk, recovery, order ownership, audit identity, and fencing.

### Shared bounds

Bounds are bytes after canonical validation.

| Field | Frozen bound/validation |
|---|---|
| `principal_id` | 1..128 ASCII bytes through `PrincipalId::parse` |
| `request_id` | 1..128 printable canonical UTF-8 bytes; no NUL/control |
| `client_order_id` | 1..128 printable canonical UTF-8 bytes; no NUL/control. This stricter response/state bound resolves the durability plan's proposed 256-byte bound; schema constraints use 128 |
| `exchange_order_id` | 1..128 validated bytes when present |
| `credential_id` | 1..64 non-secret bytes; bearer registry at most 10,000 entries |
| fingerprint/action/body hash | exactly 32 bytes, SHA-256 |
| response/state decimal token | at most 64 canonical bytes; no exponent or binary-float conversion; zero is a value |
| risk decimal | at most 18 fractional digits, checked 128-bit scaled coefficient; products checked in 256 bits |
| status/allowlisted exchange code | at most 64 bytes, exact matching only |
| canonical response JSON | at most 4096 bytes |
| WebSocket message | at most 64 KiB aggregate, text only |
| upgrade headers | at most 8 KiB total and 32 fields |
| audit detail value | at most 256 validated UTF-8 bytes in an enum-keyed allowlist |

Any shared string not bounded in its owning plan must receive a bound through this contract-change process before becoming a public interface; an unchecked `std::string` is not a substitute.

### Outcome model

Response/state solely owns the public model in `include/hyperliquid.hpp`. The canonical type is exactly `hyperliquid::NormalizedOrderOutcome`. `NormalizedOutcome`, `SubmitResult`, nested alternative state enums, and application-private response DTOs are prohibited after cutover.

Frozen public types are:

- `CanonicalOrderOutcome`: `accepted`, `open`, `partially_filled`, `filled`, `canceled`, `rejected`, `indeterminate`;
- `OutcomeSource`: `exchange_response`, `local_pre_submit`, `transport_failure`, `timeout`, `simulation`, `reconciliation`;
- `SubmissionPhase`: `reserved`, `queued`, `write_started`, `awaiting_reply`;
- `OutcomeFailureCategory`: the closed enum in plan 05 (`none` through `internal`);
- `OutcomeReason`: the closed enum in plan 05;
- `DecimalQuantity`, `OutcomeCorrelation`, `OutcomeQuantities`, `NormalizedOrderOutcome`, and `PersistedOrderOutcome` as specified in plan 05.

`OutcomeCorrelation::principal_id` is `central::PrincipalId`, not unchecked text. `transport_id` is gateway-local only. `exchange_sequence` is optional and never synthesized. `durable_sequence` is allocated transactionally per account and totally orders projection updates.

`PersistedOrderOutcome` is the only client-serializer input. The sole serializer is declared in new `include/client_outcome_serializer.hpp` and implemented in new `src/protocol/client_outcome_serializer.cpp`:

```cpp
std::string serialize_client_outcome(const hyperliquid::PersistedOrderOutcome&);
```

It emits the plan-05 schema version 2, preserves additive legacy top-level fields, and returns the committed `response_json`. There is no error decorator or dry-run serializer fork.

### Error and outcome semantics

| Boundary/evidence | Required result |
|---|---|
| Upgrade authentication failure | Minimal 401/403/503 or close; no durable outcome, risk, sign, or submit |
| Local parse/identity/reservation/risk/signing denial before any write | `rejected` with exact stable category/reason; persist if T1 already reserved |
| Proven pre-write capacity/shutdown/DNS/TCP/TLS/WebSocket failure | `rejected` with exact category/reason |
| Timeout/shutdown/transport failure at or after `write_started` | `indeterminate`, `retryable=false`, reconciliation required; never resubmit |
| Valid explicit exchange rejection | `rejected/exchange_rejection/exchange_rejected` |
| Bare response `ok`/ack | `accepted`, never inferred `open` or `canceled`; reconcile |
| Exact valid disposition | Corresponding `open`, `partially_filled`, `filled`, or `canceled` |
| Matched malformed, unknown, contradictory, quantity-invalid, or correlation-mismatched reply | Specific `indeterminate`; close readiness |
| Missing transport ID | No callback or body-ID guess; pending request times out/reconciles |
| Store failure after possible write | No fabricated response; retain durable armed state and reconcile |
| Incomplete reconciliation evidence | Persist/retain `indeterminate`; keep account writer unready |

Successful outcomes require category `none`; `rejected` requires definitive proof that no unknown exchange effect remains; `indeterminate` always requires reconciliation. `retryable` never authorizes a different payload under the same request ID. Raw upstream bodies/reasons, signed material, secrets, nonces, and unrestricted exceptions never enter outcome, response, metrics, or general logs.

Allowed strengthening is only `accepted -> open|partially_filled|filled|canceled|rejected`, `indeterminate -> accepted|open|partially_filled|filled|canceled|rejected`, `open -> partially_filled|filled|canceled`, monotonic `partially_filled -> partially_filled|filled|canceled`, and identical terminal replay. Conflicting terminal evidence preserves the first durable state, quarantines bounded evidence, and closes readiness.

### Durable states and permit names

`DurableRequestStatus` is exactly `reserved`, `risk_approved`, `retryable_pre_submit`, `submit_armed`, `uncertain`, `accepted`, `upstream_rejected`, `risk_rejected`, `invalid_rejected`.

Similar terms remain domain-specific:

- `submit_armed`: durable pre-submit barrier committed;
- `uncertain`: durable request may have reached upstream;
- `indeterminate`: canonical unresolved outcome;
- `submission_unknown`: risk ledger retains maximum exposure.

Do not add `submission_started`, `submitted_pending`, or `pending_reconciliation` states; those prose terms map to the states above.

Identity/durability owns:

```cpp
struct FenceToken {
  std::uint64_t fence_epoch;
  std::uint64_t fence_counter;
  friend bool operator==(const FenceToken&, const FenceToken&) = default;
};
```

The D-owned local durable monotonic epoch ledger is stored outside the application database and excluded from every application-database backup/restore set. The full current `FenceToken` is also stored transactionally in SQLite; `schema_meta.fence_epoch` represents its `fence_epoch`, and the current counter is part of the same fenced metadata transaction. Every request/order/risk/audit/reconciliation mutation predicates transactionally on account, both token fields, and the current epoch. A stale fence changes zero rows and closes readiness.

Three distinct permit names resolve two plans' ambiguous `SubmissionPermit` name:

- `LifecycleWritePermit` — readiness-owned proof of guard-valid lifecycle/writer/transport/snapshot generations;
- `FencedSubmissionPermit` — operations-owned, one-use account/reservation permit with sufficient lease lifetime;
- `SubmissionToken` — durability-owned, non-copyable proof returned only after `submit_armed` commits.

Production gateway submission requires all three. Validation occurs before signing where applicable, before arming, and at enqueue.

Initial writer exclusivity combines one replica/volume attachment, advisory lock on `<db>.writer.lock`, account-bound SQLite fence predicates, private-action egress for only the promoted writer, and reconciliation after each epoch. Operations defaults remain lease TTL 30 s, renewal 5 s, minimum remaining 15 s, submit deadline 10 s, quarantine 10 s. These harden the SQLite single writer; they do not create distributed failover. Restore runs no-write under the lock with private egress denied and never restores, recreates, truncates, or derives the local ledger from an application-database backup. Before any restored-database mutation, durability advances the ledger to an epoch strictly greater than both its current epoch and the restored SQLite epoch, atomically persists and fsyncs it, then transactionally mirrors the full current token in SQLite. A crash at any boundary remains no-write until that sequence safely resumes; promotion additionally requires full reconciliation.

## Canonical flow and transaction invariants

The complete flow is:

1. authenticate and construct immutable `AuthenticatedConnection`;
2. parse, validate, canonicalize, and fingerprint;
3. **T1 reserve:** atomically reserve request and placement ownership and allocate `FenceToken`;
4. **T2 risk:** evaluate and atomically persist decision/audit and exposure reservation;
5. acquire/validate lifecycle and fenced permits;
6. only on allow, allocate nonce and sign outside SQL;
7. **T3 arm:** persist action hash, nonce, attempt 1, and `submit_armed`; return `SubmissionToken` after commit;
8. revalidate permits and submit exactly once through the token-bearing gateway;
9. parse bounded facts and normalize to `NormalizedOrderOutcome`;
10. **T4 outcome:** atomically commit outcome, client-order transition, risk disposition, audit/outbox, durable sequence, and canonical response under the fence;
11. apply projection idempotently by durable sequence;
12. send exactly `PersistedOrderOutcome.response_json`.

Dry-run uses reserve, risk, normalize, commit, project, serialize, and replay with `source=simulation`; it skips sign/arm/submit and never makes production ready.

Cancels authenticate, reserve their request, verify owned target, and bypass exposure/kill-switch rejection, but still use decision, fence, signing, arm, normalization, and durable outcome. Definitive cancel releases risk; unknown cancel retains it. Amend is one atomic replacement; batch admission is all-or-none. Amend/batch live capability remains disabled until signing, normalization, durability, and reconciliation are complete.

Hard invariants:

- T1 creates request and placement ownership together or neither; no later stage runs without its committed fence.
- T2 allow/reject plus audit/reservation commits before nonce/signing.
- No upstream call exists without committed T3 and `SubmissionToken`; placement attempt count is exactly one.
- Crash at/after T3 never resubmits automatically. Open-snapshot absence alone is not terminal proof.
- T4 changes request/order/risk/audit/response/sequence together or none.
- Client response follows T4; disconnect never releases a key.
- Same-value duplicate outcome returns the existing record; divergent duplicate/stale fence mutates nothing and closes readiness.
- Every risk rejection observes zero nonce, signer, enqueue, and upstream-write calls.
- Unknown exposure survives restart until authoritative reconciliation.

## Shared interface ownership and consumers

| Contract | Sole owner / file | Producer | Named consumers |
|---|---|---|---|
| `PrincipalId`, `AuthenticatedConnection` | Transport / `include/authenticated_connection.hpp` | Upgrade authenticator | Engine, durability, risk, audit, outcome correlation, runtime |
| Keys, `FenceToken`, statuses, `SubmissionToken`, `RecoveryRecord`, `DurableOutcomeSink` | Durability / `include/durable_order_store.hpp` | SQLite store | Risk adapter, response commit, recovery, audit, runtime |
| `NormalizedOrderOutcome`, enums, quantities, `PersistedOrderOutcome` | Response/state / `include/hyperliquid.hpp` | Adapter and reconciliation normalizer | Store, risk, audit, projection, serializer, recovery, metrics |
| `ParsedExchangeResponse`, `WireParseFailure` | Transport / private in `src/exchange/hyperliquid_ws.cpp` | Bounded parser | Adapter only |
| `SubmissionContext`, `OrderGatewayAdapter` | Response/state / `include/order_gateway_adapter.hpp` | Reserved context plus parser/reconciliation facts | Gateway, recovery, outcome coordinator |
| `Decimal18`, signed decimal, notional types | Risk / `include/risk_decimal.hpp` | Exact parser/feed adapter | Policy, risk state/store |
| `RiskCode`, decision/rejection/permit/service/control | Risk / `include/risk.hpp` | Risk evaluator | Store/audit, runtime, readiness, metrics |
| `RiskSnapshot` | Risk / `include/risk_state.hpp` | Committed state adapter | Risk service/readiness |
| Lifecycle/reasons/snapshot/`LifecycleWritePermit` | Readiness / `include/startup_lifecycle.hpp` | Startup coordinator | Health, runtime, gateway, telemetry |
| Snapshot/recovery/checkpoint types | Readiness / `include/reconciliation.hpp` | Reconciliation coordinator | Store transaction, risk state, readiness |
| Lease/grant/`FencedSubmissionPermit` | Operations / `include/account_lease.hpp` | SQLite-backed lease | Lifecycle, store predicates, runtime, audit |
| Typed audit hook/record | Operations / `include/audit.hpp` | Durable transaction participants | Export, backup, evidence |
| Secret provider/material | Operations / `include/secret_provider.hpp` | Workload identity provider | Signer/bootstrap/lifecycle |
| Client serializer | Response/state / `include/client_outcome_serializer.hpp` | Persisted outcome | Router/replay only |
| Health schema | Readiness / `include/health.hpp`, `src/runtime/health.cpp` | One lifecycle snapshot | Routing/deployment/alerts |
| Metrics/observability | Operations / `include/metrics.hpp`, `include/observability.hpp`, `src/runtime/observability.cpp` | Typed bounded events | Scraper/dashboards/alerts only |

`RiskCode` is the closed enum and fixed precedence from plan 01. It serializes exactly as `risk_...`; response/state maps it to category `risk` without generic collapse, durability stores the same code, and audit/metrics consume it. At most one fresh reevaluation follows `risk_state_conflict` before signing. Provider/arithmetic/audit/store failures fail closed and engage/retain kill.

## Lifecycle prerequisites

`LifecycleState` is exactly `validating_configuration`, `validating_signer`, `opening_store`, `connecting_upstream`, `recovering_requests`, `reconciling_snapshot`, `serving`, `degraded`, `draining`, `stopped`. It is a guarded graph, not an ordinal; draining/stopped are terminal per generation.

Readiness is 200 only for `serving` while all are valid in one lifecycle/account/writer/transport/snapshot generation:

1. immutable runtime, transport/auth, risk, secret-reference, account, and network config;
2. signer identity/account/network match;
3. valid ingress auth/credential generation;
4. SQLite schema/account/integrity/PRAGMAs/write probe plus audit health;
5. writer lock, lease, current fence, and private egress;
6. info/submission upstream TLS and account/network validation;
7. completed durable recovery scan with fenced ownership of unresolved work;
8. committed authoritative initial reconciliation/checkpoint;
9. no unresolved startup armed/uncertain or canonical accepted/indeterminate outcome;
10. fresh reconciliation and bounded projection lag;
11. valid full risk policy/providers/store/audit and explicitly disengaged kill switch;
12. valid secret material outside its drain boundary.

Readiness owns one extended `ReadinessReason` enum for these guards. Other workstreams emit typed dependency events, not private strings/booleans. `/ready` status/body come from one immutable snapshot. Any lost guard closes write gate/readiness before cleanup; recovery repeats the earliest invalid phase. Listener opens only after first serving. Drain order is gate/readiness, accepts/retries, durable classification, flush, upstream close, lease/lock release last among write-capable resources, health stop last.

## Dependency gates

- **G0 contract freeze:** this file is accepted; no alternative names, bounds, ownership, or wave graph.
- **G1 identity/foundations:** W1-T/R/L/O contracts are green; `PrincipalId` is immutable and no durable `ClientId` exists.
- **G2 outcome:** W2-S's seven-outcome public model and sole serializer are green before durability names them.
- **G3 durable interface:** W3-D's contract-only header defines keys, statuses, `FenceToken`, `SubmissionToken`, recovery, transaction, and ledger semantics; no SQLite implementation/schema has landed.
- **G4 first consumers:** W4-R/L/S/O consume the green D interface; L's exact account-state feed and R's closed codes exist before later consumers.
- **G5 all consumers/gateway:** W5-R/T/O consume only G4 producers; T's gateway and O's typed audit contracts are green before D implementation and L recovery integration.
- **G6 implementation:** W6-D SQLite/schema/restore fencing and W6-O telemetry are green.
- **G7 components:** W7-L consumes the green W5-T gateway and W6-D store.
- **G8 integration:** W8-I's sole `src/app/main.cpp`/runtime/public cutover proves the canonical trace and call counts.
- **G9 cleanup/deployment:** W9-D/S obsolete paths are gone and W9-P's sole deployment names/assets are frozen.
- **G10 operations:** W10-O validates and documents the already-green P assets, including restore/firewall/monitoring names.
- **G11 release:** W11-B alone changes CMake and runs consolidated source acceptance.

Only assignments whose complete producer contracts exist at the preceding green gate run in parallel. D interfaces precede every R/L/S/O durable consumer; R's closed codes precede O's typed audit contract; all consumer contracts precede D's SQLite implementation; T's gateway interface and D's store implementation precede L's startup-recovery integration; P's deployment names/assets precede O's operational validation. A same-wave dependency is invalid, not an invitation to draft against an unavailable API.

## File ownership by wave

Owner IDs: **T** transport, **D** durability, **R** risk, **S** response/state, **L** lifecycle/recovery, **O** operations, **I** runtime integration, **P** deployment integration, **B** build integration. Only the primary owner edits listed paths in that wave. These waves, IDs, and exact file sets are identical to the README dispatch; a mismatch stops dispatch.

### Wave 0 — shared-contract freeze

| Assignment | Exact files |
|---|---|
| W0-Orchestrator | No repository files |

### Wave 1 — identity and independent foundations

| Assignment | Exact files |
|---|---|
| W1-T | `include/authenticated_connection.hpp`, `include/client_auth.hpp`, `src/app/client_auth.cpp`, `include/engine.hpp`, `tests/client_auth_contracts.cpp`, `tests/identity_binding_contracts.cpp`, `tests/engine_async_contracts.cpp` |
| W1-R | `include/risk_decimal.hpp`, `src/risk/risk_decimal.cpp`, `include/risk_config.hpp`, `src/risk/risk_config.cpp`, `tests/risk_decimal_contracts.cpp`, `tests/risk_config_contracts.cpp` |
| W1-L | `include/startup_lifecycle.hpp`, `src/runtime/startup_lifecycle.cpp`, `tests/startup_lifecycle_contracts.cpp` |
| W1-O | `include/secret_provider.hpp`, `src/runtime/secret_provider.cpp`, `tests/secret_provider_contracts.cpp` |

### Wave 2 — canonical outcome and sole serializer

| Assignment | Exact files |
|---|---|
| W2-S | `include/hyperliquid.hpp`, `include/order_gateway_adapter.hpp`, `src/orders/order_gateway_adapter.cpp`, `include/client_outcome_serializer.hpp`, `src/protocol/client_outcome_serializer.cpp`, `tests/order_gateway_adapter_contracts.cpp`, `tests/client_response_contracts.cpp`, `tests/response_fidelity_contracts.cpp` |

W2-S is serialized before durability. `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp` are the only serializer paths.

### Wave 3 — D-owned durable contract-only checkpoint

| Assignment | Exact files |
|---|---|
| W3-D | `include/durable_order_store.hpp`, `tests/client_identity_contracts.cpp` |

W3-D lands exact keys and 128-byte bounds, statuses, `FenceToken`, non-copyable `SubmissionToken`, recovery/transaction/store interfaces, and local-ledger semantics. It does not edit SQLite implementation/schema. In `tests/client_identity_contracts.cpp`, D replaces only obsolete registry TTL/release cases with permanent principal-bound durable identity cases and preserves all other identity tests. No other assignment owns that surgical migration.

### Wave 4 — first durable-interface consumers

| Assignment | Exact files |
|---|---|
| W4-R | `include/risk.hpp`, `src/risk/risk.cpp`, `tests/risk_contracts.cpp` |
| W4-L | `include/account_state.hpp`, `src/orders/account_state.cpp`, `include/reconciliation.hpp`, `src/orders/reconciliation.cpp`, `tests/reconciliation_contracts.cpp`, `tests/reconnect_reconciliation_contracts.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, `tests/health_contracts.cpp` |
| W4-S | `include/order_state.hpp`, `src/orders/order_state.cpp`, `tests/order_state_contracts.cpp` |
| W4-O | `include/account_lease.hpp`, `src/runtime/account_lease.cpp`, `tests/account_lease_contracts.cpp` |

Every W4 assignment consumes the green W3-D interface. L solely owns the exact account-state feed paths. O owns lease and `FencedSubmissionPermit`; it consumes rather than defines D's `FenceToken`.

### Wave 5 — second consumers: risk adapter, gateway, and audit

| Assignment | Exact files |
|---|---|
| W5-R | `include/risk_state.hpp`, `src/risk/risk_state.cpp`, `tests/risk_state_contracts.cpp`, `tests/risk_concurrency_contracts.cpp` |
| W5-T | `include/hyperliquid_ws.hpp`, `src/exchange/hyperliquid_ws.cpp`, `tests/exchange_response_contracts.cpp`, `tests/exchange_gateway_contracts.cpp`, `tests/websocket_lifecycle_contracts.cpp`, `tests/websocket_reconnect_contracts.cpp`, `tests/hyperliquid_http_tls_contracts.cpp` |
| W5-O | `include/audit.hpp`, `src/runtime/audit.cpp`, `tests/audit_contracts.cpp` |

W5-R consumes W4-L's exact feed, W5-T consumes W4-L/O contracts, and W5-O consumes W4-R's closed codes. W5-T owns the consolidated three-proof gateway enqueue interface.

### Wave 6 — SQLite implementation and bounded telemetry

| Assignment | Exact files |
|---|---|
| W6-D | `src/persistence/sqlite_order_store.cpp`, `src/persistence/sqlite_schema.cpp`, `tests/durable_order_store_contracts.cpp`, `tests/sqlite_order_store_contracts.cpp`, `tests/durable_order_store_fault_contracts.cpp`, `tests/durable_order_store_restart_contracts.cpp` |
| W6-O | `include/metrics.hpp`, `include/observability.hpp`, `src/runtime/observability.cpp`, `tests/observability_contracts.cpp`, `tests/phase9_observability_contracts.cpp` |

W6-D is the only SQLite implementation/schema owner and implements the non-restored local epoch ledger plus transactional SQLite token mirror. W6-O consumes preceding component interfaces and does not depend on W6-D implementation.

### Wave 7 — startup recovery integration

| Assignment | Exact files |
|---|---|
| W7-L | `src/runtime/startup_recovery.cpp`, `tests/startup_recovery_contracts.cpp` |

W7-L consumes W5-T's landed gateway and W6-D's landed store without reopening `include/reconciliation.hpp`.

### Wave 8 — serialized runtime integration and public caller cutover

| Assignment | Exact files |
|---|---|
| W8-I | `src/app/main.cpp`, `include/runtime.hpp`, `src/runtime/runtime.cpp`, `include/runtime_wiring.hpp`, `src/runtime/runtime_wiring.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, `include/engine.hpp`, `include/hyperliquid.hpp`, `include/hyperliquid_ws.hpp`, `include/order_gateway_adapter.hpp`, `tests/runtime_wiring_contracts.cpp`, `tests/runtime_security_contracts.cpp`, `tests/health_contracts.cpp`, `tests/startup_recovery_contracts.cpp`, `tests/production_contracts.cpp`, `tests/live_order_gate_contracts.cpp`, `tests/failure_shutdown_contracts.cpp` |

No T/D/R/S/L/O assignment runs against W8-I's files. `src/app/main.cpp` is one composition-root cutover.

### Wave 9 — obsolete paths and sole deployment assets

| Assignment | Exact files |
|---|---|
| W9-D | `include/request_deduplicator.hpp`, `src/protocol/request_deduplicator.cpp`, `include/client_order_registry.hpp`, `src/orders/client_order_registry.cpp`, `tests/request_deduplicator_contracts.cpp` |
| W9-S | `src/orders/order_gateway_adapter.cpp`, `src/protocol/client_outcome_serializer.cpp`, `tests/order_gateway_adapter_contracts.cpp`, `tests/client_response_contracts.cpp`, `tests/response_fidelity_contracts.cpp` |
| W9-P | `deploy/central-engine.service`, `deploy/central-engine.env.example`, `deploy/central-engine-proxy.service`, `deploy/envoy/central-engine.yaml`, `deploy/firewall/central-engine.rules`, `deploy/monitoring/central-engine-alerts.yml`, `deploy/monitoring/central-engine-dashboard.json` |

W9-D must not delete `tests/client_identity_contracts.cpp`. P is the sole `deploy/**` editor, including firewall and the separate non-restored epoch-ledger deployment path.

### Wave 10 — operations tooling, runbooks, and protected validation

| Assignment | Exact files |
|---|---|
| W10-O | `scripts/backup_durable_state.py`, `scripts/restore_durable_state.py`, `tests/backup_restore_test.py`, `scripts/testnet_smoke.py`, `scripts/testnet_soak.py`, `scripts/operations_chaos.py`, `.github/workflows/testnet-smoke.yml`, `.github/workflows/testnet-soak.yml`, `tests/testnet_smoke_test.py`, `tests/testnet_soak_test.py`, `tests/operations_chaos_test.py`, `.github/workflows/release-gates.yml`, `scripts/verify_reproducible_build.py`, `docs/runbooks/writer-lease.md`, `docs/runbooks/ambiguous-submission.md`, `docs/runbooks/durable-store-outage.md`, `docs/runbooks/audit-incident.md`, `docs/runbooks/secret-rotation.md`, `docs/runbooks/resource-pressure.md`, `docs/runbooks/crash-restart.md`, `docs/runbooks/backup-restore.md`, `docs/runbooks/deployment-rollback.md`, `docs/runbooks/mainnet-emergency-stop.md` |

W10-O consumes W9-P's frozen names and never edits deployment. Restore tooling excludes the local epoch ledger from application-DB backups/restores, invokes D's strict advance-and-fsync sequence before restored mutation, verifies the transactionally mirrored full token, and reconciles before promotion.

### Wave 11 — sole build integration and consolidated source acceptance

| Assignment | Exact files |
|---|---|
| W11-B | `CMakeLists.txt` |

No earlier wave edits `CMakeLists.txt`; each gives B an exact manifest. B does not alter source, test, config, workflow, documentation, or deployment files.

## Contract-change procedure

1. Request names the exact symbol/bound/state/schema/order invariant, safety defect, sole owner, all producers/consumers, affected gates, and files. Convenience is insufficient.
2. Defining owner proposes one replacement with wire/durable semantics, failure mapping, migration/rollback, and observable tests—not alternatives.
3. This file's steward and defining owner approve; D also approves durable/schema effects, I order-flow effects, and P deployment effects. Security/risk/readiness approve their domains.
4. Steward edits this file first. Chat decisions are not implementation contracts.
5. Public cutover is clean: defining header, every caller/test in the assigned serialized wave, then old symbol deletion. No typedef, overload, deprecated enum, dual serializer, or fallback flag.
6. Schema changes are additive and D-owned, with forward migration, fence predicates, interruption/compatibility/backup tests, and later separate destructive cleanup.
7. `main.cpp`/runtime/health, `deploy/**`, and `CMakeLists.txt` stay queued for I, P, and B. A contract change does not transfer ownership.
8. Orchestrator reruns invalidated gates. Changed binary checksum restarts required provenance/testnet evidence; old evidence is not reused.

On disagreement, consumers adapt internally to the frozen producer. If that violates an invariant, they stop and use this procedure; temporary aliases are prohibited.

## Compile/test acceptance

Core agents skip project-wide validation. The orchestrator performs these consolidated checks.

### Compile/static checks

- Clean pinned-toolchain Release build with SQLite; every source/test registered once.
- No persistence/risk/audit/recovery/projection/pipeline API accepts `ClientId` as identity.
- Exactly one definition each of `central::PrincipalId`, `hyperliquid::NormalizedOrderOutcome`, `PersistedOrderOutcome`, `DurableOutcomeSink`, `RequestKey`, `ClientOrderKey`, `FenceToken`, and `SubmissionToken`.
- No production `SubmitResult`, `SubmitCallback`, legacy `to_event`, `NormalizedOutcome`, obsolete durable status, in-memory registry, response decorator, raw-response retention, generic `upstream_error`, or synthetic sequence.
- Gateway cannot compile without current lifecycle/fence permits and durable `SubmissionToken`.
- Every durable mutation requires account and full fence; no stale-fence mutation overload.
- CMake has no deleted source and one SQLite linkage path.

### Focused suites

- **Transport:** hostname/CA/SNI/deadlines, mTLS/header/UID/auth precedence, identity/origin/header/message/session bounds, reload/revocation, legacy read-only.
- **Durability:** concurrent reserve/ownership, fingerprint conflict, tombstones, T1–T4 atomicity, fence rejection, SQLite PRAGMAs/account binding/WAL crash/failpoints, replay, restart submit count one, and restore-ledger crash boundaries proving strict epoch increase before restored mutation.
- **Risk:** decimals/overflow, policy limits/precedence/freshness/bands/reduce-only/batch/amend/concurrency, unknown retention, audit failure, kill switch, zero signer/gateway on rejection.
- **Response/state:** seven outcomes and all category/reason boundaries, exact quantity absence/zero, malformed/duplicate/late/stale/conflicting replies, callback races, commits, schema-v2 fidelity, projection, convergence.
- **Readiness/recovery:** lifecycle/reasons/generations/backoff, recovery pages/claims/checkpoint, accepted/indeterminate block, no-replay, freshness, lease conflict, crash matrix, drain.
- **Operations:** lease/quarantine/epoch, audit atomicity/hash/redaction, secrets/rotation, histogram labels, queue/capacity, alerts, backup/PITR/epoch/uniqueness, deployment/rollback, artifact signatures.

### End-to-end proofs

1. Instrumented trace exactly observes authenticate -> parse -> T1 reserve -> T2 risk/audit -> permits -> sign -> T3 arm -> one submit -> normalize -> T4 outcome/audit/risk/order -> projection -> persisted response.
2. Every pre-submit rejection has zero writes. Every post-write ambiguity has at most one write, no resend, no unpersisted definitive response, and retained risk.
3. Principal A's fake exchange accepts; client disconnects; process crashes before T4; same SQLite reopens under new fence; reconciliation finds the owned order; new connection replays same key. Accepted response is returned and total placement count is exactly one.
4. Two writers yield one ready holder; loser cannot sign/enqueue/mutate/reach private egress.
5. Each config/signer/auth/secret/store/audit/lease/upstream/risk/recovery/reconciliation/projection/freshness/kill fault makes readiness 503 before another sign/write.
6. SIGTERM closes gate/readiness first, durably classifies work, closes upstream, releases lease/lock last among write resources, stops health last, and never fabricates success.
7. Restore an older application database while preserving the separate local ledger. With egress denied and the writer lock held, crash before and after ledger persistence/fsync and SQLite token mirroring. No restored mutation occurs until the ledger epoch is strictly greater than both prior ledger and restored SQLite epochs; restart resumes safely, the full token mirror matches, reconciliation completes, and no old epoch is reused.

For the exact checksum, Release, ASan/UBSan, TSan, reproducibility, signed provenance, protected bounded smoke, 2-hour and 72-hour soak, chaos/crash/partition/rotation/restore drills, deployment/rollback rehearsal, capacity, audit, reconciliation, alert, and RPO/RTO evidence from plan 06 must pass. Mainnet promotion is serial/manual. Missing, stale, unsigned, differently checksummed/configured/risk-versioned evidence is no-go.

## Resolved decisions summary

- Identity is authenticated `PrincipalId`; shared identifiers use the strict 128-byte bound.
- SQLite is the initial store; no in-memory or second-store outcome/risk fallback.
- `FenceToken {fence_epoch, fence_counter}` is account-scoped and checked transactionally; the current full token is mirrored in SQLite, while a separate D-owned monotonic epoch ledger is excluded from application-DB restores and advanced/fsynced before restored mutation.
- `NormalizedOrderOutcome` is the only outcome type; ambiguity is `indeterminate`, never success or retry permission.
- Durable `uncertain`, canonical `indeterminate`, and risk `submission_unknown` are distinct.
- Risk follows reserve and precedes nonce/sign; signing precedes durable arm; submit follows arm and all permits.
- State, risk, audit, response, and replay derive from the same committed outcome.
- Initial reconciliation resolves startup accepted/indeterminate work before readiness; unresolved work blocks the account writer.
- `src/app/main.cpp`, serializer, account-state feed, schema/store, `deploy/**` including firewall, and `CMakeLists.txt` each have the sole owners and serialized handoffs in the wave table.
- Amend/batch stay disabled until their full end-to-end contracts pass.
- Multiple writers, blind retry, raw-response persistence, floating-point response/risk state, schema downgrade, and legacy fallback are prohibited.
