# Production-readiness master execution roadmap

This is the dispatch document for future implementation agents. It orders the workstreams, fixes file ownership, and defines the gate that must be green before another wave starts. It does not replace the detailed behavior in the linked plans.

## Authoritative plans

1. [Server-side pre-trade risk controls](01-risk-controls.md)
2. [Stable identity, durable idempotency, and uncertain-outcome recovery](02-identity-durability.md)
3. [Transport and authentication hardening](03-transport-security.md)
4. [Startup readiness and recovery](04-startup-readiness-recovery.md)
5. [Typed response and state integration](05-response-state-integration.md)
6. [Operations and production validation](06-operations-validation.md)
7. [Shared contracts and implementation ownership](07-shared-contracts-and-ownership.md)

Plan 07 wins when plans 01–06 differ on names, bounds, state names, include direction, or ownership. A conflict not resolved there stops the wave; an agent must not invent a third contract.

## Production blockers and frozen defaults

Production private actions remain disabled until all blockers below are closed:

- Authentication produces one immutable bounded `central::PrincipalId` before application JSON parsing. A connection ID is transport-local only.
- Durable keys are exactly `(principal_id, request_id)` and `(principal_id, client_order_id)`. Shared request, client-order, and exchange-order identifiers have the strict 128-byte bounds from plan 07.
- SQLite is the initial account-bound durable store. `<db>.writer.lock`, one replica/volume attachment, an account-scoped transactionally checked `FenceToken { fence_epoch, fence_counter }`, a TTL lease, and promoted-writer private egress enforce one active writer. A D-owned local durable monotonic epoch ledger is stored outside the application database and excluded from application-database restores. Before a restored database can mutate, the ledger is advanced to an epoch greater than both its current value and the restored database epoch and fsynced; the full current token is then mirrored transactionally in SQLite. These controls do not authorize distributed failover.
- Request/order identity, risk disposition, audit, arm barrier, normalized outcome, replay, recovery, and reconciliation survive disconnect and restart. No in-memory fallback or identity TTL reuse exists.
- `hyperliquid::NormalizedOrderOutcome` is the only outcome model. The seven states are `accepted`, `open`, `partially_filled`, `filled`, `canceled`, `rejected`, and `indeterminate`.
- The canonical flow is `authenticate → parse → T1 durable reserve → T2 risk/audit → permits → sign → T3 arm → submit once → normalize → T4 durable commit → project → respond`.
- Exact fail-closed server risk runs after reserve and before nonce/signing. Unknown exposure is retained. The kill switch starts engaged and cancels remain available.
- Upstream HTTPS/WebSocket verify chain, hostname, and SNI. Public ingress is reviewed mTLS proxy ingress to a UID-checked Unix socket; the engine is not publicly reachable over plaintext TCP.
- Readiness requires one consistent generation of valid configuration, auth material, signer/account, SQLite/store/audit, writer lock/lease/fence/egress, upstream, recovery, initial reconciliation, fresh projection, full risk state, disengaged kill switch, and non-expiring secrets.
- Ambiguity is `indeterminate`, never success or permission to resend. A crash at or after `submit_armed` never automatically resubmits.
- Amend and batch live capability remains disabled until signing, partial/per-item normalization, durability, risk, and reconciliation are complete end to end.
- Build/sanitizer/reproducibility evidence, protected testnet smoke/soak/chaos, restore, rotation, deployment/rollback rehearsal, bounded mainnet canary, and signed go/no-go evidence remain mandatory after source integration.

## Orchestration rules

1. Every agent reads plan 07 and its workstream plan before editing.
2. Agents edit only their exact owned files. An unexpected required file is reported to the orchestrator and queued for its named owner.
3. No core agent edits `src/app/main.cpp`, cross-workstream runtime/public cutover files, `deploy/**`, or `CMakeLists.txt`. Owners I, P, and B serialize those areas in Waves 8, 9, and 11.
4. Core agents skip formatters, project-wide builds, tests, linters, and workflows. The orchestrator validates after each merged wave and runs the consolidated CMake matrix once B registers settled files.
5. Each wave starts from the preceding green checkpoint. Preserve unrelated uncommitted work; never overwrite it or use destructive Git operations.
6. Conservative failures are required: no stale-state exception, blind retry, unknown-success fallback, audit bypass, schema downgrade, public plaintext production bind, forced leadership, response fork, floating-point response/risk state, or legacy fallback.
7. `src/app/main.cpp` is one composition-root cutover. `CMakeLists.txt` has one final owner. Deployment assets have one final owner.
8. Source integration and deployment validation are separate. A green build never authorizes a live write.

## Gate model

A gate is green only when all assignments in its wave have:

- changed only owned files;
- met their listed observable acceptance conditions;
- supplied an add/delete manifest to B;
- supplied focused test names and fixtures for later consolidated execution;
- received defining-owner review for every consumed shared interface; and
- left no unresolved merge conflict, placeholder, disabled assertion, compatibility alias, or alternate contract.

Before Wave 11, the orchestrator runs any already-registered focused target affected by the wave and performs interface/ownership review; new targets are not added ad hoc. Wave 11 is the first and only CMake registration change and runs the complete compile/test matrix. A red condition stops dispatch of the next wave.

## Wave 0 — shared-contract freeze

### W0-Orchestrator — serialized

- **Own:** no repository files.
- **Read:** all seven plans.
- **Produce outside the source tree:** clean base revision, agent/worktree roster, ownership manifest, and existing-uncommitted-file owner map.
- **Non-goals:** implementation or choosing alternative names.
- **Gate G0:** plan 07 is accepted; every agent acknowledges the frozen types, strict bounds, transaction states, three permit names, single-writer/restore-fence topology, wave owners, and disabled amend/batch capability.

## Wave 1 — identity and independent foundations

Dispatch W1-T, W1-R, W1-L, and W1-O in parallel from G0. Every contract they consume exists at G0 and their exact files do not overlap.

### W1-T — transport identity and authenticated engine context

- **Own:** `include/authenticated_connection.hpp`, `include/client_auth.hpp`, `src/app/client_auth.cpp`, `include/engine.hpp`, `tests/client_auth_contracts.cpp`, `tests/identity_binding_contracts.cpp`, `tests/engine_async_contracts.cpp`.
- **Depends on:** G0.
- **Implement:** strict non-alias `PrincipalId`; immutable `AuthenticatedConnection`; proxy-UID/bearer authentication and atomic reload; authenticated attach; principal-aware private handler and admission.
- **Non-goals:** listener wiring, `src/app/main.cpp`, durable keys, durable registry migration, global-token live authority, or connection-ID ownership overloads.
- **Acceptance:** invalid/ambiguous principals and forwarders fail before attach; reconnect changes `ClientId` without changing principal ownership; an auth message cannot replace identity; no secret reaches output.

### W1-R — exact risk arithmetic and policy

- **Own:** `include/risk_decimal.hpp`, `src/risk/risk_decimal.cpp`, `include/risk_config.hpp`, `src/risk/risk_config.cpp`, `tests/risk_decimal_contracts.cpp`, `tests/risk_config_contracts.cpp`.
- **Depends on:** G0.
- **Implement:** checked Decimal18/256-bit notional arithmetic, static controls, immutable policy epochs, exact schema/permission/account validation, default-deny assets, startup-killed full-policy requirements.
- **Non-goals:** feed state, durable adapter, signing, runtime wiring, floating-point conversion, or CMake.
- **Acceptance:** equality boundaries pass and one exact unit above fails; invalid precision/overflow never rounds or wraps; invalid policy never publishes.

### W1-L — lifecycle core

- **Own:** `include/startup_lifecycle.hpp`, `src/runtime/startup_lifecycle.cpp`, `tests/startup_lifecycle_contracts.cpp`.
- **Depends on:** G0.
- **Implement:** guarded lifecycle graph, stable readiness reasons, immutable snapshots, generations, `LifecycleWritePermit`, injected retry/freshness scheduling, and drain deadlines.
- **Non-goals:** concrete health HTTP, store/gateway/listener, recovery coordinator, `src/app/main.cpp`, or deployment.
- **Acceptance:** all graph transitions are deterministic; stale generations/permits fail; dependency loss revokes readiness first; draining/stopped are terminal.

### W1-O — secret provider

- **Own:** `include/secret_provider.hpp`, `src/runtime/secret_provider.cpp`, `tests/secret_provider_contracts.cpp`.
- **Depends on:** G0.
- **Implement:** versioned secret references, workload-identity provider boundary, non-copyable locked/zeroized material, signer-address validation, expiry and refresh state.
- **Non-goals:** local-file production fallback, environment secret values, hot signer rotation, runtime startup, or deployment credentials.
- **Acceptance:** missing/denied/expired secrets and signer mismatch fail closed; buffers zeroize on every path; public output contains no secret/reference payload.

### Gate G1 — identity/foundation green

- `PrincipalId` is the sole authenticated identity and engine private handlers carry it immutably.
- Risk arithmetic/config, lifecycle, and secret focused contracts are implementation-complete with deterministic fixtures.
- No W1 file introduces a durable `ClientId`, alternate permit, outcome type, or CMake edit.

## Wave 2 — canonical outcome and sole serializer

Dispatch only W2-S from G1. The outcome contract must be green before the D-owned durable interface names it.

### W2-S — canonical outcome, adapter, and serializer

- **Own:** `include/hyperliquid.hpp`, `include/order_gateway_adapter.hpp`, `src/orders/order_gateway_adapter.cpp`, `include/client_outcome_serializer.hpp`, `src/protocol/client_outcome_serializer.cpp`, `tests/order_gateway_adapter_contracts.cpp`, `tests/client_response_contracts.cpp`, `tests/response_fidelity_contracts.cpp`.
- **Depends on:** G1 and W1-T identity types.
- **Implement:** sole seven-state `hyperliquid::NormalizedOrderOutcome`; exact optional decimal quantities; source/category/reason/phase; explicit normalization table; sole `PersistedOrderOutcome` serializer and schema-v2 compatibility fields.
- **Non-goals:** WebSocket parsing, SQLite, projection, runtime callbacks, batch outcomes, raw-body retention, or deleting legacy callers early.
- **Acceptance:** bare `ok` is accepted rather than open/canceled; status matching is exact; absence is not zero; ambiguity is `indeterminate`; serializer is bounded/redacted and no generic `upstream_error` is introduced.

### Gate G2 — outcome green

- Exactly one public outcome model exists.
- `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp` are the only serializer declaration/implementation.
- Legacy `SubmitResult` remains only until W8-I migrates every caller; no new consumer may use it.

## Wave 3 — D-owned durable contract-only checkpoint

Dispatch only W3-D from G2. This checkpoint deliberately lands no SQLite implementation or schema. It must be green before account lease, risk, reconciliation, projection, audit, or store consumers start.

### W3-D — durable keys, statuses, fencing, and submission contract

- **Own:** `include/durable_order_store.hpp`, `tests/client_identity_contracts.cpp`.
- **Depends on:** G2, W1-T, and W2-S.
- **Implement:** exact `RequestKey`/`ClientOrderKey` shapes and 1–128-byte SQL-compatible identifier bounds; frozen durable statuses; `FenceToken`; non-copyable `SubmissionToken`; recovery records, durable transaction interfaces, and outcome sink contracts. Define the D-owned local monotonic epoch-ledger contract and the transactionally mirrored SQLite token contract without implementing SQLite.
- **Surgical migration:** in `tests/client_identity_contracts.cpp`, replace only obsolete in-memory registry TTL/release cases with principal-bound durable identity contract cases. Preserve all authentication, reconnect, anti-takeover, and other identity tests; do not delete or wholesale rewrite the file.
- **Non-goals:** `src/persistence/**`, SQLite schema, lease implementation, runtime wiring, old-path deletion, or CMake.
- **Acceptance:** every downstream consumer can include the one D-owned interface without inventing keys, statuses, tokens, or store DTOs; forbidden durable state aliases do not exist; the identity registry cases now assert permanent principal-bound ownership while all non-registry identity coverage remains.

### Gate G3 — durable interface green

- D's header is the sole definition of durable keys, `FenceToken`, statuses, `SubmissionToken`, recovery records, and transaction/store interfaces.
- Account-lease and all R/L/S/O durable consumers remain undispatched until this gate.
- The epoch-ledger contract requires restore-safe strict monotonicity and excludes the ledger from application-database restore sets.

## Wave 4 — first durable-interface consumers

Dispatch W4-R, W4-L, W4-S, and W4-O in parallel from G3. Each consumes the already-green D contract; none edits D files or consumes a same-wave producer.

### W4-R — stateful risk evaluator contract

- **Own:** `include/risk.hpp`, `src/risk/risk.cpp`, `tests/risk_contracts.cpp`.
- **Depends on:** G3, W1-R, and W2-S.
- **Implement:** pure evaluator, fixed precedence, price bands, reduce-only, principal/account/global budgets, amend/batch evaluation, kill switch, durable reservation/audit adapter requirements, and conservative `submission_unknown` exposure.
- **Non-goals:** account-feed parsing, exact snapshot adapter, live amend/batch enablement, signing, runtime response, or floating-point authoritative state.
- **Acceptance:** every rejection causes zero nonce/signer/gateway calls; equality, precedence, staleness, unknown retention, and cancel-while-killed semantics are explicit and deterministic.

### W4-L — exact account feed, reconciliation, and truthful health contracts

- **Own:** `include/account_state.hpp`, `src/orders/account_state.cpp`, `include/reconciliation.hpp`, `src/orders/reconciliation.cpp`, `tests/reconciliation_contracts.cpp`, `tests/reconnect_reconciliation_contracts.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, `tests/health_contracts.cpp`.
- **Depends on:** G3, W1-L, and W2-S.
- **Implement:** exact non-floating account-state values with freshness/revision; detached authoritative snapshot preparation; durable recovery classification/checkpoint inputs; incomplete-evidence uncertainty; lifecycle snapshot health; same-snapshot status/body; stable reasons and drain visibility.
- **Non-goals:** store implementation/transactions, gateway internals, `src/app/main.cpp`, deployment polling, or snapshot absence as terminal proof.
- **Acceptance:** accepted/indeterminate startup work blocks readiness; incomplete evidence never replays; `/ready` is 200 only for guard-valid serving; degraded/draining are live but non-ready; account values never pass through binary floating point.

### W4-S — committed order projection

- **Own:** `include/order_state.hpp`, `src/orders/order_state.cpp`, `tests/order_state_contracts.cpp`.
- **Depends on:** G3 and W2-S.
- **Implement:** accepted/indeterminate states, exact quantities, durable-sequence idempotence, allowed strengthening lattice, stale/divergent/conflicting-terminal behavior.
- **Non-goals:** account-state feed, gateway callbacks, raw responses, durable commit, reconciliation query orchestration, or direct application events.
- **Acceptance:** only committed outcomes project; quantities never regress; identical duplicates are idempotent; terminal conflicts preserve the first state and close readiness.

### W4-O — account lease contract

- **Own:** `include/account_lease.hpp`, `src/runtime/account_lease.cpp`, `tests/account_lease_contracts.cpp`.
- **Depends on:** G3 and W1-L/O.
- **Implement:** TTL acquire/renew/release/inspect, quarantine, one-use `FencedSubmissionPermit`, stale-token semantics, and remaining-lifetime validation.
- **Non-goals:** audit types, `FenceToken` ownership, distributed failover, a second token, schema editing, raw payloads, or runtime wiring.
- **Acceptance:** concurrent lease acquisition has one winner; wrong/expired/stale holders fail; a permit is account/reservation/fence-bound and one-use.

### Gate G4 — first consumer contracts green

- R/L/S/O consume the exact G3 interface and define no aliases, local durable states, or substitute tokens.
- L's exact account-state feed contract exists before the R snapshot adapter starts.
- Operations owns lease and `FencedSubmissionPermit`; D continues to own `FenceToken`, durable state, and `SubmissionToken`.
- R's closed `RiskCode` contract exists before typed audit starts.

## Wave 5 — second consumers: risk adapter, gateway, and audit

Dispatch W5-R, W5-T, and W5-O in parallel from G4. Each complete producer contract exists at G4 and their exact files do not overlap.

### W5-R — exact risk snapshot adapter

- **Own:** `include/risk_state.hpp`, `src/risk/risk_state.cpp`, `tests/risk_state_contracts.cpp`, `tests/risk_concurrency_contracts.cpp`.
- **Depends on:** G4, W4-R, and W4-L's exact account-state contract.
- **Implement:** coherent exact revisioned snapshots over the landed account/market feed and durable-ledger interfaces, compare-and-reserve concurrency, freshness, and conservative unknown exposure.
- **Non-goals:** editing `include/account_state.hpp`, store/schema, runtime wiring, duplicate feeds, or floating-point authoritative state.
- **Acceptance:** staleness/concurrency/unknown-retention contracts pass; no long-double conversion path exists; one fresh reevaluation is the maximum after a state conflict.

### W5-T — consolidated WebSocket gateway interface and implementation

- **Own:** `include/hyperliquid_ws.hpp`, `src/exchange/hyperliquid_ws.cpp`, `tests/exchange_response_contracts.cpp`, `tests/exchange_gateway_contracts.cpp`, `tests/websocket_lifecycle_contracts.cpp`, `tests/websocket_reconnect_contracts.cpp`, `tests/hyperliquid_http_tls_contracts.cpp`.
- **Depends on:** G4, W1-L/T, W2-S, W3-D, W4-L, and W4-O.
- **Implement:** upstream CA/hostname/SNI; DNS/TCP/TLS/WebSocket deadlines and read cap; bounded typed parser; immutable `SubmissionContext`; phase tracking; contextual tombstones; one-shot callback claiming; lifecycle generations; enqueue API requiring `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`; fail-closed no-replay reconnect.
- **Non-goals:** durable commit, projection, client JSON, startup-recovery integration, runtime retry, substring matching, `src/app/main.cpp`, or weakening HTTP TLS.
- **Acceptance:** wrong-host/untrusted/stalled handshakes fail before application bytes; matched outcomes callback once; pre-write failures reject and post-write failures become `indeterminate`; malformed/duplicate/late/unknown rules hold; missing reconnect evidence never requeues.

### W5-O — typed audit contract

- **Own:** `include/audit.hpp`, `src/runtime/audit.cpp`, `tests/audit_contracts.cpp`.
- **Depends on:** G4, W2-S, W3-D, and W4-R's closed risk contract.
- **Implement:** closed typed audit records/hooks, bounded detail allowlist/denylist, hash chain/root, transactional participant contract, and redacted correlation.
- **Non-goals:** lease files, schema editing, raw payloads, general logs as audit durability, telemetry, or runtime wiring.
- **Acceptance:** risk/outcome/durable codes are typed without string forks; state/audit atomicity is representable; modification/deletion/reorder and forbidden material are detected.

### Gate G5 — all consumer contracts and gateway green

- Gateway enqueue cannot compile without all three proofs.
- The gateway interface is frozen before L starts startup-recovery integration.
- R's exact adapter and O's typed audit contract consume only preceding-gate producers.
- D's SQLite implementation remains undispatched until the risk, reconciliation, projection, lease, and audit contracts it implements are green.

## Wave 6 — SQLite implementation and bounded telemetry

Dispatch W6-D and W6-O in parallel from G5. Both consume only green contracts; telemetry targets interfaces and does not depend on the same-wave SQLite implementation.

### W6-D — SQLite store, schema, and restore-safe fencing implementation

- **Own:** `src/persistence/sqlite_order_store.cpp`, `src/persistence/sqlite_schema.cpp`, `tests/durable_order_store_contracts.cpp`, `tests/sqlite_order_store_contracts.cpp`, `tests/durable_order_store_fault_contracts.cpp`, `tests/durable_order_store_restart_contracts.cpp`.
- **Depends on:** G5 and the frozen W3-D/W4/W5 contracts.
- **Implement:** SQLite account binding/PRAGMAs/WAL/writer lock; additive schema; T1 reserve, T2 risk/audit participant, T3 arm, T4 outcome/order/risk/audit/response; permanent tombstones; recovery pages/claims/checkpoints; fault hooks and health. Implement the local durable monotonic epoch ledger outside the application database and its full-token transactional mirror in SQLite.
- **Restore fencing:** the application database backup/restore set excludes the ledger. Under the writer lock with private egress denied, opening a restored database advances the ledger to an epoch strictly greater than both the ledger's current epoch and the restored SQLite epoch, atomically persists and fsyncs it, and only then permits any restored-database mutation. The current `FenceToken` is then stored transactionally in SQLite. A crash at any boundary remains no-write until the sequence safely resumes.
- **Non-goals:** distributed writers, network-filesystem assumptions, in-memory fallback, raw/signed material, automatic uncertain resend, destructive migration, or CMake.
- **Acceptance:** every transaction/failpoint is all-or-none; stale fences mutate zero rows; an application-DB restore cannot roll back or reuse a ledger epoch; second writer cannot become ready; crash/reconnect scripted submission count is exactly one; DB/WAL fixtures contain no forbidden material.

### W6-O — bounded production telemetry

- **Own:** `include/metrics.hpp`, `include/observability.hpp`, `src/runtime/observability.cpp`, `tests/observability_contracts.cpp`, `tests/phase9_observability_contracts.cpp`.
- **Depends on:** G5 and the W1–W5 component contracts.
- **Implement:** cumulative counters/gauges/fixed histograms for outcome, risk, lease, audit, store, secret, readiness, projection, backup, and reconciliation; closed bounded labels and scrape output.
- **Non-goals:** process memory as durable SLO history, reset-based SLOs, durable IDs as labels, alert rules, deployment, or runtime composition.
- **Acceptance:** histogram buckets are correct, counters monotonic, label cardinality closed, and no secret/raw/durable identity appears.

### Gate G6 — implementation green

- SQLite/schema implements the complete preceding risk/audit/recovery/projection/lease contracts.
- Restoring the application database cannot restore, decrement, or reuse the local durable epoch.
- Store fault/restart and telemetry contracts have deterministic focused coverage.

## Wave 7 — startup recovery integration

Dispatch only W7-L from G6. T's gateway and D's SQLite implementation are green before recovery integration starts.

### W7-L — startup recovery coordinator and harness

- **Own:** `src/runtime/startup_recovery.cpp`, `tests/startup_recovery_contracts.cpp`.
- **Depends on:** G6, W1-L, W2-S, W3-D, W4-L/S, W5-T, and W6-D.
- **Implement:** ordered recovery pages/claims, authoritative bundle classification, atomic checkpoint coordination, uncertainty ownership, fresh-generation write gate, restart/crash harness, and ordered drain through the frozen gateway/reconciliation interfaces.
- **Non-goals:** changing `include/reconciliation.hpp`, process argument parsing, `src/app/main.cpp`, schema, gateway internals, or submission without all proofs.
- **Acceptance:** zero sign/submit before initial checkpoint; post-arm crash never replays; unresolved work blocks readiness; dependency loss revokes permits first; drain closes upstream before lease/lock and stops health last.

### Gate G7 — component green

- Recovery consumes the frozen W5-T gateway and W6-D store rather than same-wave drafts.
- Store, risk, projection, reconciliation, readiness, recovery, and telemetry contracts have deterministic focused coverage.
- All owners provide B exact source/test manifests; runtime composition and CMake registration remain undispatched.

## Wave 8 — serialized runtime integration and public caller cutover

No parallel production-code assignment exists in this wave.

### W8-I — sole runtime integration owner

- **Own:** `src/app/main.cpp`, `include/runtime.hpp`, `src/runtime/runtime.cpp`, `include/runtime_wiring.hpp`, `src/runtime/runtime_wiring.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, `include/engine.hpp`, `include/hyperliquid.hpp`, `include/hyperliquid_ws.hpp`, `include/order_gateway_adapter.hpp`, `tests/runtime_wiring_contracts.cpp`, `tests/runtime_security_contracts.cpp`, `tests/health_contracts.cpp`, `tests/startup_recovery_contracts.cpp`, `tests/production_contracts.cpp`, `tests/live_order_gate_contracts.cpp`, `tests/failure_shutdown_contracts.cpp`.
- **Depends on:** G7; every defining interface is frozen.
- **Integrate startup:** secrets → signer identity → SQLite/store → writer lock/lease/fence → upstream → recovery/reconciliation → risk readiness → listener/ready.
- **Integrate requests:** authenticate → parse/fingerprint → T1 reserve → T2 risk/audit → lifecycle/fenced permits → nonce/sign → T3 arm/token → permit revalidation → one submit → normalize → T4 outcome/order/risk/audit/response → projection → exact persisted response.
- **Required cutover:** upgrade authentication; UID-checked Unix listener; principal propagation; kill/readiness/fence enforcement; cancel while killed; dry-run through reserve/risk/normalize/commit/project/serialize; byte-identical durable replay; ordered drain; migration of every public caller; deletion of legacy public declarations.
- **Non-goals:** policy logic in `src/app/main.cpp`, alternate serializer/store/outcome, public plaintext production fallback, live amend/batch, deployment, CMake, or partial compatibility paths.
- **Acceptance:** instrumented trace matches the full canonical order; every pre-submit rejection has zero nonce/signer/enqueue/write; every accepted path has exactly one submission; commit/project precede response; every dependency fault closes readiness before another sign/write; restart replay remains principal-bound and byte-identical.

### Gate G8 — integrated-source green

- One composition root and one public caller path remain.
- All T1–T4 invariants and call counts are visible in the integration harness.
- Readiness reflects every configuration/auth/signer/store/audit/lock/lease/upstream/recovery/reconciliation/projection/risk/kill/secret guard.
- No amend/batch live capability or old active writer path is reachable.

## Wave 9 — obsolete paths and sole deployment assets

Dispatch W9-D, W9-S, and W9-P in parallel from G8. Their files are disjoint; P is the only deployment editor.

### W9-D — obsolete identity-path deletion

- **Own:** `include/request_deduplicator.hpp`, `src/protocol/request_deduplicator.cpp`, `include/client_order_registry.hpp`, `src/orders/client_order_registry.cpp`, `tests/request_deduplicator_contracts.cpp`.
- **Depends on:** W8-I migrated all callers and W3-D migrated the registry cases in `tests/client_identity_contracts.cpp`.
- **Delete:** exactly the owned obsolete files.
- **Non-goals:** `tests/client_identity_contracts.cpp`, CMake, durable tombstones, compatibility wrappers, or changes to the new store.
- **Acceptance:** identity coverage remains in `tests/client_identity_contracts.cpp`; no production caller uses TTL/release semantics, numeric ownership, or an in-memory fallback.

### W9-S — legacy response-path deletion

- **Own:** `src/orders/order_gateway_adapter.cpp`, `src/protocol/client_outcome_serializer.cpp`, `tests/order_gateway_adapter_contracts.cpp`, `tests/client_response_contracts.cpp`, `tests/response_fidelity_contracts.cpp`.
- **Depends on:** W8-I public caller cutover.
- **Delete:** legacy adapter aliases/`to_event`, raw-response retention, substring status helpers, direct-event/response helper remnants, and tests asserting them.
- **Non-goals:** shared public headers already cut over by I, runtime integration, gateway, CMake, or serializer forks.
- **Acceptance:** no live `SubmitResult` path, generic `upstream_error`, direct success-to-open, synthetic sequence, raw body, or manual error decoration remains.

### W9-P — sole deployment owner

- **Own:** `deploy/central-engine.service`, `deploy/central-engine.env.example`, `deploy/central-engine-proxy.service`, `deploy/envoy/central-engine.yaml`, `deploy/firewall/central-engine.rules`, `deploy/monitoring/central-engine-alerts.yml`, `deploy/monitoring/central-engine-dashboard.json`.
- **Depends on:** G8 runtime/health configuration.
- **Implement:** stable deployment/service/asset names; mTLS/SAN/header stripping/limits; UID-protected Unix socket; systemd credentials/workload identity; persistent SQLite volume plus separate non-restored epoch-ledger path; one replica; sandbox/egress; readiness routing; 45-second stop timeout and pre-stop drain; resources; alerts/dashboard.
- **Non-goals:** embedded secrets, public engine TCP fallback, active/active, forced lease takeover, runtime source, operational validation, or deployment execution.
- **Acceptance:** only proxy 443 is public; engine Unix ingress rejects wrong UID; firewall rules grant private egress only to the promoted writer; application-DB backup/restore excludes the epoch ledger; readiness controls routing; drain grace is below stop timeout; secret values are absent.

### Gate G9 — deployment/source-cleanup green

- Obsolete identity/response paths are absent without a compatibility fallback.
- P's exact deployment names and assets, including the firewall and non-restored ledger path, are frozen before O validation starts.
- No public engine port or second-writer route exists.

## Wave 10 — operations tooling, runbooks, and protected validation

Dispatch only W10-O from G9. O validates and documents the already-landed P names/assets; it does not create or rename deployment files.

### W10-O — operations and release validation owner

- **Own:** `scripts/backup_durable_state.py`, `scripts/restore_durable_state.py`, `tests/backup_restore_test.py`, `scripts/testnet_smoke.py`, `scripts/testnet_soak.py`, `scripts/operations_chaos.py`, `.github/workflows/testnet-smoke.yml`, `.github/workflows/testnet-soak.yml`, `tests/testnet_smoke_test.py`, `tests/testnet_soak_test.py`, `tests/operations_chaos_test.py`, `.github/workflows/release-gates.yml`, `scripts/verify_reproducible_build.py`, `docs/runbooks/writer-lease.md`, `docs/runbooks/ambiguous-submission.md`, `docs/runbooks/durable-store-outage.md`, `docs/runbooks/audit-incident.md`, `docs/runbooks/secret-rotation.md`, `docs/runbooks/resource-pressure.md`, `docs/runbooks/crash-restart.md`, `docs/runbooks/backup-restore.md`, `docs/runbooks/deployment-rollback.md`, `docs/runbooks/mainnet-emergency-stop.md`.
- **Depends on:** G9, W6-D/O, and the exact W9-P deployment assets.
- **Implement:** encrypted backup/PITR orchestration; isolated restore/epoch/uniqueness/reconciliation guard; protected testnet caps and cleanup proof; chaos hooks; artifact schemas; retained Release/ASan/UBSan/TSan/reproducibility gates; alert/fault procedures keyed to P's stable service, firewall, health, and monitoring names.
- **Restore requirement:** never copy, replace, truncate, or derive the local epoch ledger from an application-database backup. Restore runs with egress denied under the writer lock, invokes the D-owned strict advance-and-fsync sequence before any restored-database mutation, verifies the full token mirror in SQLite, and requires reconciliation before promotion.
- **Non-goals:** changing `deploy/**`, executing a live stage, mainnet automation, write-capable restore, weakening smoke caps, source integration, CMake, bypass commands, or forced lease deletion.
- **Acceptance:** a restore cannot promote without a strictly newer fsynced ledger epoch, matching SQLite token, and reconciliation; mainnet/unknown endpoints are rejected; caps/global stop/cleanup proof are mandatory; every P0/P1 alert and fault drill has a reviewed procedure; failures still emit redacted immutable evidence.

### Gate G10 — operational package green

- O's tooling/runbooks consume the exact P-owned deployment names and assets without aliases or duplicate files.
- Restore, promotion, firewall, alert, backup, and rollback procedures preserve fencing and never restore the ledger from the application database.
- Every final add/delete manifest is frozen for B.

## Wave 11 — sole build integration and consolidated source acceptance

### W11-B — sole `CMakeLists.txt` owner

- **Own:** `CMakeLists.txt`.
- **Depends on:** G10 and settled manifests from T/D/R/S/L/O/I/P.
- **Implement:** link SQLite once; register every settled source/test exactly once; remove obsolete entries; do not edit source, tests, config, workflows, docs, or deployment to repair failures.
- **Non-goals:** source fixes, skipped tests, unrelated CMake restyling, planned-but-absent files, or duplicate compatibility targets.
- **Failure routing:** return each compile/test failure to its defining owner; after correction, rerun the invalidated gate and the complete matrix.

### Verification commands

Use the pinned GCC 16+ C++26 reflection toolchain. The orchestrator, not core agents, runs:

```bash
cmake -S . -B build/debug \
  -DCMAKE_BUILD_TYPE=Debug \
  -DBUILD_TESTING=ON
cmake --build build/debug --parallel
ctest --test-dir build/debug --output-on-failure

cmake -S . -B build/release \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON
cmake --build build/release --parallel
ctest --test-dir build/release --output-on-failure

cmake -S . -B build/asan-ubsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTING=ON \
  -DENABLE_SANITIZERS=ON
cmake --build build/asan-ubsan --parallel
ctest --test-dir build/asan-ubsan --output-on-failure

cmake -S . -B build/tsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTING=ON \
  -DENABLE_THREAD_SANITIZER=ON
cmake --build build/tsan --parallel
ctest --test-dir build/tsan --output-on-failure

SOURCE_DATE_EPOCH=<release-epoch> \
  python3 scripts/verify_reproducible_build.py \
    --source . \
    --artifact-dir build/repro-artifacts
```

After the complete suite, launch the Release `central-engine` with a production-shaped no-write temporary configuration. Observe ordered startup, `/live`, `/ready`, dependency loss, and SIGTERM drain. For the crash proof, reuse one temporary SQLite database while preserving the separate epoch ledger across process instances and assert total scripted upstream placement count is exactly one.

### Gate G11-SOURCE — source-complete

- Fresh Debug and Release builds and complete CTest pass.
- ASan/UBSan and TSan suites pass.
- Reproducible builds are byte-identical.
- Static ownership checks find one definition for every shared type and no forbidden legacy symbol/path.
- End-to-end trace, crash/restart, restore-ledger, two-writer, dependency-fault, and drain proofs from plan 07 pass.
- The exact binary checksum and signed provenance are fixed. This gate authorizes deployment qualification only, never live writes.

## Correction, respawn, and commit policy

1. A red gate stops later dispatch. Nothing partial is called green.
2. Return the smallest failing command and complete output to the original file owner. The correction touches only that owner's files.
3. A shared-interface defect goes to its defining owner; consumers rebase. They do not add aliases, parallel DTOs, overloads, or local state mappings.
4. Failures in `src/app/main.cpp`/shared public cutover, schema, `deploy/**`, or `CMakeLists.txt` go only to I, D, P, or B respectively.
5. If an agent stalls, disappears, or edits out of scope, discard only its candidate worktree/commit and respawn the identical assignment from the last green checkpoint. Preserve accepted peer work, existing uncommitted work, and failure artifacts.
6. After two failed corrections for one invariant, stop automatic retries and run the plan-07 contract-change procedure. Never weaken an invariant, skip a test, add a fallback, or rerun flaky timing until green; replace nondeterminism with injected clocks/schedulers/local TLS/scripted gateways.
7. Any source change after a green gate invalidates that gate and all downstream checksum-bound evidence.
8. Each assignment is one logical commit limited to owned files. Producer contracts precede consumers. W3-D's contract-only checkpoint precedes W4 consumers; W4-R precedes W5-O audit; W4-L precedes W5-R/T; W5 consumers precede W6-D's additive SQLite implementation/schema; W5-T and W6-D precede W7-L; W9-P precedes W10-O. I's W8 canonical-flow cutover is one reviewable integration boundary. W9 deletions follow W8 migration. W11-B's CMake commit is last.
9. Deployment assets, live evidence, and source commits are separate boundaries. No rollback restores an old live in-memory writer or destructively downgrades schema.

## Deployment validation — separate from source integration

The exact G11-SOURCE checksum advances through the following gates. Validation agents do not edit source. A failure that changes source produces a new checksum and restarts at G11-SOURCE/Stage 0.

### DV1 — parallel no-write qualification

Dispatch the following against one exact checksum:

- **DV1-A Build evidence:** verify Release, ASan/UBSan, TSan, reproducibility, binary checksum, and signed `release-provenance.json`.
- **DV1-B Deployment lab:** with private-action egress denied, verify proxy mTLS/SAN/header stripping, Unix UID, origin/path/header/time limits, health locality, credentials, sandbox, readiness routing, and drain.
- **DV1-C Restore evidence:** perform isolated PITR restore with egress denied; verify checksums, schema, audit chain/root, identity uniqueness, RPO interval, that the application-DB restore excludes the local epoch ledger, that the ledger advances beyond both pre-restore ledger and restored-DB epochs and is fsynced before mutation, that the full current token is mirrored transactionally in SQLite, and that reconciliation blocks promotion.
- **DV1-D Monitoring evidence:** load dashboards/alerts, inject every P0/P1 and dead-man condition, and verify bounded non-secret labels plus runbook links.

**Gate DV1:** all four pass; restore drill demonstrates RPO ≤ 5 minutes and RTO ≤ 30 minutes. DV1 authorizes protected testnet only.

### DV2 — serialized protected testnet stages

One account, one writer, and at most one open order require serialization:

1. **Bounded smoke:** one non-marketable place/cancel, ≤ $5 testnet-equivalent, canonical durable outcome/audit, final zero-open-order/zero-position reconciliation. Produce `testnet-smoke-result.json`.
2. **Two-hour soak:** ≤ 60 orders and ≤ $300 aggregate; disconnect/replay every tenth request; one graceful restart. Require zero duplicates/unexplained orders, 100% audit, availability ≥ 99.9%, p99 ≤ 2 s outside restart, reconciliation age ≤ 60 s while ready.
3. **72-hour soak:** ≤ 864 orders and ≤ $4,320 aggregate plus forecast read load and average private-action load. Require perfect safety SLOs, no leak trend > 2%, 2× headroom, and no unresolved action. Produce soak, metrics, capacity, audit, and reconciliation artifacts.
4. **Chaos/recovery:** stop generation and reconcile between crash boundaries, store/upstream partitions, split-writer, secret expiry/rotation, resource exhaustion, disk/audit failure, restore, clock skew, and rollback; ≤ 40 additional pairs and ≤ $200 aggregate. Produce chaos/rotation/restore/rollback artifacts.
5. **Deployment rehearsal:** exact-checksum no-write canary, bounded promotion, drain, compatible rollback, roll-forward, and smoke after every transition. Require strictly increasing fences and zero unreconciled state.

**Gate DV2:** all signed schema-versioned artifacts match checksum/config/migration/risk version, cleanup is proven, evidence is fresh, and no P0/P1 remains.

### DV3 — serial manual mainnet rollout

1. Assemble the complete immutable go/no-go bundle and required role approvals. Missing, stale, unsigned, or mismatched evidence is automatic NO-GO.
2. Deploy one no-write candidate with egress denied and no lease; verify checksum, identity, signer/account/network, store read, upstream read, backup, dashboard, and alerts.
3. Drain active writer, stop admission, persist/reconcile emitted work, release or wait expiry plus quarantine, and revoke its egress before candidate lease access.
4. Candidate acquires a `FenceToken` whose epoch is strictly newer than the preserved local durable ledger and any restored SQLite epoch, verifies the transactionally mirrored token, and completes initial reconciliation while private egress remains denied.
5. Under two-person approval, submit one non-marketable order at the stricter of policy or $5 mainnet notional, cancel within 15 seconds, and reconcile to zero unexplained open order/position delta.
6. Hold 30 minutes with zero P0/P1, perfect safety SLOs, objective availability/latency/freshness, consistent audit/state, and required headroom.
7. Archive `mainnet-canary-result.json` and final reconciliation proof before enabling normal risk ceilings. Never combine software rollout, account change, and cap increase.

## Flat completion checklist

- [ ] **[Shared]** All seven plans are read and plan 07 owns conflicts.
- [ ] **[Shared]** `central::PrincipalId` is the sole bounded identity; shared identifiers use the frozen 128-byte bounds.
- [ ] **[Shared]** Durable keys are exactly `(principal_id, request_id)` and `(principal_id, client_order_id)` and never reuse identity.
- [ ] **[Shared]** `hyperliquid::NormalizedOrderOutcome` and `PersistedOrderOutcome` are the sole outcome/serializer model.
- [ ] **[Shared]** `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken` are distinct and all required for production submission.
- [ ] **[Transport]** Authentication occurs at bounded upgrade before attach/parsing; principal is immutable across reconnect.
- [ ] **[Transport]** Public ingress is proxy mTLS to UID-checked Unix socket; engine plaintext public ingress is absent.
- [ ] **[Transport]** Global shared-token sessions never authorize live writes and are removed after migration.
- [ ] **[Transport]** HTTPS/WebSocket chain, hostname, SNI, DNS/TCP/TLS/WebSocket deadlines, and read cap fail closed before unsafe writes.
- [ ] **[Transport]** Host/path/origin/header/message/session/connection/queue bounds and reload/revocation have negative coverage.
- [ ] **[Identity]** T1 atomically reserves request and placement ownership with a current fence or neither.
- [ ] **[Identity]** Fingerprint conflict, duplicate, ownership conflict, cancel ownership, and replay never create a second submit.
- [ ] **[Identity]** T3 is the only source of `SubmissionToken`; placement attempt count is exactly one.
- [ ] **[Identity]** Crash at/after arm never resubmits; uncertainty is reconciled.
- [ ] **[Identity]** Permanent tombstones survive response expiry, restart, WAL recovery, upgrade, and restore.
- [ ] **[Identity]** SQLite account/schema/integrity/PRAGMA/lock failures fail closed and a second writer cannot become ready.
- [ ] **[Identity]** Every stale-fence state/risk/audit/recovery mutation changes zero rows.
- [ ] **[Identity]** DB/WAL/log/replay inspection finds no secret, signature, signed action, raw upstream body, or unrestricted principal.
- [ ] **[Identity]** Legacy migration never guesses ownership and the old in-memory registries/fallback are deleted.
- [ ] **[Risk]** Exact decimal parsing/arithmetic never rounds, wraps, saturates, accepts excess precision, or falls back to floating point.
- [ ] **[Risk]** Asset, size/notional, batch, price-band, freshness, precedence, and equality boundaries pass.
- [ ] **[Risk]** Position/exposure/reduce-only/principal/account/global/concurrency rules account for unknown and same-side exposure.
- [ ] **[Risk]** T2 risk decision, reservation, and audit commit before nonce/signing; failure signs nothing.
- [ ] **[Risk]** Kill starts engaged, never auto-resets, and permits authenticated cancels while exposure-increasing work is blocked.
- [ ] **[Risk]** Mainnet requires full policy, exact healthy state, store/audit, lease, and reconciliation.
- [ ] **[Risk]** Amend/batch live capability remains disabled until full end-to-end contracts pass.
- [ ] **[Response]** Every completion boundary normalizes exactly once into one of seven outcomes.
- [ ] **[Response]** Bare success is not inferred open/canceled; absence is preserved; unknown/contradictory evidence is indeterminate.
- [ ] **[Response]** Callback races are at most once and durable effects exactly once; conflicts never transfer ownership.
- [ ] **[Response]** T4 commits outcome/order/risk/audit/sequence/response atomically before projection and response.
- [ ] **[Response]** Schema v2 preserves required legacy fields, exact decimals, optionality, stable failures, bounds, and redaction.
- [ ] **[Response]** No live `SubmitResult`, substring heuristic, direct event/open assignment, synthetic sequence, raw body, response decorator, or generic `upstream_error` remains.
- [ ] **[Response]** Reconciliation is monotonic and open-snapshot absence alone is never terminal proof.
- [ ] **[Readiness]** Listener and permits remain closed through config, signer, store/lock/lease, upstream, recovery, initial reconciliation, risk, and secret guards.
- [ ] **[Readiness]** `/ready` and body use one snapshot; only guard-valid serving is ready; degraded/draining remain live.
- [ ] **[Readiness]** Stable bounded reasons cover every non-ready prerequisite without sensitive data.
- [ ] **[Readiness]** Stale lifecycle/writer/transport/snapshot generations cannot sign, enqueue, replay, mutate, or restore readiness.
- [ ] **[Readiness]** Missing/failed reconnect evidence always means uncertainty/no replay.
- [ ] **[Readiness]** Dependency loss revokes readiness/permits first and requires a fresh checkpoint.
- [ ] **[Readiness]** Startup retry/backoff/freshness and full crash/restart matrix are deterministic under injected time.
- [ ] **[Readiness]** Drain order is gate/readiness, accepts/retries, durable classification, flush, upstream close, lease/lock release, health stop.
- [ ] **[Operations]** One writer, increasing fences, TTL renewal/loss, quarantine, advisory lock, one volume/replica, and egress fencing are demonstrated.
- [ ] **[Operations]** Required audit rows commit atomically; chain/root, restricted access, retention, and redaction pass.
- [ ] **[Operations]** Secrets use workload identity/versioned references; signer match, zeroization, refresh boundary, rotation, and revocation are rehearsed.
- [ ] **[Operations]** Cumulative metrics/fixed histograms/dashboards/dead-man/P0/P1 alerts use bounded labels and tested routing.
- [ ] **[Operations]** Capacity proves 2× forecast, bounded queue/resources, zero overflow, and required latency/headroom.
- [ ] **[Operations]** Encrypted backup/PITR, isolated restore, epoch bump, uniqueness/audit/reconciliation, RPO ≤ 5 min, and RTO ≤ 30 min pass.
- [ ] **[Build]** Debug, Release, ASan/UBSan, TSan, full CTest, and reproducibility pass for one exact signed checksum.
- [ ] **[Validation]** Protected smoke, 2-hour soak, 72-hour soak, chaos/recovery, and deployment/rollback rehearsal pass within caps.
- [ ] **[Validation]** Every alert/fault has a reviewed rehearsed runbook with no safety bypass.
- [ ] **[Rollout]** Go/no-go evidence is complete, signed, fresh, immutable, and checksum/config/migration/risk-bound.
- [ ] **[Rollout]** Mainnet promotion is serial: old writer drains/releases/loses egress before candidate lease/reconciliation/egress.
- [ ] **[Rollout]** Bounded first write/cancel reconciles cleanly and the 30-minute hold meets safety/SLO/headroom gates.
- [ ] **[Rollback]** Rollback closes readiness/egress, drains/reconciles, preserves schema/evidence, uses a compatible binary and newer fence, and never restores the memory writer.
- [ ] **[Final]** `mainnet-canary-result.json` and final reconciliation proof are archived before normal ceilings are enabled.
