# Stable identity, durable idempotency, and uncertain-outcome recovery

## Objective

Replace transport-local `client_id` reservation semantics with stable authenticated `principal_id` semantics and replace both process-memory registries with a single transactional order journal. The journal must make `(principal_id, request_id)` a durable request identity, make `(principal_id, client_order_id)` the durable ownership identity, and prevent a placement from being submitted twice after concurrency, disconnect/reconnect, or process restart.

The production flow is fixed:

1. authenticate and obtain a validated `principal_id`;
2. parse and canonicalize the command;
3. atomically reserve durable request identity and, for placement, client-order ownership;
4. obtain and durably record the server risk decision;
5. sign;
6. commit a pre-submit barrier;
7. submit once;
8. normalize the upstream result;
9. atomically persist the normalized outcome and order/risk effects;
10. only then respond.

Safety is preferred over automatic liveness at the network ambiguity boundary: a submission that might have reached Hyperliquid is reconciled and is never blindly resubmitted.

## Current repository evidence

| Current behavior | Repository evidence | Production consequence |
|---|---|---|
| Request identity is a numeric `client_id` plus `request_id`. | `include/request_deduplicator.hpp:15-19` | Identity changes when a client reconnects and has no authentication meaning. |
| The request registry is an `unordered_map` protected by a process-local mutex. | `include/request_deduplicator.hpp:90-106` | Reservations and completions disappear on restart and cannot form a crash barrier. |
| Completed request markers have a five-minute default TTL; in-flight entries never expire implicitly. | `include/request_deduplicator.hpp:41-44`, `include/request_deduplicator.hpp:81-83` | A completed key can become reusable after five minutes, while an abandoned in-memory in-flight key lasts only until process death. |
| A cached response is optional and limited to 4096 bytes. | `include/request_deduplicator.hpp:60-74`, `include/request_deduplicator.hpp:87-94` | A terminal marker can exist without a replayable response. |
| Reservation checks and insertion are atomic only with respect to the in-process mutex. | `src/protocol/request_deduplicator.cpp:54-70` | Concurrency is handled only inside one process lifetime. |
| `release()` erases the reservation, and completed records are physically purged after TTL. | `src/protocol/request_deduplicator.cpp:33-52`, `src/protocol/request_deduplicator.cpp:130-143` | A retry may reuse an identity with no durable evidence of the earlier attempt. |
| Client-order identity is also numeric `client_id` plus `client_order_id`; ownership is held in process-memory maps, including a global `client_order_id -> client_id` owner map. | `include/client_order_registry.hpp:16-24`, `include/client_order_registry.hpp:115-135` | Ownership changes across reconnect and all ownership evidence disappears on restart. |
| The client-order registry releases identities for retryable failures and purges completed identities by TTL. | `include/client_order_registry.hpp:93-101` | An ambiguous upstream attempt can become eligible for another placement. |
| Startup creates fresh request and client-order registries with 4096-entry, five-minute configurations. | `src/app/main.cpp:686-694` | Every process start begins with empty idempotency and ownership state. |
| The private handler receives `central::ClientId`, builds `RequestKey{client_id, request_id}`, and reserves client-order ownership with the same connection ID. | `src/app/main.cpp:731-736`, `src/app/main.cpp:780-807` | Disconnect/reconnect changes both keys even if the same authenticated caller returns. |
| Request and client-order reservations are two separate operations; several failures erase one or both. | `src/app/main.cpp:780-847` | There is no atomic invariant tying a request to its order ownership. |
| A callback treats `ok` or a non-empty upstream status as definitive; otherwise it erases both reservations. | `src/app/main.cpp:919-952` | A lost or ambiguous response can permit a duplicate placement even when the first submission reached the exchange. |
| Completion updates the two in-memory registries separately before responding. | `src/app/main.cpp:945-953` | A crash between updates or before response can produce inconsistent replay behavior. |
| The process marks readiness immediately after starting the listener, without a durable-store or startup-reconciliation gate. | `src/app/main.cpp:974-1008` | Traffic can arrive before old uncertain work has been recovered. |

## Scope

- Consume a transport-authenticated, stable, bounded `principal_id`; connection IDs remain transport-local observability/routing values only.
- Durable request reservation, semantic request fingerprinting, replay, and conflict detection.
- Durable client-order ownership and immutable association to its first placement intent.
- One-account, one-active-writer SQLite journal, schema migration, transaction boundaries, and retention.
- Pre-submit crash barrier, uncertain submission state, restart scan, reconciliation handoff, and retry rules.
- Canonical normalized outcome persistence and bounded/redacted response replay.
- Fail-closed behavior when the store is absent, busy, corrupt, full, or loses durability guarantees.
- Migration from the current in-memory registries and a safe rollback policy.
- Deterministic unit, integration, crash, concurrency, migration, and fault-injection contracts.

## Explicit non-goals

- Distributed writers, distributed nonce allocation, active/active failover, or multi-account transactions. One Hyperliquid account has exactly one active writer.
- Authentication credential design. The transport/security workstream produces the validated `central::PrincipalId` and `AuthenticatedConnection`; this workstream only consumes them.
- Risk-limit policy. The risk workstream decides and maintains exposure; this journal durably binds its decision/reservation to a request.
- Parsing exchange-specific response variants. The response/state workstream is the sole producer of `hyperliquid::NormalizedOrderOutcome`; this journal never defines a parallel outcome DTO, persists a raw upstream body, or interprets exchange variants.
- Automatically resubmitting a request whose earlier network call may have reached Hyperliquid.
- Preserving numeric connection IDs as aliases, migration keys, or fallback identity.
- Storing credentials, tokens, private keys, signatures, complete signed envelopes, or raw upstream responses.

## Identity and validation contract

`central::PrincipalId` is supplied by the authenticated transport context, never by request JSON. It is the validated, non-alias type from `include/authenticated_connection.hpp`: 1..128 printable ASCII bytes satisfying the canonical authentication grammar. Authentication rejects an empty, oversized, non-canonical, control, whitespace, or high-byte value before the private handler runs. A connection may have a transport-local numeric `connection_id` for routing and logs, but no persistence API accepts it.

Other identifier defaults are deliberately bounded:

| Field | Validation | Durable meaning |
|---|---|---|
| `principal_id` | 1..128 bytes, canonical value from authentication | Stable caller/owner; not logged verbatim outside access-controlled audit data. |
| `request_id` | 1..128 bytes, printable canonical UTF-8, no NUL/control bytes | Never-reusable request identity within a principal. |
| `client_order_id` | 1..128 bytes, printable canonical UTF-8, no NUL/control bytes | Never-reusable placement identity within the configured account and owned by one principal. |
| `request_fingerprint` | 32-byte SHA-256 | Hash of canonical operation plus every semantic command field, including `client_order_id`; excludes connection/auth data and JSON formatting. |

A matching request key with a different fingerprint returns `idempotency_conflict` and performs no risk, signing, or upstream work. The response does not reveal the old payload. A `client_order_id` owned by another principal returns `ownership_conflict` without disclosing the owner. The store is bound to one configured network and signer account, so global `client_order_id` uniqueness is account-scoped.

For `place_order`, the reserve transaction creates ownership. For `cancel_order`, `request_id` is the idempotency key and `client_order_id` identifies an already-owned target; cancellation does not create a second order identity. An absent or differently owned target is rejected before signing. This removes the current place/cancel use of the same “reserve a new client order” operation.

## Storage choice and operating defaults

Use SQLite through the repository's C++ persistence layer, with one database file on a durable, single-writer volume. This is the boring fit for one active writer: atomic local transactions, crash recovery, a small operational footprint, and deterministic fault testing. Production configuration rejects `:memory:`, a relative temporary path, network filesystems without documented POSIX locking/durability, and read-only filesystems.

Required open sequence:

1. Create the parent directory as `0700` and the database/sidecar files as `0600` under the service account; the volume must be encrypted at rest. Keep private-action egress denied throughout epoch installation and restore recovery.
2. Acquire and hold a kernel advisory lock on `<db>.writer.lock` for process lifetime. Deployment also enforces one replica and one read-write volume attachment. Failure to acquire the lock is fatal to readiness.
3. Under that lock, open the application database without permitting mutation only far enough to validate its account binding and observe `schema_meta.fence_epoch`. Consume the account-bound local durable monotonic epoch ledger, a separately protected artifact explicitly excluded from application-database backups and restores. Durability allocates an epoch greater than both the ledger value and the observed database epoch, then fsyncs the ledger and its containing directory before SQLite is allowed to mutate. A missing, rolled-back, un-fsyncable, account-mismatched, or non-monotonic ledger fails closed. This is a local single-writer mechanism, not a distributed control plane.
4. Open SQLite for mutation, set `PRAGMA foreign_keys=ON`, `journal_mode=WAL`, `synchronous=FULL`, `busy_timeout=250`, and `wal_autocheckpoint=1000`; read each value back and reject readiness if SQLite did not honor it.
5. Run versioned schema migration in one exclusive transaction, validate `integrity_check`, revalidate the stored network/account fingerprint against the signer, install the allocated ledger value as `schema_meta.fence_epoch`, reset `schema_meta.fence_counter` to zero, and commit. Each later allocation increments and transactionally stores the current counter before returning `FenceToken {fence_epoch, fence_counter}`. The full current token therefore remains transactionally represented in SQLite even though the monotonic epoch source is not restored with SQLite.
6. Run the startup recovery barrier described below before accepting private traffic.

All mutation calls run on one persistence strand/worker and use `BEGIN IMMEDIATE`. SQLite is still the source of concurrency truth; the strand is not the correctness boundary. Reserve allocates an account-scoped `FenceToken {fence_epoch, fence_counter}`, and every later state/audit mutation predicates its `UPDATE` on both values and the current `schema_meta.fence_epoch`; recovery explicitly takes ownership with a new token. D owns the monotonic-ledger consumption semantics, `FenceToken`, its allocation, and its SQLite predicates. O owns the account lease and `FencedSubmissionPermit`; O and P provision/protect the ledger path, exclude it from application-database restore, and execute the operational restore controls, but neither defines nor issues `FenceToken`. This fences stale callbacks and pre-restore process state, but does not make network submission multi-writer safe. A second writer is unsupported even if SQLite could serialize individual transactions, because signing nonce and network submission are outside SQL. No distributed control plane is introduced.

The service exposes store latency, WAL/checkpoint age, bytes, transaction failure class, recovery backlog by state, oldest uncertain age, and fence epoch. It takes online SQLite backups; copying the database file alone while WAL mode is active is prohibited, and application backup tooling must exclude the monotonic epoch ledger.

## Durable schema

Schema version 1 uses UTC Unix milliseconds for persisted time; a monotonic clock remains appropriate for in-process deadlines but cannot define retention across restart. Status values are constrained strings so operator inspection is straightforward.

```sql
CREATE TABLE schema_meta (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  schema_version INTEGER NOT NULL,
  network TEXT NOT NULL,
  signer_account_fingerprint TEXT NOT NULL,
  fence_epoch INTEGER NOT NULL,
  fence_counter INTEGER NOT NULL DEFAULT 0 CHECK (fence_counter >= 0),
  created_at_ms INTEGER NOT NULL,
  migrated_at_ms INTEGER NOT NULL
);

CREATE TABLE requests (
  principal_id TEXT NOT NULL
    CHECK (length(CAST(principal_id AS BLOB)) BETWEEN 1 AND 128),
  request_id TEXT NOT NULL
    CHECK (length(CAST(request_id AS BLOB)) BETWEEN 1 AND 128),
  client_order_id TEXT NOT NULL
    CHECK (length(CAST(client_order_id AS BLOB)) BETWEEN 1 AND 128),
  operation TEXT NOT NULL CHECK (operation IN ('place_order', 'cancel_order')),
  fence_epoch INTEGER NOT NULL,
  fence_counter INTEGER NOT NULL CHECK (fence_counter > 0),
  request_fingerprint BLOB NOT NULL CHECK (length(request_fingerprint) = 32),
  status TEXT NOT NULL CHECK (status IN (
    'reserved', 'risk_approved', 'retryable_pre_submit',
    'submit_armed', 'uncertain',
    'accepted', 'upstream_rejected', 'risk_rejected', 'invalid_rejected')),
  risk_reservation_id TEXT,
  risk_snapshot_version INTEGER,
  action_hash BLOB CHECK (action_hash IS NULL OR length(action_hash) = 32),
  nonce INTEGER,
  attempt_no INTEGER NOT NULL DEFAULT 0 CHECK (attempt_no >= 0),
  outcome_kind TEXT CHECK (outcome_kind IS NULL OR outcome_kind IN (
    'accepted', 'open', 'partially_filled', 'filled', 'canceled',
    'rejected', 'indeterminate')),
  outcome_category TEXT,
  outcome_reason TEXT,
  exact_quantity TEXT,
  exact_filled_quantity TEXT,
  exact_remaining_quantity TEXT,
  exchange_sequence INTEGER,
  submission_phase TEXT,
  outcome_retryable INTEGER CHECK (
    outcome_retryable IS NULL OR outcome_retryable IN (0, 1)),
  reconciliation_required INTEGER CHECK (
    reconciliation_required IS NULL OR reconciliation_required IN (0, 1)),
  durable_sequence INTEGER,
  exchange_order_id TEXT,
  response_json TEXT CHECK (
    response_json IS NULL OR length(CAST(response_json AS BLOB)) <= 4096),
  response_expires_at_ms INTEGER,
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  submit_armed_at_ms INTEGER,
  completed_at_ms INTEGER,
  next_reconcile_at_ms INTEGER,
  reconcile_attempts INTEGER NOT NULL DEFAULT 0,
  reconcile_owner_fence_epoch INTEGER,
  reconcile_claim_until_ms INTEGER,
  PRIMARY KEY (principal_id, request_id)
) WITHOUT ROWID;

CREATE TABLE client_orders (
  principal_id TEXT NOT NULL
    CHECK (length(CAST(principal_id AS BLOB)) BETWEEN 1 AND 128),
  client_order_id TEXT NOT NULL
    CHECK (length(CAST(client_order_id AS BLOB)) BETWEEN 1 AND 128),
  first_request_id TEXT NOT NULL,
  request_fingerprint BLOB NOT NULL CHECK (length(request_fingerprint) = 32),
  status TEXT NOT NULL CHECK (status IN (
    'reserved', 'risk_approved', 'submit_armed', 'uncertain',
    'open', 'rejected', 'canceled', 'filled')),
  exchange_order_id TEXT,
  last_request_id TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (principal_id, client_order_id),
  UNIQUE (client_order_id),
  FOREIGN KEY (principal_id, first_request_id)
    REFERENCES requests(principal_id, request_id)
    DEFERRABLE INITIALLY DEFERRED
) WITHOUT ROWID;

CREATE TABLE reconciliation_evidence (
  evidence_id INTEGER PRIMARY KEY AUTOINCREMENT,
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  source TEXT NOT NULL CHECK (source IN (
    'startup_open_orders', 'startup_order_history',
    'runtime_query', 'operator_resolution')),
  observed_at_ms INTEGER NOT NULL,
  evidence_hash BLOB NOT NULL CHECK (length(evidence_hash) = 32),
  normalized_evidence_json TEXT NOT NULL
    CHECK (length(CAST(normalized_evidence_json AS BLOB)) <= 4096),
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
);

CREATE INDEX requests_recovery_idx
  ON requests(status, next_reconcile_at_ms, principal_id, request_id);
CREATE INDEX client_orders_exchange_idx
  ON client_orders(exchange_order_id) WHERE exchange_order_id IS NOT NULL;
```

The database is dedicated to one network/account pair. `UNIQUE(client_order_id)` enforces account-wide ownership while the primary key preserves the contractual owner identity `(principal_id, client_order_id)`. On a uniqueness conflict, the transaction reads the existing principal and returns same-owner duplicate versus ownership conflict without exposing that principal.

Risk-reservation tables may be added by the risk-controls slice in the same database. Its reservation insert/update must occur in the same transaction as `record_risk_decision`; a second database or “write risk state later” callback is not acceptable because it recreates a crash window.

### Retention

- Request and client-order identity tombstones are retained for the lifetime of the account database. They are never TTL-purged and never reusable. This is what makes the contract durable rather than a longer in-memory cache.
- The canonical structured outcome columns remain with the tombstone. `response_json` is an optimization retained for 30 days by default, configurable only upward in production. After cache expiry, replay deterministically regenerates the same public schema from structured columns; expiry never changes the identity status.
- `reconciliation_evidence` is retained for 365 days, then compacted to its timestamp/source/hash summary. Evidence for unresolved `submit_armed`/`uncertain` work is never deleted.
- WAL checkpointing and database page reclamation are maintenance operations, not identity deletion. Capacity alerts fire at 70%, traffic is made unready at 90%, and a full disk fails closed.
- Archival may copy immutable terminal rows to an audited account archive, but it must leave unique key tombstones in the live database. There is no operator command that deletes one request/order key.

## State machines and retry semantics

### Request state machine

| State | Durable fact | Allowed next states | Same-key retry behavior |
|---|---|---|---|
| `reserved` | Request and required order ownership committed; no upstream submission can have started. | `risk_approved`, `risk_rejected`, `invalid_rejected` | Return `request_in_progress` while owned by a live workflow. After restart, re-run risk before resuming. |
| `risk_approved` | Server risk permit/reservation was atomically bound to the request; no submission started. | `retryable_pre_submit`, `submit_armed` | Resume by revalidating stale risk, then sign. |
| `retryable_pre_submit` | Signing/local construction failed before the submit barrier. | `risk_approved`, `invalid_rejected` | Same request may resume safely after risk revalidation; it is not re-reserved. |
| `submit_armed` | Action fingerprint/nonce/attempt were committed before the network call. The call may or may not have started. | `accepted`, `upstream_rejected`, `uncertain` | Never submit. Return `outcome_uncertain` and enqueue reconciliation. |
| `uncertain` | No definitive normalized outcome exists and submission may have reached upstream. | `accepted`, `upstream_rejected` | Never submit. Replay the canonical uncertain response and reconciliation schedule. |
| `accepted` | Canonical accepted outcome and order/risk effects committed. | none | Replay canonical accepted outcome; no upstream call. |
| `upstream_rejected` | Canonical definitive upstream rejection committed. | none | Replay rejection; caller needs new request and client-order IDs for a new placement intent. |
| `risk_rejected` | Server rejected before signing/submission. | none | Replay rejection; IDs remain tombstoned. |
| `invalid_rejected` | Deterministic local invalidity before signing/submission. | none | Replay rejection; IDs remain tombstoned. |

`submit_armed` is intentionally conservative. A crash after its commit but before the actual socket write is indistinguishable from a crash after the write. Startup changes it to `uncertain` while recording recovery evidence; neither state transitions back to a submit-capable state. Automatic submission after negative “not currently open” evidence is prohibited because propagation delay, immediate fill/cancel, or a lost rejection can make absence non-authoritative. A definitive match by `client_order_id`/exchange ID resolves acceptance. A definitive exchange rejection or an operator resolution backed by audited upstream history resolves rejection. Otherwise the row remains uncertain with a conservative risk hold.

### Client-order state machine

| State | Meaning | Transition source |
|---|---|---|
| `reserved` | Ownership and immutable first intent are committed. | Atomic reserve transaction. |
| `risk_approved` | Durable risk reservation exists. | Risk decision transaction. |
| `submit_armed` | Related placement crossed the pre-submit barrier. | Arm transaction. |
| `uncertain` | Placement may exist; treat maximum requested exposure as live. | Ambiguous result or restart recovery. |
| `open` | Canonical acceptance identifies an active order. | Normalized or reconciled outcome. |
| `filled` / `canceled` | Canonical lifecycle update is definitive. | Order-state/reconciliation transaction. |
| `rejected` | Definitive risk/local/upstream rejection; no order was accepted. | Canonical outcome transaction. |

Ownership never moves to another principal, even after rejection, cancellation, or fill. A new economic intent uses a new `client_order_id`. Updates use compare-and-set expected states, making late callbacks harmless rather than allowing a terminal state to regress.

### Lookup decision table

| Durable lookup | Result | Work permitted |
|---|---|---|
| Request absent, client order absent/owned target valid | `reserved` after atomic insert | Risk may run. |
| Same request key and same fingerprint, terminal | `replay` | Serialize stored normalized outcome only. |
| Same request key and same fingerprint, pre-submit live | `in_progress` or safe recovery resume | No second concurrent workflow. |
| Same request key and same fingerprint, `submit_armed`/`uncertain` | `uncertain` | Reconcile only. |
| Same request key and different fingerprint | `idempotency_conflict` | Nothing. |
| New request key, same placement `client_order_id` and same principal | `client_order_exists` with public status | Nothing; do not create a second request-to-order attempt. |
| New request key, same `client_order_id` and different principal | `ownership_conflict` | Nothing; do not reveal owner/status. |
| Store unavailable before reserve | `service_unavailable` | No risk, signing, nonce allocation, or submission. |

A disconnect never calls `release`, cancels a reservation, or changes durable state. The workflow continues to a durable outcome when possible; its transport completion may be dropped. Reconnection authenticates the same principal and replays by the same request key. Different connections racing the same key are serialized by `BEGIN IMMEDIATE`; exactly one observes `reserved`.

## Transaction boundaries and invariants

### T1 — atomic durable reserve

1. Authentication and bounded parsing occur before opening the transaction; canonicalization computes the fingerprint.
2. `BEGIN IMMEDIATE`.
3. Look up `(principal_id, request_id)`. Return replay/in-progress/uncertain on a matching fingerprint; return conflict on a mismatch.
4. For placement, look up account-wide `client_order_id`. Insert `requests(status='reserved')` and `client_orders(status='reserved')` together when absent. For cancel, validate existing ownership and insert only the request row.
5. On same/different owner conflict, persist a terminal request rejection only when the request key was previously absent, so retry receives the same outcome.
6. Allocate the next monotonically increasing fence counter, persist `{fence_epoch, fence_counter}` on the request, and commit. `ReserveResult` returns that token only after commit. Only a successful commit and matching fence permit server risk evaluation.

**Invariant I1:** no placement can have a risk decision, signature, nonce, or upstream call without a committed request row and order owner. **Invariant I2:** request and placement ownership cannot be partially reserved. **Invariant I2a:** every post-reservation state/audit mutation matches the request `FenceToken {fence_epoch, fence_counter}` and the current account `fence_epoch`; a stale callback changes zero rows.

### T2 — risk decision

The risk service evaluates current server state after T1. In one `BEGIN IMMEDIATE` transaction, predicate on the request's `FenceToken` and current `fence_epoch`, compare-and-set `reserved`, write rejection or `risk_approved`, write `risk_reservation_id` and snapshot version, update the client-order state, and atomically create/release the risk ledger reservation. Commit before signing.

**Invariant I3:** every submit-capable request has a durable risk reservation tied to its request key; every rejection has a replayable canonical reason.

### T3 — sign and pre-submit barrier

Signing happens outside SQL after T2. A local failure records `retryable_pre_submit` or a definitive local rejection under the same fence; it never erases identity. Immediately before network submission, `arm_submission` begins a transaction, predicates on `FenceToken`, compare-and-sets `risk_approved`, records the SHA-256 action hash, nonce, attempt number, and `submit_armed_at_ms`, updates the client order, and commits. It returns a non-copyable durability-owned `SubmissionToken` containing that fence only after commit. Gateway enqueue has no alternate production API and requires this token together with a current readiness-owned `LifecycleWritePermit` and operations-owned `FencedSubmissionPermit`; all three are revalidated at enqueue.

**Invariant I4:** an upstream enqueue is impossible without a committed `submit_armed` barrier and all three distinct proofs: `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`. **Invariant I5:** `attempt_no` for placement is exactly 1; no state reachable from `submit_armed` permits a second token.

### T4 — canonical outcome

The upstream result goes to the response normalizer first. `DurableOutcomeSink::commit` opens one transaction, rejects a stale `hyperliquid::NormalizedOrderOutcome.fence`, compare-and-sets `submit_armed`/`uncertain`, writes the structured outcome and canonical redacted response, transitions the client-order state, promotes/releases the durable risk reservation, and appends reconciliation evidence when applicable. Its completion runs only after commit and supplies the exact `hyperliquid::PersistedOrderOutcome` used for the client response.

If the transport result is ambiguous, persist request status `uncertain` and canonical outcome state `indeterminate`, retain the maximum exposure risk hold, schedule reconciliation, clear readiness, close the private write gate, commit, and respond `outcome_uncertain`. Ownership/scheduling makes recovery safe but does not restore readiness. If this transaction fails, do not send success/rejection to the client; keep readiness false and retry persistence in memory while the process lives. A crash leaves `submit_armed`, which startup recovery safely treats as uncertain.

**Invariant I6:** client-visible accepted/rejected/uncertain outcomes are exactly those committed in durable state. **Invariant I7:** a terminal request and its client-order/risk effects change atomically. **Invariant I8:** callbacks after a terminal compare-and-set are read-only replays, never second mutations.

## Crash-point behavior

| Crash/failure point | Durable state on restart | Required recovery behavior |
|---|---|---|
| Before T1 commit | No row | A retry may reserve; no submission occurred. |
| After T1, before/during risk | `reserved` | Re-run risk from fresh server state; never trust an old in-memory decision. |
| After risk approval, before sign | `risk_approved` | Revalidate risk, sign, and continue; no submission occurred. |
| During signing, before barrier | `risk_approved` or `retryable_pre_submit` | Safe same-key resume after risk revalidation. |
| After barrier, before network write | `submit_armed` | Treat as uncertain; do not resubmit because it is indistinguishable from a completed write. |
| During/after network write, before callback | `submit_armed` | Reconcile; no resubmit. |
| After callback, before/during T4 commit | `submit_armed` | Reconcile; the uncommitted response is not sent/replayed. |
| After T4 commit, before client response | Terminal/`uncertain` with canonical response | Reconnect retry replays from store; no upstream call. |
| During response write | Terminal/`uncertain` | Partial transport output is irrelevant; reconnect retry replays. |
| Store fails before T1/T2/T3 | Prior safe state | Fail closed; no later stage runs. |
| Store fails after upstream start | `submit_armed` | Stop admission, retry T4 while alive, reconcile after restart; never erase/release. |

## C++ interfaces and workstream handoffs

The durability-owned contract lives in `include/durable_order_store.hpp`. Its W3-D contract-only landing is a producer prerequisite for the operations lease and every risk, response, recovery, and integration consumer; those consumers do not land in parallel against an unavailable header. W4 and W5 consume that green interface without editing D-owned files. Only W6-D, dispatched after G5, implements SQLite and the schema behind the frozen interface so deterministic consumer tests can use fakes without invoking SQLite internals. `central::PrincipalId` comes only from `include/authenticated_connection.hpp`, while `hyperliquid::NormalizedOrderOutcome` and `hyperliquid::PersistedOrderOutcome` come only from `include/hyperliquid.hpp`; this header adds no aliases or parallel outcome definitions.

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

struct FenceToken {
  std::uint64_t fence_epoch;
  std::uint64_t fence_counter;
  friend bool operator==(const FenceToken&, const FenceToken&) = default;
};

enum class DurableRequestStatus {
  reserved, risk_approved, retryable_pre_submit, submit_armed, uncertain,
  accepted, upstream_rejected, risk_rejected, invalid_rejected
};

enum class ReserveCode {
  reserved, replay, in_progress, uncertain, idempotency_conflict,
  client_order_exists, ownership_conflict, invalid_identifier, store_unavailable
};

struct ReserveCommand {
  RequestKey request;
  ClientOrderKey client_order;
  Operation operation;
  Sha256Digest request_fingerprint;
};


struct RecoveryRecord {
  RequestKey request;
  ClientOrderKey client_order;
  DurableRequestStatus status;
  Operation operation;
  std::optional<Sha256Digest> action_hash;
  std::uint32_t attempt_no;
  std::optional<std::int64_t> submitted_at_ms;
  std::int64_t next_reconcile_at_ms;
  std::uint32_t reconcile_attempts;
};

class SubmissionToken final {
 public:
  SubmissionToken(const SubmissionToken&) = delete;
  SubmissionToken& operator=(const SubmissionToken&) = delete;
  const RequestKey& request() const noexcept;
  std::uint32_t attempt_no() const noexcept;
  const FenceToken& fence() const noexcept;
 private:
  friend class DurableOrderStore;
  // Constructed only after the submit_armed transaction commits.
};

class DurableOutcomeSink {
 public:
  using Completion =
      std::function<void(StoreResult<hyperliquid::PersistedOrderOutcome>)>;
  virtual ~DurableOutcomeSink() = default;
  virtual void commit(hyperliquid::NormalizedOrderOutcome, Completion) = 0;
};

class DurableOrderStore : public DurableOutcomeSink {
 public:
  ~DurableOrderStore() override = default;
  virtual ReserveResult reserve(const ReserveCommand&) = 0;
  virtual StoreResult record_risk_decision(
      const RequestKey&, const FenceToken&, const RiskDecisionRecord&) = 0;
  virtual ArmResult arm_submission(
      const RequestKey&, const FenceToken&, Sha256Digest action_hash,
      std::uint64_t nonce) = 0;
  // DurableOutcomeSink::commit is the only runtime terminal-outcome write.
  virtual LookupResult lookup(const RequestKey&, Sha256Digest fingerprint) = 0;

  virtual RecoveryPage list_recovery_work(
      const RecoveryCursor&, std::size_t limit) = 0;
  virtual ClaimResult claim_reconciliation(
      const RequestKey&, const FenceToken& expected,
      std::int64_t now_ms, std::int64_t claim_until_ms) = 0;
  virtual StoreResult record_reconciled_outcome(
      const RequestKey&, const FenceToken&,
      const hyperliquid::NormalizedOrderOutcome&,
      const ReconciliationEvidence&) = 0;
  virtual StoreHealth health() const = 0;
};
```

`ReserveResult` includes the committed `FenceToken`; `LookupResult`, claims, and recovery pages return it only to authenticated pipeline/recovery code. These bounded results do not expose SQL rows or raw upstream data. Mutations return typed error classes (`busy`, `io`, `full`, `corrupt`, `account_mismatch`, `stale_fence`, `invalid_transition`) so admission and readiness fail closed. Compare-and-set or fence failures return the current durable decision for idempotent late callbacks but never mutate it.

Handoffs are explicit:

- **Transport/security consumes/provides:** defines validated `central::PrincipalId` and `AuthenticatedConnection { connection_id, principal_id, ... }`. The engine private handler receives the stable principal; only the transport response route retains `connection_id`.
- **Operations consumes/provides:** consumes the durability-owned `FenceToken` contract in its account lease, owns `FencedSubmissionPermit`, and provides the account-lease/restore controls around the non-restored monotonic epoch ledger. D owns the ledger-consumption semantics and advances it under the writer lock before transactionally storing the resulting full current token in SQLite. O never defines, aliases, constructs, or owns `FenceToken` or `SubmissionToken`.
- **Risk controls consumes/provides:** provides `RiskDecisionRecord` and uses the same SQLite transaction boundary for durable exposure reservation. It consumes the terminal `RiskDisposition` from `hyperliquid::NormalizedOrderOutcome` to promote/release exposure atomically.
- **Response normalization consumes/provides:** is the sole producer of `hyperliquid::NormalizedOrderOutcome` with the seven canonical states `accepted/open/partially_filled/filled/canceled/rejected/indeterminate`, stable category/reason, request/client/exchange/transport correlations, exact optional decimal quantities, optional exchange sequence, submission phase, and retry/reconciliation flags. `DurableOrderStore` implements `DurableOutcomeSink::commit(hyperliquid::NormalizedOrderOutcome, Completion)` and returns `hyperliquid::PersistedOrderOutcome`; this commit is atomic with client-order and risk state. Transport correlation is never part of a durable key. The exact returned `response_json` is sent to the client; only `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp` declare and implement its serialization.
- **Startup reconciliation consumes:** pages `list_recovery_work(limit)` in key order, claims each record by replacing its old fence with `FenceToken {fence_epoch, fence_counter}` from the current epoch plus a persisted claim expiry, queries authoritative upstream views by account plus `client_order_id`/exchange ID, and commits through fenced `record_reconciled_outcome`. It never calls submission. Recovery readiness succeeds only after the complete initial page scan and every startup `submit_armed`/`uncertain`/canonical `indeterminate` record, plus any bare canonical `accepted` acknowledgment not yet tied to authoritative order state, resolves to a committed non-indeterminate order outcome.
- **Readiness consumes:** `StoreHealth`, account/schema validation, writer lock, zero unresolved startup recovery records, and recovery-barrier completion. Any loss or new indeterminate runtime outcome makes `/ready` false and closes private admission before signing.

## Response caching and redaction

The normalizer uses a strict allowlist: `ok`, stable `error`/`code`, `accepted`, `request_id`, `client_order_id`, public `exchange_order_id`, order disposition, and a retry directive. It excludes raw upstream body/status text, action JSON, signed envelope, signature, nonce, credentials, token material, principal ID, account internals, stack/error strings, and SQL diagnostics. Error detail is mapped to stable public codes before persistence.

Canonical JSON is serialized once, bounded to 4096 bytes, committed, and then copied to the transport response. The store rejects an oversized/non-canonical response before terminal commit; the normalizer must instead produce bounded structured output. A terminal marker is never downgraded or deleted because response caching failed. After the 30-day response-cache horizon, deterministic serialization from the structured outcome returns the same semantic fields and codes; byte-for-byte ordering is fixed by the serializer contract.

Logs use keyed hashes of `principal_id`, `request_id`, and `client_order_id` for correlation. Access-controlled audit tooling may query raw durable IDs, but neither metrics nor general logs include them.

## Restart recovery and store unavailability

Startup acquires the writer lock, durably advances and fsyncs the non-restored monotonic epoch ledger, opens/migrates/validates the account-bound store, transactionally installs the new `fence_epoch`, marks admission closed, and scans recovery work in deterministic `(status, next_reconcile_at_ms, principal_id, request_id)` pages. `reserved`, `risk_approved`, and `retryable_pre_submit` records are safe pre-submit work; they remain owned and require same-key authenticated resume with fresh risk. Every `submit_armed` record is atomically changed to `uncertain`, retains maximum possible risk exposure, and is scheduled for reconciliation. Existing uncertain records are reclaimed only after their persisted claim expiry or a fence-epoch change. The initial authoritative open-order/history snapshot and all resulting state changes commit before readiness can become true.

Persisted ownership, a conservative risk hold, and a durable next-check/current claim are necessary for safe recovery but are not sufficient for readiness. The private write gate remains closed while any startup request is `submit_armed`/`uncertain`, any canonical outcome is `indeterminate`, or a bare canonical `accepted` acknowledgment lacks an authoritative `open/partially_filled/filled/canceled/rejected` state. If upstream connectivity or history cannot resolve every such row, the service stays live but not ready indefinitely; it never trades around the uncertainty. Startup must not reconstruct work from logs or transport pending queues.

Store error policy:

- Before submit barrier: return stable `service_unavailable`, set readiness false, and perform no risk/sign/submit. Existing identities are not released.
- While arming or enqueueing: absence of any current `LifecycleWritePermit`, `FencedSubmissionPermit`, or committed `SubmissionToken` forbids upstream submission.
- After upstream may have started: retain the normalized result in bounded memory and retry T4 with backoff while alive, set readiness false, reject new private work, and do not report a definitive result before commit. Process loss falls back to durable `submit_armed` recovery.
- `SQLITE_BUSY` beyond 250 ms, `FULL`, `IOERR`, failed checkpoint durability, account mismatch, or corruption all fail closed. Automatic database recreation/rename is prohibited. Corruption recovery restores a verified backup plus WAL and then runs the same reconciliation barrier.
- Read-only queries may continue only if their own data sources are healthy; no private mutation takes a bypass around the journal.

## Ordered implementation slices

The order below follows the authoritative gate ledger. No consumer begins against a same-wave draft, and shared-file conflicts are named rather than hidden.

1. **W1-T — shared identity producer.** Add bounded `central::PrincipalId` and `AuthenticatedConnection` in T-owned authentication headers and engine contracts. Do not add a connection-ID overload to persistence.
2. **W2-S — canonical outcome producer.** Land `hyperliquid::NormalizedOrderOutcome`, `hyperliquid::PersistedOrderOutcome`, the gateway adapter contract, and the sole client serializer in S-owned files. D consumes these qualified types and never creates a parallel outcome DTO.
3. **W3-D — durability contract-only producer.** After G2, land only `include/durable_order_store.hpp` and the surgical migration in `tests/client_identity_contracts.cpp`: typed keys/results/statuses, `FenceToken {fence_epoch, fence_counter}`, `SubmissionToken`, transition/fingerprint contracts, abstract store/outcome/recovery interfaces, and the restore-safe epoch-ledger contract. G3 must be green before any durable-interface consumer starts. W3-D contains no `src/persistence/**`, SQLite implementation, schema migration, local `PrincipalId` alias, lease implementation, or parallel outcome DTO.
4. **W4-R/L/S/O — first consumers of the green W3-D interface.** From G3, R lands the stateful risk evaluator contract, L lands exact account-feed/reconciliation/health contracts, S lands committed-order projection, and O lands the account lease and operations-owned `FencedSubmissionPermit`. They may proceed in parallel because they consume only the frozen D contract; none edits D files, implements store transactions, or edits schema.
5. **W5-R/T/O — second consumers of green contracts.** From G4, R lands the exact risk snapshot adapter, T lands the consolidated gateway requiring all three submission proofs, and O lands the typed audit participant contract. They consume the W3-D and W4 interfaces with fakes where a store is needed. They do not implement SQLite, edit schema, or depend on a same-wave D implementation.
6. **W6-D — SQLite store, schema, and restore-safe fencing implementation.** Dispatch only after G5, when the W3-D/W4/W5 contracts are green. D alone implements `src/persistence/sqlite_order_store.cpp`, `src/persistence/sqlite_schema.cpp`, and the D-owned persistence/fault/restart contract tests. This slice implements account binding, PRAGMAs/WAL/writer lock, additive schema, T1–T4 transactions and participants, tombstones, recovery pages/claims/checkpoints, health/fault hooks, monotonic epoch-ledger consumption, and the full-token SQLite mirror. W6-O telemetry may run in parallel because it targets the already-green interfaces and does not consume the same-wave SQLite implementation.
7. **W7-L — startup recovery integration.** After G6, consume the frozen W5-T gateway and green W6-D store in `src/runtime/startup_recovery.cpp` and its focused contract test; do not edit schema or gateway internals.
8. **W8-I — serialized runtime and public-caller cutover.** I alone composes the canonical flow in runtime, health, engine, public headers, and `src/app/main.cpp`: reserve → risk → permits → arm token → submit → normalize → record → project → respond. Make disconnect transport-only and pass all three proofs to gateway enqueue.
9. **W9-D/S/P — obsolete-path deletion and sole deployment integration.** After W8-I migrates every caller, D deletes the two obsolete in-memory identity paths, S deletes legacy response remnants, and P alone provisions the DB/lock/epoch-ledger paths, encrypted storage, one replica, backup/restore exclusions, alerts, and private-writer egress.
10. **W10-O — operations and release validation.** After W9-P freezes the deployment assets, O supplies backup/restore, testnet, chaos, workflow, and runbook evidence against those exact names without editing deployment files.
11. **W11-B — final build integration.** B alone edits `CMakeLists.txt` after every add/delete manifest settles: link SQLite, register the final source/tests once, and remove deleted sources.

## File-impact table

| File(s) | Planned impact | Authoritative assignment / conflict |
|---|---|---|
| `include/authenticated_connection.hpp` and T-owned authentication/engine contract files | Canonical bounded `central::PrincipalId`; no persistence logic. | W1-T producer. |
| `include/hyperliquid.hpp`, `include/order_gateway_adapter.hpp`, `src/orders/order_gateway_adapter.cpp`, `include/client_outcome_serializer.hpp`, `src/protocol/client_outcome_serializer.cpp` | Canonical outcome, gateway adapter contract, and sole redacted client serializer. | W2-S producer; green before W3-D consumes the qualified model. |
| `include/durable_order_store.hpp`, `tests/client_identity_contracts.cpp` | Canonical keys, states, DTOs, store/recovery API, `FenceToken`, `SubmissionToken`, epoch-ledger contract, and surgical durable registry-case test migration. | W3-D contract-only producer; frozen and green before W4/W5 consumers. No SQLite or schema implementation. |
| O-owned account lease files | Account lease consumes D-owned `FenceToken`; O owns `FencedSubmissionPermit` and uses fakes for the abstract transaction/token contract in focused tests. | W4-O consumer after G3; no SQLite implementation or durable token/schema ownership. |
| R-owned risk files | Consume durable reservation interfaces and define the risk transaction-participant requirements. | W4-R and W5-R consumers; schema requirements are handed to W6-D. |
| L-owned account-state/reconciliation/health files | Define exact feed, recovery classification/checkpoint inputs, and truthful health contracts against the abstract store. | W4-L consumer; no store/schema implementation. |
| S-owned order projection files | Consume committed durable outcomes and define projection behavior. | W4-S consumer; no store/schema implementation. |
| T-owned consolidated gateway files | Require `LifecycleWritePermit`, `FencedSubmissionPermit`, and committed `SubmissionToken` at enqueue and preserve submission context for reconciliation. | W5-T consumer after G4; no durable commit or schema editing. |
| O-owned audit files | Define typed transactional audit-participant hooks and redacted correlation. | W5-O consumer after G4; no schema editing. |
| `src/persistence/sqlite_order_store.cpp`, `src/persistence/sqlite_schema.cpp`, `tests/durable_order_store_contracts.cpp`, `tests/sqlite_order_store_contracts.cpp`, `tests/durable_order_store_fault_contracts.cpp`, `tests/durable_order_store_restart_contracts.cpp` | SQLite open/configuration/schema, epoch-ledger consumption, full-token mirror, and all T1–T4 transaction implementations and focused tests. | W6-D only, dispatched after G5 against frozen W3-D/W4/W5 contracts. |
| `src/runtime/startup_recovery.cpp`, `tests/startup_recovery_contracts.cpp` | Paged recovery, claims, authoritative resolution, startup barrier, and crash harness. | W7-L after green W6-D; no schema editing. |
| `src/app/main.cpp` and I-owned runtime/public cutover files | Replace numeric keys, both registries, release semantics, callback heuristics, and unconditional readiness with the full durable flow and all three proofs. | W8-I serialized integration only. |
| `include/request_deduplicator.hpp`, `src/protocol/request_deduplicator.cpp`, `include/client_order_registry.hpp`, `src/orders/client_order_registry.cpp`, `tests/request_deduplicator_contracts.cpp` | Delete after all callers migrate; no compatibility overload or in-memory fallback. | W9-D deletion. |
| Deployment/configuration files | Persistent DB/lock/epoch-ledger paths, one replica, volume, backup exclusion, and alerts. | W9-P-only deployment integration. |
| `CMakeLists.txt` | Link SQLite, register settled files/tests once, and remove obsolete sources. | W11-B-only final build integration. |

## Deterministic tests and observable contracts

Tests use a temporary real SQLite file, a controllable wall clock, a barrier-controlled fake upstream that counts submit invocations, a deterministic normalizer, and named failpoints. A “restart” destroys all service/store objects, closes SQLite, reopens the same file, and executes the real recovery barrier. Tests never infer correctness only from internal state; they assert durable rows, public decisions, and upstream invocation counts.

### Identity, ownership, and concurrency

1. Two connections authenticated as the same principal send identical `(request_id, fingerprint)` concurrently. Exactly one reserve result is `reserved`; the other is `in_progress` or replay, and upstream placement count is exactly one.
2. The same request reconnects under the same principal after terminal commit. The canonical outcome is replayed and upstream count remains one.
3. The same transport connection claims a different payload `principal_id`. Payload identity is ignored/rejected by parsing; durable rows use authenticated identity only.
4. Same `(principal_id, request_id)` with a different fingerprint returns `idempotency_conflict`; no risk/sign/submit call occurs.
5. Two principals race the same `client_order_id`. Exactly one ownership row commits; the loser receives `ownership_conflict`, cannot observe the winner, and upstream count is at most one.
6. The same principal uses a new request ID for an existing client order. It receives `client_order_exists`; no second placement occurs.
7. A cancel request can mutate only an order owned by the authenticated principal and does not reserve a new client-order identity.
8. Boundary tests accept 1-byte and 128-byte `request_id` and `client_order_id` values and reject empty, 129-byte, control-bearing, or non-canonical values before SQL. Direct insert tests prove the `requests.client_order_id` and `client_orders.client_order_id` `CHECK` constraints also reject values above 128 bytes.

### Crash and ambiguity matrix

Inject process death at each boundary: before/after T1 commit, after risk commit, before/after arm commit, before socket write, after fake upstream accepts but before callback, after callback but before T4 commit, after T4 commit but before response, and during response write.

Observable contracts:

- Restarts before arm may resume only the same durable request after fresh risk; upstream count eventually equals one.
- Restarts at/after arm never invoke submit again. When the fake exchange reports the accepted `client_order_id`, reconciliation commits acceptance and the retry replays it; total upstream placement count remains exactly one.
- If the arm commit happened but the fake call never started, recovery remains uncertain rather than submitting; total count remains zero until audited operator resolution. This is the deliberate safety tradeoff.
- A crash after terminal commit but before response replays the exact canonical semantic outcome after reconnect; total count remains one.
- A delayed duplicate callback after reconciliation/terminal commit cannot regress state, change risk twice, or send another upstream request.

### Store fault injection

At every SQL prepare/step/commit used by reserve, risk, arm, outcome, claim, and migration, inject deterministic `BUSY`, `FULL`, `IOERR`, and corruption/account-mismatch errors.

- Before a committed arm token, upstream count is zero and readiness/private admission are false.
- After the upstream fake has accepted, an outcome-commit failure sends no definitive client response, leaves `submit_armed`, and restart reconciliation produces one durable outcome without another submit.
- A failed reserve transaction leaves neither request nor client-order rows.
- A failed outcome transaction changes neither request, order, nor risk disposition.
- Lock contention from a second process/store instance prevents its readiness and submission.
- After advancing and fsyncing the non-restored epoch ledger and transactionally installing the new `fence_epoch`, every old `FenceToken {fence_epoch, fence_counter}` fails with `stale_fence`; delayed risk, outcome, audit, and reconciliation callbacks change zero rows and emit no response. A claimed recovery row receives a new counter in the current epoch before mutation.
- Reopening after WAL crash yields either the whole transaction or none; never a partial request/order pair.

### Replay, retention, and redaction

- Terminal replay before cache expiry returns the committed canonical JSON.
- After expiring/deleting only `response_json`, replay regenerates identical semantic fields/status from structured columns and still performs zero upstream calls.
- Advancing time by years never deletes request/order key tombstones or allows reuse; only permitted response/evidence compaction occurs.
- Oversized or raw upstream error text is normalized to a bounded stable code. Searching database, WAL, logs, and replay output finds no token, private key, signature, signed envelope, raw upstream body, nonce, or principal in general logs.

### Recovery and migration

- Recovery pagination across page boundaries visits every eligible key exactly once per scan and safely reclaims an expired/old-writer claim.
- Readiness stays false until schema/account/store validation, the initial authoritative scan commit, and resolution of every startup uncertain/indeterminate or bare-accepted recovery row to a committed non-indeterminate order outcome. Upstream scan failure keeps it false.
- An unresolved uncertain order retains maximum exposure and a persisted next-check/current claim, remains non-submittable, and keeps readiness/private writes false.
- Importing legacy observed client orders creates permanent ownership tombstones under the configured legacy principal and prevents placement with those IDs.
- Migration interruption rolls back the schema version transaction; restart either sees the old complete version or the new complete version.
- Restoring a backup scans uniqueness/tombstone invariants, excludes the authoritative epoch ledger from restore, durably advances/fsyncs that ledger before any restored-database mutation, transactionally installs the new `fence_epoch`, and reconciles the complete recovery-point-objective interval from the backup timestamp through the latest authoritative upstream history; any uncovered interval keeps readiness false.

The headline production test runs a real service pipeline with a temporary durable database: authenticate principal A, block the fake upstream after accepting a placement, disconnect, kill the process before callback persistence, reopen, reconcile by `client_order_id`, reconnect under principal A, and retry the same request. It must return accepted with total placement submit count **exactly one**. Repeat with process death after outcome commit and with two simultaneous reconnects.

## Migration and rollout

1. Add schema/store/normalizer/recovery code dark, while current live-order admission remains disabled. Create backups and exercise restore/reconciliation against a staging account.
2. Require a maintenance window. Stop new private admission, drain callbacks, close the old writer, and acquire the new writer lock. No old and new live-order writers overlap.
3. The current registries have no durable export and use transport-local numeric owners, so their rows cannot be treated as authoritative after stop. There are only two allowed migration paths:
   - If the predecessor has never enabled live orders for this account, verify that operational fact and an authoritative upstream reconciliation, then initialize an empty account-bound database.
   - If it has ever enabled live orders, require one explicitly configured `legacy_principal_id` representing the predecessor's shared credential, query authoritative open orders plus the retained account order history, and seed every observed `client_order_id` as an immutable ownership tombstone before readiness. If all prior traffic cannot be attributed to that sole principal or the history horizon cannot cover the prior live interval, abort cutover rather than guess.
4. Prior request IDs are not recoverable from exchange state. For an account with predecessor live traffic, require a new server-configured request-ID namespace epoch at cutover and reject old/unscoped request-ID format. Client-order IDs remain protected by imported tombstones. Record the epoch and import evidence in the migration audit.
5. Run schema/account validation and the full startup recovery barrier. Keep live-order admission disabled until store health, signer identity, upstream connectivity, and reconciliation are all ready.
6. Canary one account with one active writer. Require both the account-scoped writer lock/lease and infrastructure egress fencing so only that writer can reach the Hyperliquid private endpoint. Exercise replay/reconnect/crash drills, monitor oldest uncertain/backlog/transaction latency/checkpoint age, then enable normal production traffic.
7. Remove old registry code and any ability to start production without a durable path. There is no runtime feature flag that falls back to memory.

## Rollback and failure behavior

A code rollback after the new writer has submitted live orders may run only in read-only/dry-run mode. The old binary cannot read durable identities and therefore must not regain live-order capability. Restoring live service means fixing/rolling forward the durable binary, opening the same database, and completing reconciliation. A rollback to the old live in-memory path is permitted only when audit proves the new writer submitted zero actions; otherwise it is blocked operationally.

A database rollback uses a verified online backup plus its consistent WAL state, never a file copy from a running writer. The separately protected monotonic epoch ledger is never restored from that backup. Under the writer lock, durability consumes it by advancing and fsyncing a new `fence_epoch` before any mutation of the restored database, then transactionally installs that epoch in SQLite, scans request/client-order uniqueness and tombstone invariants, and reconciles the complete recovery-point-objective interval from the backup boundary through current authoritative upstream history before readiness. Missing history, an interval gap, a uniqueness violation, an epoch-ledger failure, or unresolved account identity keeps the service unready. Operators may mark an uncertain row accepted/rejected only through an audited, fenced command that records normalized evidence; they cannot delete/release the key or cause resubmission.

## Production acceptance criteria

The work is complete only when all of the following are demonstrated:

1. No persistence or order pipeline API accepts `central::ClientId`/`uint64_t client_id`; the validated non-alias `central::PrincipalId` is used for both durable keys, and connection IDs remain transport-local. `request_id` and `client_order_id` validation and both relevant SQL `CHECK` constraints enforce 1..128 printable bytes.
2. A single transaction atomically reserves request identity and placement ownership; schema constraints and concurrent tests prove no partial pair and no cross-principal ownership takeover.
3. Every gateway enqueue requires the current `LifecycleWritePermit`, operations-owned `FencedSubmissionPermit`, and durability-owned `SubmissionToken` returned only after a durable `submit_armed` commit; placement `attempt_no` cannot exceed one.
4. Ambiguous calls and every crash at/after the arm barrier are never automatically resubmitted. Reconciliation or audited resolution is the only exit from uncertainty.
5. Canonical `hyperliquid::NormalizedOrderOutcome` is committed through `DurableOutcomeSink`; request, client-order, and risk state change atomically before the returned `hyperliquid::PersistedOrderOutcome.response_json` is sent through the sole client serializer.
6. Reconnect and restart tests—including crash after upstream acceptance and before callback persistence—prove total placement submit count exactly one and replay the stored accepted result.
7. Request/order identity tombstones survive response TTL, process restart, long clock advancement, WAL recovery, and service upgrade; no background purge permits identity reuse.
8. Store lock/config/schema/account/integrity, the protected non-restored monotonic epoch ledger, current `FenceToken {fence_epoch, fence_counter}`, zero unresolved startup uncertain/indeterminate or bare-accepted recovery rows, and the completed initial reconciliation gate readiness. Restore advances/fsyncs the ledger before any restored-database mutation and stores the new current epoch transactionally in SQLite. A new runtime indeterminate outcome closes private writes. Store unavailability before submit yields zero submissions; failure after possible submit closes admission and recovers without duplicate placement. Tests prove every stale-fence state/audit mutation is a no-op.
9. Response/database/WAL/log inspection proves the redaction allowlist and 4096-byte bound; credentials, signatures, signed actions, raw upstream responses, and general-log principal IDs are absent.
10. Only one active writer can become ready for and reach the private upstream endpoint for the configured Hyperliquid account. A second instance demonstrably fails its account-scoped writer lock/lease, readiness, and infrastructure egress fence.
11. Legacy migration follows one of the two explicit paths, records its evidence, and never guesses a principal. Rollback cannot activate the old live in-memory writer after any new submission.
12. `RequestDeduplicator`, `ClientOrderRegistry`, release-on-ambiguity logic, numeric-key overloads, obsolete tests, and production in-memory fallback are removed after all callers migrate.

## Dependencies

- Transport/security: authenticated 1..128-byte `central::PrincipalId` and engine handler context land first.
- Response/state: stable `hyperliquid::NormalizedOrderOutcome`, seven canonical states, stable category/reason, exact optional quantities/sequence, ambiguity classification, and the sole bounded serializer land before the D interface consumes them.
- Durability producer timing: after T/S producers, W3-D lands only `include/durable_order_store.hpp` and the surgical client-identity contract-test migration. G3 then gates the W4 consumers, G4 gates the W5 consumers, and only after all consumer contracts and the gateway are green at G5 does W6-D land the SQLite implementation, schema, epoch-ledger consumption, and focused persistence/fault/restart tests. D remains sole owner of `FenceToken`, `SubmissionToken`, durable interfaces, schema, store, and epoch-ledger consumption semantics.
- Risk controls: W4-R and W5-R define and consume durable risk reservation and transaction-participant requirements, including conservative exposure treatment for uncertain orders; W6-D alone applies their schema changes after G5.
- Startup/readiness/reconciliation: authoritative account snapshot/history queries, recovery barrier, persisted claims, health integration, and `LifecycleWritePermit`.
- Operations: account lease and `FencedSubmissionPermit`; SQLite package, epoch-ledger protection and restore exclusion, encrypted single-writer volume requirements, file permissions/locking, backup/restore evidence, and capacity alerts. O consumes rather than owns `FenceToken`.
- Upstream capability: reconciliation must correlate by `client_order_id` and/or returned exchange order ID. If the account history cannot authoritatively resolve an ambiguity, the safe final state is persistent uncertainty, not resubmission.

## Risks and decided defaults

| Risk/open decision | Conservative decision |
|---|---|
| Network call cannot be atomically committed with SQLite. | Commit `submit_armed` first; ambiguity never resubmits. This may strand a request that crashed before socket write, but prevents duplicate placement. |
| A negative open-order snapshot may miss an immediate fill/cancel or propagation delay. | Absence alone is not definitive rejection; retain uncertainty and maximum exposure until authoritative history/operator evidence. |
| SQLite single-writer does not fence two hosts around nonce/network calls. | One replica plus shared-volume advisory lock is mandatory. Multi-writer/failover is out of scope until distributed fencing and nonce coordination exist. |
| Permanent identity tombstones grow over time. | Keep compact key/fingerprint/status rows indefinitely, expire only cached JSON/evidence detail, monitor capacity, and scale volume. Safety wins over key reuse. |
| Existing numeric owners cannot map reliably to stable principals. | Empty migration only for accounts proven never live; otherwise one explicit legacy principal plus authoritative import, or abort. |
| Store outage after upstream acceptance delays client response. | Do not answer definitively until durable commit; stop admission and reconcile after recovery. |
| Cached response may contain sensitive/raw data. | Persist only allowlisted canonical normalized JSON; no raw upstream response or signed material. |
| `src/app/main.cpp` must integrate several plans. | Treat it as a serialized integration hotspot after identity, risk, response, store, and recovery contracts freeze; do not let parallel agents independently patch it. |
