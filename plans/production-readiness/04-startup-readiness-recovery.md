# Startup readiness and recovery

## Objective

Make process startup, restart, dependency loss, and shutdown safe for a single production Hyperliquid account. The service must not sign or submit an order until configuration, signer identity, durable state, the exclusive account-writer lease and its current full D-owned `FenceToken`, upstream transport, durable-request recovery, and an authoritative initial reconciliation have all succeeded for the same lifecycle generation. Readiness must describe that fact truthfully. Shutdown must close admission first, preserve or classify every accepted request, and release the writer lease last.

This plan consumes stable authenticated `principal_id`, durable request identity `(principal_id, request_id)`, and durable client-order ownership `(principal_id, client_order_id)`. A connection ID remains transport-local and is never a recovery key.

## Current repository evidence

- `main` loads runtime configuration and exits when loading fails, but signer construction errors and signer/address mismatch are reduced to an in-memory `signer_available` flag rather than a startup failure (`src/app/main.cpp:619-654`).
- The HTTP transport, in-memory order state, in-memory request deduplicator, and in-memory client-order registry are constructed during startup (`src/app/main.cpp:627-630`, `src/app/main.cpp:686-697`). The current request key and client-order reservation use transport-local `client_id` (`src/app/main.cpp:780-807`), so those reservations cannot recover ownership across a restart.
- The upstream WebSocket gateway is asked to connect immediately, before the listener and health state are created, and there is no wait for a confirmed open connection (`src/app/main.cpp:698-730`). The client listener is then started and readiness is marked unconditionally (`src/app/main.cpp:974-1009`).
- The private write path checks only request fields and signer availability before making in-memory reservations, signing, and submitting (`src/app/main.cpp:754-837`, `src/app/main.cpp:869-915`). It has no startup-recovery or reconciliation guard.
- A non-definitive upstream result releases both in-memory reservations, which permits a later retry to be treated as new even though the exchange outcome is unknown (`src/app/main.cpp:920-952`).
- Reconnect reconciliation currently fetches open orders and suppresses only pending requests found by client-order or exchange-order ID; exceptions and reconciliation failure return an empty suppression set (`src/app/main.cpp:700-726`). The WebSocket then requeues every pending ID not suppressed (`src/exchange/hyperliquid_ws.cpp:537-573`). This is fail-open replay behavior.
- WebSocket transport state is internal (`idle`, `resolving`, `connecting`, `tls_handshake`, `open`, `closing`) and its public snapshot collapses connection phases into `idle` or `reconnecting` (`src/exchange/hyperliquid_ws.cpp:292-327`, `src/exchange/hyperliquid_ws.cpp:657-668`). There is no transition event that a service-level readiness controller can consume.
- Transport retry is tied to the presence of in-memory pending requests, is capped by the configured reconnect count, and doubles from initial to maximum backoff (`src/exchange/hyperliquid_ws.cpp:436-468`). An initial connection failure with no pending request therefore schedules no reconnect.
- `submit` may initiate connection and writing itself; `close` cancels reconnect and fails all pending callbacks (`src/exchange/hyperliquid_ws.cpp:780-828`). The API has no lifecycle-generation or writer-lease permit.
- Open-order snapshot parsing is bounded and validates identities, quantities, statuses, and duplicates before returning records (`src/orders/reconciliation.cpp:211-349`). `ReconciliationCoordinator::reconcile` fetches, parses, and then applies the snapshot, returning no result on callback or parse failure (`src/orders/reconciliation.cpp:352-385`). It does not coordinate a durable recovery checkpoint or uncertain durable requests.
- Health currently has only forward-ordered `starting`, `ready`, `draining`, and `stopped` states (`include/health.hpp:9-17`, `src/runtime/health.cpp:22-35`). Readiness is true solely when that state equals `ready`, while liveness is true for every state except `stopped` (`src/runtime/health.cpp:38-48`).
- Health JSON contains only the predicate, lifecycle state, active-client count, and pending-request count; it has no dependency or failure reason (`src/runtime/health.cpp:101-145`).
- On signal, the current process marks draining, closes all client sessions, stops the health server, and closes the upstream gateway; only after `io.run()` returns does it mark stopped (`src/app/main.cpp:1010-1032`). This removes health visibility before upstream and pending work have drained.
- The systemd unit performs one `/ready` request with a five-second request limit immediately after start, has a 30-second startup timeout, and a 30-second stop timeout (`deploy/central-engine.service:14-20`). The example environment already exposes bounded WebSocket reconnect values but no startup-reconciliation, staleness, or drain settings (`deploy/central-engine.env.example:21-27`).

## Scope

1. A service-level lifecycle state machine with explicit dependency guards and reason codes.
2. Ordered startup of configuration, signer verification, durable store and exclusive writer lease, upstream connectivity, durable recovery, initial snapshot reconciliation, listener admission, and readiness.
3. Recovery of durable `reserved`/`submit_armed`/`uncertain` requests without blind replay.
4. Fail-closed write admission during startup and degraded operation.
5. Readiness/liveness snapshots and HTTP responses with stable, non-secret reasons.
6. Service-level retries with bounded exponential backoff and deterministic injection points.
7. Graceful drain ordering, deadlines, and restart-safe handling of in-flight work.
8. Deterministic lifecycle, recovery, reconnect, drain, and process-restart contract tests.
9. systemd and environment changes needed for a reconciliation-gated startup and bounded drain.

## Explicit non-goals

- Multi-writer or active/active operation for one Hyperliquid account. One process must hold the exclusive writer lease; a second process remains non-ready and cannot submit.
- Changing authenticated identity semantics, durable key shapes, risk policy, signing cryptography, or canonical response schemas. This plan consumes those workstreams' contracts.
- Treating transport reconnection as evidence of account-state correctness.
- Automatically resubmitting an exchange attempt whose bytes may have left the process.
- Serving live writes from an in-memory fallback when the durable store is unavailable.
- Adding an operator override that bypasses recovery, reconciliation, writer ownership, or readiness guards.
- Using liveness failures to restart a healthy but dependency-degraded process.

## Target lifecycle state machine

### States

```cpp
enum class LifecycleState : std::uint8_t {
  validating_configuration,
  validating_signer,
  opening_store,
  connecting_upstream,
  recovering_requests,
  reconciling_snapshot,
  serving,
  degraded,
  draining,
  stopped,
};
```

`LifecycleState` is a guarded graph, not an ordinal. Recovery transitions are deliberately reversible until `draining`; `draining` and `stopped` are terminal for that process generation.

```mermaid
stateDiagram-v2
  [*] --> validating_configuration
  validating_configuration --> validating_signer: configuration valid
  validating_configuration --> stopped: permanent configuration failure
  validating_signer --> opening_store: signer identity valid
  validating_signer --> stopped: permanent signer failure
  opening_store --> connecting_upstream: store healthy + writer lease held
  opening_store --> degraded: store unavailable or lease unavailable
  connecting_upstream --> recovering_requests: required transports healthy
  connecting_upstream --> degraded: upstream unavailable
  recovering_requests --> reconciling_snapshot: durable recovery scan complete
  recovering_requests --> degraded: store/recovery failure
  reconciling_snapshot --> serving: checkpoint committed + recovery barrier open
  reconciling_snapshot --> degraded: fetch/validation/commit failure
  serving --> degraded: store/lease/upstream/reconciliation guard lost
  degraded --> opening_store: store or lease must recover
  degraded --> connecting_upstream: transport must recover
  degraded --> recovering_requests: durable work changed
  degraded --> reconciling_snapshot: snapshot stale or failed
  degraded --> serving: all guards revalidated in one generation
  validating_configuration --> draining: shutdown requested
  validating_signer --> draining: shutdown requested
  opening_store --> draining: shutdown requested
  connecting_upstream --> draining: shutdown requested
  recovering_requests --> draining: shutdown requested
  reconciling_snapshot --> draining: shutdown requested
  serving --> draining: shutdown requested
  degraded --> draining: shutdown requested
  draining --> stopped: drain complete or deadline enforced
```

### Guard data

```cpp
enum class DependencyCondition : std::uint8_t { unknown, healthy, unhealthy };

enum class ReadinessReason : std::uint8_t {
  configuration_pending,
  configuration_invalid,
  signer_pending,
  signer_unavailable,
  signer_identity_mismatch,
  durable_store_unavailable,
  writer_lease_unavailable,
  writer_lease_lost,
  upstream_unavailable,
  recovery_pending,
  recovery_failed,
  recovery_work_unowned,
  recovery_work_unresolved,
  initial_reconciliation_pending,
  initial_reconciliation_failed,
  reconciliation_stale,
  recovery_checkpoint_failed,
  draining,
  stopped,
};

struct LifecycleGuards {
  bool configuration_valid;
  bool signer_valid;
  bool store_healthy;
  bool writer_lease_held;
  bool upstream_info_healthy;
  bool upstream_submission_healthy;
  bool recovery_scan_complete;
  bool no_unresolved_accepted_or_indeterminate;
  bool initial_checkpoint_committed;
  bool reconciliation_fresh;
  std::uint64_t lifecycle_generation;
  FenceToken fence_token;
  std::uint64_t transport_generation;
  std::uint64_t snapshot_generation;
};
```

A transition to `serving` is legal only when every Boolean guard is true and the full D-owned `FenceToken`, transport generation, snapshot generation, signer account, and configured account are bound to the same lifecycle generation. Guard evaluation and state publication occur on one coordinator strand. Guard and callback validation requires the exact current token: both `fence_epoch` and `fence_counter` are compared, and a lower counter in the same epoch is stale. Any dependency callback carries its captured lifecycle generation and, where it can affect lease-authorized state, its captured `FenceToken`; stale callbacks are ignored.

Readiness is not merely `state == serving`. It is the conjunction of `state == serving` and all current guards. If a dependency bit turns unhealthy, `/ready` becomes 503 in the same serialized event that closes the write gate, before asynchronous cleanup begins. No transient state-update window may report ready with a failed guard.

### Transition guards and failure action

| From | Event | Required guard | To | Immediate action on failure |
|---|---|---|---|---|
| process start | `StartRequested` | none | `validating_configuration` | Health snapshot starts non-ready. Client listener and submission gate remain closed. |
| `validating_configuration` | `ConfigurationValidated` | all required values bounded and internally consistent; production network/live-order combination explicitly valid | `validating_signer` | Permanent validation error publishes `configuration_invalid`, emits one redacted event, and exits non-zero without retry. |
| `validating_signer` | `SignerValidated` | signer constructed; derived signer address equals configured agent address; account/network binding matches configuration | `opening_store` | Construction failure is `signer_unavailable`; mismatch is `signer_identity_mismatch`; both are permanent and stop without opening write admission. |
| `opening_store` | `StoreOpened` | schema compatible, read/write probe committed, account writer lease acquired and heartbeat active | `connecting_upstream` | Publish degraded reason and retry store/lease acquisition; never create an in-memory store fallback. |
| `connecting_upstream` | `UpstreamConnected` | authenticated/validated info request succeeds and submission WebSocket is open for the configured network/account | `recovering_requests` | Publish `upstream_unavailable`; retry independently of pending requests. No submit is queued. |
| `recovering_requests` | `RecoveryScanCompleted` | all startup-eligible durable records were processed; every non-definitive record has a durable reconciler owner and next check | `reconciling_snapshot` | Publish `recovery_failed` or `recovery_work_unowned`; retry from a fresh store transaction. |
| `reconciling_snapshot` | `SnapshotCommitted` | all snapshot components validate; account/risk/order state and recovered outcomes commit atomically with a checkpoint; no startup outcome remains unresolved `accepted` or `indeterminate` | `serving` | Publish `initial_reconciliation_failed`, `recovery_work_unresolved`, or `recovery_checkpoint_failed`, discard the uncommitted model on commit failure, and refetch after backoff. |
| `serving` | `DependencyLost` or `SnapshotExpired` | none | `degraded` | Atomically revoke `LifecycleWritePermit` validity, stop `FencedSubmissionPermit` issuance, and close readiness first; pause acceptance; then recover the earliest failed prerequisite. An already-issued `SubmissionToken` remains durable evidence of `submit_armed` but cannot enqueue without the other two current proofs. |
| `degraded` | `GuardsRevalidated` | the complete `serving` conjunction, not only the previously failed dependency | `serving` | Remain degraded and retain all active reasons. Never reuse the old snapshot generation after transport/store/lease loss. |
| any non-stopped state | `DrainRequested` | first signal wins | `draining` | Revoke `LifecycleWritePermit` validity and stop `FencedSubmissionPermit` issuance before stopping new accepts or retries. |
| `draining` | `DrainCompleted` | no accepted work lacks a durable terminal/uncertain classification; store flushed; upstream closed; writer lease released | `stopped` | At deadline, leave unresolved work recoverable from its durable `submit_armed` marker, close clients without success, release resources, and exit non-zero if flush/lease release was not confirmed. |

There is no transition from `draining` or `stopped` back to a serving state. Restart creates a new lifecycle generation and must repeat the whole barrier.

## Startup sequence and recovery barrier

1. **Create lifecycle/health and signal handling.** Publish `validating_configuration`. Bind only the loopback health endpoint after its minimal host/port values validate. Do not construct or run the client listener yet.
2. **Validate the complete configuration.** Validate account, network, live-order intent, bounded retry/drain/staleness values, durable-store location, and production-only requirements as one immutable configuration object. Log only field names and reason codes, never keys or tokens.
3. **Validate signer identity.** Construct the signer, derive its address, compare it with configured agent identity, and bind `(account, network, signer_address)` into the lifecycle generation. A missing key, construction error, or mismatch is permanent for this process.
4. **Open durable state and fence the account.** Open/migrate the SQLite durable store and commit a read/write probe, then use the operations-owned account-lease service to acquire the exclusive writer lease and current `FenceToken`. The local durable monotonic epoch ledger is excluded from application-database restores and must advance and fsync before a restored database can mutate; SQLite stores the current token transactionally. Heartbeat the lease. Lease conflict or heartbeat loss closes `LifecycleWritePermit` validity and stops `FencedSubmissionPermit` issuance.
5. **Connect required upstreams.** Establish the information/snapshot path and WebSocket submission transport. Validate the configured network endpoint and an account-scoped info response. Connection alone cannot open admission.
6. **Scan durable recovery work.** Call `DurableOrderStore::list_recovery_work(limit)` repeatedly in bounded batches until no startup-eligible record remains. The record contract is `RecoveryRecord { RequestKey{principal_id, request_id}, ClientOrderKey, status, operation, action_hash, attempt_no, submit_armed_at }`. Validate keys, operation, action hash, and account binding before correlating.
7. **Fetch one authoritative recovery bundle.** Fetch bounded open orders plus the authoritative order-status/fill/account-state data needed to distinguish open, terminal, rejected, and unknown attempts. Record upstream/transport generation, exchange watermark where available, and fetch time. Reject mixed-account, mixed-generation, malformed, oversized, duplicate, or internally inconsistent components.
8. **Classify each recovery record without blind replay.** Correlate by durable client-order ownership and exchange evidence, never by connection ID. Build a `ReconciliationObservation`, call `OrderGatewayAdapter::normalize_reconciliation(const SubmissionContext&, const ReconciliationObservation&)`, then commit the resulting `hyperliquid::NormalizedOrderOutcome` through `DurableOutcomeSink::commit`; serving consumes only the returned `PersistedOrderOutcome` and its `durable_sequence`. If evidence cannot distinguish submitted from not accepted, transition durable work to `uncertain`, persist canonical outcome `indeterminate`, a reconciler owner epoch, evidence, and `next_check_at`; return that persisted outcome on duplicate lookup and keep readiness/write admission closed. Do not resubmit it. A record in a pre-arm state that is durably proven never to have reached `submit_armed` may be resumed only after the barrier opens, with a fresh server-risk decision and both current permits.
9. **Prepare and atomically commit the snapshot.** Parse and validate into a detached model. In one recovery transaction, persist reconciled outcomes/`uncertain` ownership, replace the account baseline, store `RecoveryCheckpoint {account, fence_token, transport_generation, snapshot_generation, exchange_watermark, completed_at}`, and close the startup scan. The checkpoint carries the full D-owned `FenceToken`, not a scalar epoch. A failure leaves no checkpoint and does not mutate the served model.
10. **Open serving.** Re-check every guard and open acquisition of generation-bound `LifecycleWritePermit`s, start client acceptance, transition to `serving`, and only then publish readiness 200. Requests already in the durable store are answered from their normalized outcomes before any attempt at risk/sign/arm/submit.

A successful initial reconciliation means the snapshot transaction committed, every active order is represented in account/risk state, and no startup record remains unresolved `accepted` or `indeterminate`. Durable reconciler ownership and `next_check_at` prevent loss and drive retries, but do not make an unresolved attempt safe for readiness or another submission. Reconciliation freshness defaults to 30 seconds; expiry atomically degrades the service until a new checkpoint commits.

## Write-admission and no-replay contracts

The canonical write path remains:

`authenticate principal -> parse -> durable reserve -> server risk decision -> acquire LifecycleWritePermit + FencedSubmissionPermit -> validate permits -> sign -> transactional arm to submit_armed and obtain SubmissionToken -> revalidate all three proofs -> submit -> normalize -> durably record outcome -> respond`.

```cpp
struct LifecycleWritePermit {
  std::string account;
  std::uint64_t lifecycle_generation;
  FenceToken fence_token;
  std::uint64_t transport_generation;
  std::uint64_t snapshot_generation;
};

class LifecycleWriteGate {
 public:
  std::expected<LifecycleWritePermit, ReadinessReason> try_acquire() const;
  bool validate(const LifecycleWritePermit&) const noexcept;
  void revoke(ReadinessReason) noexcept;
};
```

- After durable reserve and a committed server-risk allow, the handler acquires the readiness-owned `LifecycleWritePermit` and the operations-owned, one-use `FencedSubmissionPermit`. It validates both before signing and again immediately before the arm transaction. The lifecycle permit carries the full D-owned `FenceToken` and validates both fields against the current lease token; revocation or any token mismatch, including an older counter in the same epoch, invalidates it, while lease expiry, token change, or consumption invalidates the fenced proof.
- Signing occurs outside SQL. `DurableOrderStore::arm_submission` then transactionally compare-and-sets the request to `submit_armed`, records the action hash, nonce, and sole attempt, and returns the durability-owned, non-copyable `SubmissionToken` only after commit.
- Immediately before gateway enqueue, production wiring revalidates `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken` together. The gateway enqueue API requires all three proofs and has no production overload that can submit with any proof omitted.
- If either permit fails before signing, no signer or upstream call occurs. If validation fails after signing but before arm, persist `retryable_pre_submit` or the applicable definitive canonical shutdown rejection under the same durable identity; no `SubmissionToken` exists and no upstream call occurs.
- If the arm transaction fails, no `SubmissionToken` is returned and submission is impossible. If the store fails after `submit_armed`, never acknowledge success from memory or retry the exchange call. Keep retrying outcome persistence during the drain window; after a crash, startup recovery transitions the record to `uncertain`, exposes canonical `indeterminate`, and reconciles it without replay.
- If the store is unavailable before reserve, return HTTP/WebSocket service-unavailable with `durable_store_unavailable`; there is no exchange write and no claim that a durable outcome exists.

Replace reconnect's suppression-list callback with a fail-closed result:

```cpp
enum class ReconnectDisposition : std::uint8_t {
  record_definitive_outcome,
  hold_uncertain_no_replay,
};

struct ReconnectRecoveryDecision {
  std::uint64_t transport_request_id;
  ReconnectDisposition disposition;
  std::optional<hyperliquid::NormalizedOrderOutcome> outcome;
  ReconciliationObservation evidence;
};

using ReconnectReconciler = std::function<std::expected<
    std::vector<ReconnectRecoveryDecision>, ReconciliationError>(
    std::span<const ReconnectUncertainRequest>, std::uint64_t transport_generation)>;
```

On disconnect after a request may have been written, clear the WebSocket write queue, persist/retain durable `uncertain` state with canonical `indeterminate` outcome, reconnect, reconcile, and complete or hold every uncertain reconnect request. Missing callback, callback exception, missing decision, unknown ID, reconciliation failure, or stale generation means `hold_uncertain_no_replay`. There is no default branch that requeues an undecided request. Pre-arm work is resumed by the canonical order service after the recovery barrier, not by transport internals.

## Interface and event contracts

### Lifecycle coordinator

```cpp
struct LifecycleSnapshot {
  LifecycleState state;
  bool ready;
  bool live;
  std::vector<ReadinessReason> reasons;  // stable enum order, deduplicated
  LifecycleGuards guards;
  std::uint64_t active_clients;
  std::uint64_t pending_requests;
};

struct DependencyEvent {
  enum class Kind {
    configuration_validated,
    configuration_failed,
    signer_validated,
    signer_failed,
    store_opened,
    store_failed,
    writer_lease_acquired,
    writer_lease_lost,
    upstream_connected,
    upstream_disconnected,
    recovery_scan_completed,
    recovery_failed,
    snapshot_committed,
    snapshot_failed,
    snapshot_expired,
    drain_requested,
    drain_deadline,
    inflight_changed,
  } kind;
  std::uint64_t lifecycle_generation;
  std::uint64_t dependency_generation;
  std::optional<ReadinessReason> reason;
};

class StartupCoordinator {
 public:
  void start();
  void on_event(DependencyEvent);
  void begin_drain(std::chrono::steady_clock::time_point deadline);
  LifecycleSnapshot snapshot() const;
  LifecycleWriteGate& write_gate();
};
```

All mutation runs on the coordinator's Asio strand. The externally read health snapshot is immutable and atomically replaced. Events with an old lifecycle, a non-current full `FenceToken` (including a lower counter in the same epoch), or an old transport or snapshot generation are ignored and counted.

### Snapshot reconciliation

```cpp
struct SnapshotBundle {
  std::string account;
  std::uint64_t transport_generation;
  std::optional<std::uint64_t> exchange_watermark;
  std::chrono::steady_clock::time_point fetched_at;
  std::vector<OpenOrderRecord> open_orders;
  std::vector<OrderEvidence> order_evidence;
  AccountRiskSnapshot account_state;
};

struct InitialReconciliation {
  ReconciledAccountState account_state;
  std::vector<ReconciledRecoveryRecord> recovered_requests;
  std::uint64_t snapshot_generation;
};

std::expected<InitialReconciliation, ReconciliationError>
prepare_initial_reconciliation(const SnapshotBundle&,
                               std::span<const RecoveryRecord>);
```

Preparation is pure with respect to served and durable state. The durable workstream supplies a transaction boundary with these semantics:

```cpp
auto tx = store.begin_recovery(account, fence_token);
tx.replace_account_baseline(result.account_state);
tx.record_reconciled_outcome(key, outcome, evidence);
tx.mark_uncertain_owned(key, reconciler_epoch, next_check_at, evidence);
tx.commit_checkpoint(checkpoint);  // checkpoint.fence_token == fence_token; all-or-nothing
```

`begin_recovery` and `RecoveryCheckpoint` carry the identical full D-owned `FenceToken`. Transaction start and checkpoint commit compare both fields with the current durable token and reject every mismatch, including a lower `fence_counter` in the same `fence_epoch`, before any recovery mutation.

`DurableOrderStore::list_recovery_work(limit)`, `RecoveryRecord`, `record_reconciled_outcome`, stable keys, the transaction, and indeterminate ownership are owned by the identity/durability workstream. The response/state workstream owns `OrderGatewayAdapter::normalize_reconciliation(const SubmissionContext&, const ReconciliationObservation&) -> std::expected<hyperliquid::NormalizedOrderOutcome, NormalizationInvariantError>` and `DurableOutcomeSink::commit(hyperliquid::NormalizedOrderOutcome, Completion) -> std::expected<PersistedOrderOutcome, OutcomeCommitError>`; its durable adapter records the evidence and exposes `durable_sequence`. The risk-control workstream consumes L's exact account-state feed and committed snapshot generation before making a server risk decision.

### Upstream events

```cpp
struct UpstreamLifecycleEvent {
  enum class Kind { connecting, connected, disconnected, closed } kind;
  std::uint64_t transport_generation;
  std::optional<FailureCategory> failure;
};

using UpstreamLifecycleObserver =
    std::function<void(const UpstreamLifecycleEvent&)>;
```

`connected` is emitted only after TLS/WebSocket handshake and the account/network validation probe. `disconnected` is emitted once per generation before any retry. The service coordinator, not pending-request count, owns retry scheduling and readiness. Transport must not call a submission callback synchronously while holding internal state that the callback can reenter.

### Stable readiness and liveness responses

`GET /ready` returns 200 only for a guard-valid `serving` snapshot; every other state returns 503. `GET /live` returns 200 in every state except `stopped` and a detected unrecoverable internal coordinator failure. Dependency degradation remains live to prevent restart storms. During `draining`, `/ready` is 503 with `draining`, while `/live` remains 200 until final shutdown.

Responses use fixed key order and bounded reason arrays:

```json
{"ready":false,"state":"reconciling_snapshot","reason":"initial_reconciliation_pending","reasons":["initial_reconciliation_pending"],"generation":7,"active_clients":0,"pending_requests":0,"dependencies":{"configuration":"healthy","signer":"healthy","store":"healthy","writer_lease":"healthy","upstream":"healthy","reconciliation":"unknown"}}
```

```json
{"live":true,"state":"degraded","reason":"upstream_unavailable","reasons":["upstream_unavailable"],"generation":7,"active_clients":3,"pending_requests":1}
```

The first reason is the highest-priority active reason; `reasons` carries all active reasons in enum order. Bodies never include account, principal, request, client-order, key, token, signature, endpoint credentials, or raw exception text. Health status and JSON must come from the same `LifecycleSnapshot`.

## Unavailable and degraded behavior

| Failure | Before first readiness | After serving | Client/write behavior | Recovery |
|---|---|---|---|---|
| Invalid configuration | Publish/log `configuration_invalid`, never start client listener, exit non-zero | Not applicable; config is immutable | No write path exists | Correct configuration and restart |
| Signer missing/mismatch | Publish/log signer reason, never open store writer or client listener, exit non-zero | Treat unexpected signer invalidation as permanent drain | No sign or submit | Correct secret/identity and restart |
| Store unavailable | Stay live/degraded and non-ready; retry | Revoke `LifecycleWritePermit` validity, stop `FencedSubmissionPermit` issuance, and pause accepts immediately | Requests not durably reserved receive `durable_store_unavailable`; never submit | Reopen SQLite, reacquire the operations-owned writer lease, rescan recovery work, refetch/commit snapshot |
| Writer lease unavailable/lost | Stay degraded and non-ready | Revoke `LifecycleWritePermit` validity and stop `FencedSubmissionPermit` issuance before lease-loss cleanup | No sign, submit, or durable mutation under an expired or non-current `FenceToken` | Acquire a new full token, rescan, and fully reconcile |
| Upstream unavailable | Stay degraded/non-ready; retry independent of transport request count | Revoke `LifecycleWritePermit` validity and stop `FencedSubmissionPermit` issuance; transition possibly-written `submit_armed` work to `uncertain` | Persist canonical `indeterminate`, retain risk as `submission_unknown`, and never replay | Reconnect, validate account/network, recover, and reconcile |
| Snapshot malformed/inconsistent | Remain non-ready; discard detached model | Degrade and keep last model read-only, never use it for new writes | No sign or submit | Refetch a complete bundle after backoff |
| Snapshot stale | Cannot enter serving | Atomically revoke readiness and `LifecycleWritePermit` validity and stop `FencedSubmissionPermit` issuance at the freshness deadline | No sign or submit until a new checkpoint | Reconcile at the current transport generation and full `FenceToken` |
| Recovery record cannot be resolved | Persist canonical `indeterminate` plus owner and next check; remain degraded and non-ready after checkpoint | Gate the account writer, not only the conflicting client-order key | Duplicate key returns the persisted indeterminate outcome; never resubmit | Background reconciler continues authoritative lookup until a non-indeterminate `PersistedOrderOutcome` commits |
| Reconciliation transaction fails | No served-model mutation and no readiness | Degrade; do not publish partial outcomes | No sign or submit | Retry full transaction from fresh durable scan/snapshot |

## Retry and freshness policy

Use one injected `RetryScheduler`, `Clock`, and `JitterSource`; production jitter is random, tests supply an exact sequence.

- Store/lease and upstream connection: initial 250 ms, multiplier 2, maximum 10 s, symmetric 20% jitter.
- Snapshot/recovery failures: initial 1 s, multiplier 2, maximum 30 s, symmetric 20% jitter.
- Only one retry timer and one in-flight attempt exist per dependency. A success resets its attempt counter after 30 seconds of stability.
- Permanent configuration and signer errors are never retried in-process.
- Transient dependency failure may remain live and non-ready indefinitely; readiness, reason-coded health, alerts, and deployment progress deadlines provide operator visibility without a restart loop.
- Every retry captures lifecycle and dependency generation. Drain cancels timers; late completions cannot reopen admission.
- Default snapshot freshness is 30 seconds. Start refresh at 15 seconds; failure does not immediately degrade while the last checkpoint is fresh, but expiry does.
- Backoff values and freshness/drain limits are bounded during configuration validation. Operators may lengthen them only within documented safe maxima; zero/negative values are invalid rather than silently normalized.

## Graceful drain and shutdown ordering

Default drain grace is 25 seconds; deployment stop timeout is 45 seconds to leave time for final store/lease and process teardown.

1. The first `SIGTERM`/`SIGINT` transitions to `draining`, revokes the write gate, and publishes readiness 503 before any other action.
2. Stop accepting new client connections. Keep existing sessions and health HTTP alive so already accepted requests can receive durable terminal/uncertain responses and operators can observe progress.
3. Cancel dependency retries, periodic reconciliation, and future upstream reconnect. Ignore stale callbacks by generation.
4. For accepted requests that remain in a pre-arm state, durably record the canonical shutdown rejection. For `submit_armed` or `uncertain` work, continue receiving/normalizing responses until the deadline; persist the outcome before responding.
5. At the deadline, never synthesize success. Close remaining clients; durable `submit_armed`/`uncertain` records remain startup recovery work with canonical `indeterminate` outcomes until resolved. If a response was observed but cannot be persisted, do not acknowledge it.
6. Flush the durable store and recovery checkpoint, close the upstream gateway so no further writes can occur, then release the account writer lease. Lease release is last among write-capable resources.
7. Mark `stopped`, publish the final in-memory snapshot, stop the health listener last, stop the I/O context, and exit. A failed final flush or unconfirmed lease release produces a non-zero exit and a redacted reason event.
8. A second signal shortens the wait to the current operation boundary but does not bypass gate revocation or knowingly acknowledge an unpersisted outcome.

## Ordered implementation slices

The contract producers land before their consumers. L owns lifecycle, reconciliation/health, and the startup-recovery coordinator in the waves below; T consumes their frozen interfaces for the gateway; I alone performs the later composition-root integration; P alone edits deployment files; B alone edits CMake after every source/test manifest settles. These are dependency-ordered handoffs, not same-wave parallel edits to shared files.

1. **L lifecycle core (independent after the shared contract).** Add `include/startup_lifecycle.hpp`, `src/runtime/startup_lifecycle.cpp`, and `tests/startup_lifecycle_contracts.cpp`. Implement graph validation, immutable snapshots, reason priority, lifecycle-generation and full-`FenceToken` rejection (including same-epoch stale counters), `LifecycleWritePermit`, retry scheduling hooks, and drain deadlines. Do not wire concrete store, lease, or gateway classes here.
2. **L exact account feed, detached reconciliation, and truthful health (after lifecycle plus frozen D/S contracts).** Add `include/account_state.hpp` and `src/orders/account_state.cpp`; update `include/reconciliation.hpp`, `src/orders/reconciliation.cpp`, `tests/reconciliation_contracts.cpp`, `tests/reconnect_reconciliation_contracts.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, and `tests/health_contracts.cpp`. Preserve bounded parser validation; add the exact account-state feed, `SnapshotBundle`, pure preparation, durable-record classification, checkpoint inputs, fail-closed missing evidence, stable reason JSON, and same-snapshot status/body behavior. D owns durable interfaces/schema/store/`SubmissionToken`; S owns outcome/evidence types and serializers. L freezes the exact feed before R builds its risk-state adapter and does not duplicate D/S/R types.
3. **R/T consumer handoffs (only after their producers freeze).** R consumes L's exact account-state feed for its risk-state adapter. Independently after the required L/D/S/O contracts are available, T alone updates `include/hyperliquid_ws.hpp`, `src/exchange/hyperliquid_ws.cpp`, `tests/websocket_lifecycle_contracts.cpp`, and `tests/websocket_reconnect_contracts.cpp`. T adds lifecycle observer/generation, makes service-level retry independent of transport request count, requires `LifecycleWritePermit`, operations-owned `FencedSubmissionPermit`, and durability-owned `SubmissionToken` at production enqueue, and replaces suppression-list replay with complete/uncertain no-replay decisions. L supplies frozen recovery interfaces and does not edit R or gateway files.
4. **L startup recovery coordinator and restart harness (after R and T freeze their consumers).** Add `src/runtime/startup_recovery.cpp` and `tests/startup_recovery_contracts.cpp`; declarations remain L-owned in `include/reconciliation.hpp` and change only as required by its frozen contract. Implement ordered recovery pages/claims, authoritative bundle classification, atomic checkpoint coordination with the full D-owned `FenceToken`, uncertainty ownership, fresh-generation/current-token write gating, restart/crash cases, and ordered drain. This slice consumes D's durable interface, S's normalized outcome contract, R's risk-state adapter, O's account lease/`FencedSubmissionPermit`, and T's three-proof gateway. It does not own process arguments, `src/app/main.cpp`, deployment, or CMake.
5. **I serialized runtime integration (after all defining contracts freeze).** Hand L's coordinator and harness manifest to I. I alone updates `src/app/main.cpp` and runtime wiring, then performs the ordered composition: health, configuration/secrets/signer, SQLite store, operations lease/fence, upstream, recovery/reconciliation, risk readiness, listener, and readiness. I enforces sign -> transactional arm/token -> three-proof revalidation -> one submit and the ordered drain. No L/T/D/R/S/O workstream edits `src/app/main.cpp` in parallel.
6. **P deployment readiness (after integration behavior freezes).** Hand P the requirements to remove the single five-second `ExecStartPost` readiness check, retain non-ready transient recovery, set `TimeoutStopSec=45s`, keep `SIGTERM`, document bounded startup retry, 30-second snapshot freshness, and 25-second drain settings, and require external `/ready` polling/removal on the first 503. P alone updates `deploy/central-engine.service` and `deploy/central-engine.env.example`.
7. **B final build/test registration (after settled manifests from L/T/I/P and all other owners).** Hand B the exact new source/test manifest. B alone updates `CMakeLists.txt`, registers each settled runtime source and test once, and does not invent optional application sources.

## File-impact table

| File | Planned impact | Ordered owner | Handoff and conflicts |
|---|---|---|---|
| `include/startup_lifecycle.hpp` | Lifecycle states, reasons, events, snapshots, `LifecycleWritePermit`, injected retry interfaces | L lifecycle | Producer; no concrete store/gateway wiring |
| `src/runtime/startup_lifecycle.cpp` | Guarded graph, lifecycle-generation and full-`FenceToken` checks, retry/drain control | L lifecycle | Producer before gateway/runtime consumers |
| `tests/startup_lifecycle_contracts.cpp` | Deterministic transition/failure matrix | L lifecycle | L-owned contract evidence |
| `include/account_state.hpp` | Exact reconciled account feed consumed by risk | L reconciliation/account feed | Producer before R risk-state adapter |
| `src/orders/account_state.cpp` | Exact account feed implementation | L reconciliation/account feed | Producer before R risk-state adapter |
| `include/reconciliation.hpp` | Snapshot bundle, recovery preparation/result/error and coordinator declarations | L reconciliation/recovery | Consumes frozen D/S contracts |
| `src/orders/reconciliation.cpp` | Detached initial reconciliation and recovery classification | L reconciliation | Does not implement D's transactions |
| `tests/reconciliation_contracts.cpp` | Full-bundle validation and atomic preparation contracts | L reconciliation | L-owned test |
| `tests/reconnect_reconciliation_contracts.cpp` | Missing/failed evidence means uncertain/no replay | L reconciliation | Frozen before T consumes it |
| `include/health.hpp` | Lifecycle snapshot/provider contract | L health, then serialized I integration | Never concurrent with I |
| `src/runtime/health.cpp` | Reasoned JSON and same-snapshot status/body behavior | L health, then serialized I integration | Never concurrent with I |
| `tests/health_contracts.cpp` | Response reason/status/drain contracts | L health, then serialized I integration | Never concurrent with I |
| `include/hyperliquid_ws.hpp` | Lifecycle observer, fail-closed reconnect decision, three-proof enqueue | T gateway | Consumes frozen L/D/O/S contracts |
| `src/exchange/hyperliquid_ws.cpp` | Observable connection transitions; remove automatic undecided replay | T gateway | Sole T implementation ownership |
| `tests/websocket_lifecycle_contracts.cpp` | Connection/disconnection/generation/retry events | T gateway | T-owned test |
| `tests/websocket_reconnect_contracts.cpp` | No-replay and shutdown uncertainty behavior | T gateway | T-owned test |
| `src/runtime/startup_recovery.cpp` | Ordered recovery, full-token checkpoint/gating, and drain coordinator | L startup recovery | Added only after T interface freezes |
| `tests/startup_recovery_contracts.cpp` | End-to-end fake dependency and restart scenarios | L, then serialized I integration | Never concurrent with I |
| `src/app/main.cpp` | Consume frozen coordinator; ordered composition and request flow | I integration | Sole I ownership |
| `deploy/central-engine.service` | Remove one-shot readiness; extend stop deadline | P deployment | Sole P ownership |
| `deploy/central-engine.env.example` | Bounded lifecycle settings | P deployment | Sole P ownership |
| `CMakeLists.txt` | Register settled sources/tests exactly once | B build | Final owner after all manifests settle |

## Deterministic failure-injection tests

All lifecycle tests use fake configuration, signer, store, writer lease, upstream, snapshot source, clock, jitter sequence, and gateway write observer. They assert state, readiness status/body, active reasons, durable calls, signer calls, and upstream write count after every event. They do not use sleeps or real networking.

### Every transition and guard

| Transition under test | Injected success/failure | Observable contract |
|---|---|---|
| start -> `validating_configuration` | Start coordinator | `/ready` is 503 with `configuration_pending`; listener not run; sign and submit counts are zero. |
| configuration -> signer | Valid bounded configuration | Exactly one signer-validation call; no store/upstream/listener/write call. |
| configuration -> stopped | Missing/invalid account, store path, or bounded timing value | Permanent `configuration_invalid`, non-zero terminal result, no retry scheduled, no signer/write call. |
| signer -> store | Matching derived address/account/network | Store open begins only after signer success; readiness remains false. |
| signer -> stopped | Constructor throw and address mismatch as separate cases | Correct stable reason, no store open, no retry, no write. |
| store -> upstream | Open/probe/lease success with `FenceToken{.fence_epoch = 7, .fence_counter = 2}` | The lifecycle guard records the exact full token and subsequent recovery receives it unchanged; recovery has not started; no write. |
| fenced guard/checkpoint validation -> degraded | Current token is `FenceToken{.fence_epoch = 7, .fence_counter = 2}` but a callback, permit, `begin_recovery`, or checkpoint presents `FenceToken{.fence_epoch = 7, .fence_counter = 1}` | Reject before guard publication or durable mutation; readiness remains 503; signer and gateway write counts remain zero. |
| store -> degraded | Open error, failed probe, lease conflict, heartbeat loss | 503 with exact reason; backoff follows injected 250/500/1000 ms and jitter; no in-memory fallback or write. |
| upstream -> recovery | Info validation and WebSocket open in same generation | Recovery scan starts once; readiness remains false. |
| upstream -> degraded | DNS, TCP, TLS, WebSocket, wrong-network, and account-probe failure | Exact reason; retry occurs with zero pending requests; no submit queue. |
| recovery -> reconciliation | Empty, resolved, and durably owned-indeterminate batches | Snapshot fetch begins after every unresolved record is safely owned; readiness remains false. |
| recovery -> degraded | List error, malformed durable key, outcome-write error, or unowned uncertainty | `recovery_failed`/`recovery_work_unowned`; transaction rolled back; no snapshot publication or write. |
| reconciliation -> serving | Valid bundle, no unresolved `accepted`/`indeterminate` outcome, and atomic checkpoint commit | Listener starts after commit; `/ready` changes to 200; first `LifecycleWritePermit` carries the matching lifecycle generation, full `FenceToken`, transport generation, and snapshot generation. |
| reconciliation -> degraded | Malformed/oversized/duplicate snapshot component, mixed generation, stale bundle, or commit failure | Detached state discarded; `/ready` remains 503 with exact reason; signer and gateway write counts remain zero. |
| reconciliation -> degraded on unresolved outcome | Valid checkpoint plus an `accepted` without authoritative open/terminal state, and an `indeterminate`, as separate cases | `recovery_work_unresolved`; account writer remains non-ready; fake clock drives another owned reconciliation attempt; no sign/submit. |
| serving -> degraded | Store loss, lease loss, upstream loss, snapshot expiry, and refresh failure-at-expiry separately | Readiness flips to 503 and old permits fail before any cleanup callback; listener pauses; no subsequent sign/submit. |
| degraded -> prerequisite state | Restore each dependency separately | Coordinator returns to the earliest invalid phase; restoring only one of multiple failures cannot report ready. |
| degraded -> serving | Fully revalidate and commit a new snapshot | New lifecycle/transport/snapshot generations and the current full `FenceToken` are required; a stale permit or event, including an older counter in the same epoch, is rejected; acceptance resumes only after checkpoint. |
| any active state -> draining | Inject signal in each of the first eight non-stopped states | Gate revoked and readiness 503 `draining` first; timers canceled; late success event cannot transition out. |
| draining -> stopped | Zero pending, successful flush/close/release | Upstream closes before lease release; health stops last; terminal result success. |
| draining -> stopped at deadline | `submit_armed`/`uncertain` request; fake clock reaches deadline | No success response; durable recovery marker remains; clients close; gateway close precedes lease release. |
| draining store failure -> stopped | Outcome observed but persistence/flush fails | No client acknowledgement; non-zero exit; restart scan finds the durable `submit_armed`/`uncertain` record. |

### Restart/crash matrix

1. **Crash before durable reserve:** restart finds no recovery record and sends nothing.
2. **Crash after reserve, before `submit_armed`:** restart scans the pre-arm record, performs authoritative reconciliation, and may resume only after the barrier with a new risk decision plus current `LifecycleWritePermit` and `FencedSubmissionPermit`; upstream write count is zero before then.
3. **Crash after `submit_armed`, before transport write callback:** restart transitions the record to `uncertain`, exposes canonical `indeterminate`, reconciles authoritative evidence, and never blind-resubmits.
4. **Crash after exchange acceptance, before durable outcome:** authoritative evidence yields one normalized outcome, persists it, and the exchange observer records exactly one submit across both process instances.
5. **Crash after durable outcome, before client response:** duplicate `(principal_id, request_id)` returns the stored normalized response with no signer or submit call.
6. **Crash during snapshot preparation:** no served-state mutation/checkpoint exists; restart refetches and still performs zero writes before commit.
7. **Crash during recovery transaction commit:** atomic store is either wholly pre-commit or wholly post-commit; both restart paths converge without duplicate outcome or submit.
8. **Restart with an indeterminate client-order key:** exact duplicate gets the persisted canonical indeterminate outcome; ownership conflict is preserved; the entire account writer remains non-ready until authoritative evidence commits a non-indeterminate outcome.
9. **Two processes for one account:** the first writer's current full `FenceToken` may reach serving; the second reports `writer_lease_unavailable`, never signs/submits, and must run full recovery after later acquiring a newer full token. A token with a lower counter in the same epoch remains stale.
10. **Late callback from prior process/generation:** injected stale store/upstream/snapshot events cannot change health, permit validity, or write count.
11. **Restart during drain with store outage:** the prior durable `submit_armed`/`uncertain` record is recovered with canonical `indeterminate`; no client success was sent and no replay occurs.

### Health, backoff, and shutdown contracts

- Status code and JSON are derived from one captured snapshot under a forced state change between provider calls.
- Every `ReadinessReason` serializes to one stable bounded string; priority and array order are deterministic; sensitive fixture values never occur in either body.
- Starting, degraded, and draining are live 200; ready is live/ready 200; stopped is not ready/live. Draining health remains reachable until the final stop action.
- Fake jitter values at -20%, 0%, and +20% produce exact clamped delays; attempt counters reset only after the fake 30-second stability interval.
- Multiple simultaneous retry triggers result in one timer and one in-flight attempt. Drain cancels it; advancing fake time cannot reconnect.
- First signal performs ordered drain once; second signal shortens waiting without reopening or acknowledging unpersisted work.

## Deployment, rollout, and migration

1. Land durable schema/types, normalized outcome/evidence, and single-writer lease support first. The schema migration must be additive and the new binary must successfully open/probe it before any live rollout.
2. Deploy the lifecycle code with live orders disabled but against the production-equivalent durable store and upstream read endpoints. Confirm reason-coded phase progression, recovery duration, lease ownership, zero gateway submissions, and repeated snapshot convergence.
3. Run a single testnet live-order canary. Kill it at every crash-matrix boundary and verify the durable record, normalized duplicate response, exchange order count, and readiness sequence.
4. Deploy exactly one mainnet writer candidate with routing withheld. Do not add a second writer for availability. Wait for `serving`, a committed checkpoint, zero unowned recovery records, and fresh reconciliation before routing authenticated clients.
5. Change routing based on `/ready`, not process start or `/live`. Remove routing on the first 503; alert on reason and duration. Do not kill solely because an external dependency is degraded.
6. Update systemd to remove the one-shot five-second `ExecStartPost` check, use the 45-second stop timeout, and retain `SIGTERM`. Add environment defaults for retry bounds, 30-second freshness, and 25-second drain. Deployment automation owns a finite progress deadline and can stop/rollback a never-ready candidate without ever routing it.
7. Enable production live writes only after restart, lease-conflict, upstream-loss, store-loss, stale-snapshot, and drain exercises pass with exchange submit-count evidence.

No old in-memory deduplication or automatic reconnect-replay path remains as a fallback after cutover. Existing durable records are migrated in place; startup refuses an incompatible schema rather than discarding it.

## Failure and rollback behavior

- A candidate that never becomes ready receives no traffic and performs no exchange writes. Stop it gracefully; reason codes and redacted events identify the failed prerequisite.
- Rollback first removes routing and disables live orders, then drains the candidate. Preserve the durable store and recovery records.
- The prior testnet/dry-run binary is not production-safe for live rollback because it cannot honor the durable recovery barrier. It may be run only with live orders disabled. Restoring live service requires a binary that understands the current durable schema, exclusive writer lease, normalized outcomes, and recovery checkpoint.
- Never roll back the durable schema destructively while recovery records or uncertain outcomes exist. Restore the previous compatible application binary against the preserved store, reacquire a new full `FenceToken`, and repeat full initial reconciliation.
- If the new process loses readiness after routing, the load balancer removes it immediately. Existing sessions drain; no standby may take the lease until the prior holder closes its gateway and releases or expires the lease. The successor still performs full recovery.
- If final store flush or lease release is unconfirmed, exit non-zero and let lease expiry invalidate the old `FenceToken`. A successor must not use that token, including its epoch with an older counter, or bypass the lease wait.

## Acceptance criteria

1. From process start through recovery-checkpoint commit, the client listener is not accepting and fake signer and gateway observers record exactly zero calls for every success and injected-failure path.
2. Readiness returns 200 only in `serving` when configuration, signer, durable store, writer lease, required upstream transports, recovery scan, no unresolved `accepted`/`indeterminate` startup outcome, committed initial checkpoint, and freshness guards are simultaneously valid for one generation.
3. Every non-ready response has a stable reason; status and body come from the same snapshot; health output contains no sensitive identity/request/credential values.
4. Initial reconciliation completes before any `LifecycleWritePermit` is issued. A stale lifecycle generation, full `FenceToken`, transport generation, or snapshot generation cannot sign, arm, enqueue, replay, or restore readiness; a lower `fence_counter` in the current `fence_epoch` is stale. Gateway enqueue requires a current `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`.
5. Every durable startup record has a committed non-indeterminate `PersistedOrderOutcome` before readiness. Owned/scheduled indeterminate records remain recoverable but keep the account writer non-ready. Duplicate durable request/client-order keys never become new exchange attempts.
6. Reconnect reconciliation is fail-closed: missing callback, exception, failure, absent decision, unknown ID, or unresolved evidence produces no replay. Across every crash/restart test, an attempt that may have reached the exchange is submitted at most once.
7. Store, lease, upstream, recovery, reconciliation, and freshness failures each revoke readiness, `LifecycleWritePermit` validity, and `FencedSubmissionPermit` issuance before cleanup; recovery repeats the earliest invalid phase and commits a new checkpoint before serving. A `SubmissionToken` alone is never submission authority.
8. Initial connection retries occur even with no pending client request. Backoff, jitter, freshness, and cancellation are deterministic under injected clock/scheduler sources and bounded under validated production configuration.
9. Only one process per Hyperliquid account can hold the valid current full `FenceToken`. A competing process, or any proof with an older counter in the same epoch, remains 503 and records zero signer/upstream writes and zero durable mutations.
10. Drain ordering is observable: readiness/write gate close first; new accepts and retries stop; accepted work becomes durably terminal or recoverable; upstream closes; writer lease releases; health stops last. No unpersisted success is acknowledged.
11. All state-machine transitions, guard failures, degraded recovery routes, drain deadline routes, and crash boundaries in the test matrices pass with explicit state, health, durable-call, signer-call, and upstream-write assertions.
12. Deployment routing uses `/ready`; the one-shot five-second startup check is removed; stop timeout exceeds drain grace; a never-ready or rolled-back binary cannot receive live traffic or bypass recovery.

## Dependencies

- **Transport security/authentication workstream:** supplies validated `central::PrincipalId` before parsing; connection IDs remain diagnostic only.
- **Identity/durability workstream:** supplies `RequestKey`, `ClientOrderKey`, `FenceToken`, `SubmissionToken`, `RecoveryRecord`, `DurableOrderStore::list_recovery_work(limit)`, atomic recovery transactions, `record_reconciled_outcome`, `uncertain` ownership/scheduling, and schema compatibility.
- **Risk-control workstream:** consumes L's frozen exact account-state feed and committed snapshot generation, retains `submission_unknown` exposure for ambiguous attempts, and places server risk before nonce/signing.
- **Response/state workstream:** supplies `OrderGatewayAdapter::normalize_reconciliation`, `hyperliquid::NormalizedOrderOutcome`, `DurableOutcomeSink::commit`, `PersistedOrderOutcome`, `ReconciliationObservation`, canonical accepted/open/partially-filled/filled/canceled/rejected/indeterminate outcomes, and identical durable/client serialization.
- **Operations/validation workstream:** owns the account lease and `FencedSubmissionPermit`, and consumes lifecycle/reason enums for metrics, alerts, runbooks, readiness polling, deployment progress deadlines, and redacted structured events.
- **Serialized ownership handoffs:** L owns lifecycle/reconciliation/startup-recovery files; I alone integrates `src/app/main.cpp`; P alone edits `deploy/**`; B alone edits `CMakeLists.txt` after all manifests settle.

## Risks and resolved design decisions

| Risk/open decision | Conservative decision |
|---|---|
| Open-orders snapshot alone cannot prove terminal/rejected/filled outcomes | Initial recovery bundle includes authoritative order status/fill and account state. Missing evidence becomes durable uncertain, never inferred as absent or replayable. |
| Upstream reconnect succeeds while account state is stale | Connection and reconciliation are separate guards. Reconnect cannot restore readiness until a fresh checkpoint commits. |
| Store fails after exchange acceptance but before outcome persistence | Do not acknowledge success; durable `submit_armed` remains recovery work, transitions to `uncertain` on restart, and exposes canonical `indeterminate` until authoritative reconciliation resolves it. |
| An indeterminate request blocks writer availability | Persist reconciler owner and next check; preserve duplicate/client-order fencing; remain non-ready until authoritative evidence produces and commits a non-indeterminate outcome. Safety takes precedence over partial account availability. |
| Health state races dependency loss | Serialize dependency events and atomically publish one immutable snapshot; status and JSON consume the same snapshot. |
| Automatic transport retry replays undecided payloads | Remove undecided requeue. Transport reconnect only restores a channel; durable reconciliation decides complete versus uncertain, both without automatic resend. |
| Second writer starts during slow recovery | Acquire/fence the operations-owned account lease before upstream recovery; `LifecycleWritePermit` and `FencedSubmissionPermit` carry the current full `FenceToken`, and a successor repeats recovery after acquiring a newer full token. Both fields are authoritative; an older counter in the same epoch is rejected. |
| Indefinite dependency outage causes restart storms | Remain live but non-ready with bounded retries and alerts. Permanent local configuration/signer errors exit immediately. |
| Shutdown deadline expires during store outage | Never report success; retain the durable `submit_armed`/`uncertain` record, close the gateway before releasing the lease, exit non-zero, and recover without replay on restart. |
| Rollback binary does not understand durable state | It cannot run live. Preserve store and use a schema-compatible recovery-gated binary, or remain dry-run/offline. |
| Parallel workstreams collide in integration files | L freezes lifecycle/recovery contracts; I alone integrates `src/app/main.cpp`; P alone edits deployment; B alone performs final `CMakeLists.txt` registration. |
