# 05 — Typed Response and State Integration

## Objective

Make one typed, canonical outcome pipeline the only runtime path for every order submission, exchange reply, transport failure, timeout, dry-run result, late reply, and reconciliation discovery:

> parse bounded wire data → normalize with the reserved request context → atomically persist the outcome → update the order projection → serialize the persisted outcome → complete the client request

The final implementation must never infer `open` merely because a submission callback reports success, never collapse exchange and transport failures into `upstream_error`, and never build a client response independently of the outcome committed to durable state. The same normalized record must drive durable request replay, order state, client output, reconciliation, logs, and metrics.

## Current repository evidence

1. `SubmitResult` is already typed but is not canonical: it combines `accepted`, optional `Error`, free-form `status` and `reason` strings, `long double` quantities, an optional-by-convention sequence (`0` means absent), and a `FailureCategory` (`include/hyperliquid.hpp:135-155`). The callback currently receives this intermediate type directly (`include/hyperliquid.hpp:158-167`).
2. The public failure taxonomy distinguishes validation, signing, transport boundaries, exchange rejection, malformed response, shutdown, capacity, and unknown (`include/hyperliquid.hpp:47-80`), but the application discards that information and returns the single client error `upstream_error` for failed submissions (`src/app/main.cpp:919-953`) and for outer exceptions (`src/app/main.cpp:955-961`).
3. On any `SubmitResult::ok()`, the application constructs a successful response and directly assigns placement to `OrderStatus::open` or cancellation to `OrderStatus::canceled`; it then applies the event with a synthetic fallback sequence of `1` (`src/app/main.cpp:923-940`). This bypasses `OrderGatewayAdapter` and cannot represent accepted-only, partial, filled, or indeterminate replies.
4. Definitiveness is currently guessed as `result.ok() || !result.status.empty()`, after which the in-memory deduplicator and client-order registry are either completed or released before the client callback (`src/app/main.cpp:920-953`). A free-form nonempty status can therefore become a durable-looking completion even when it is malformed.
5. The dry-run branch emits one response but caches a different generic accepted response (`src/app/main.cpp:887-895`), so replay does not preserve response fidelity and dry-run bypasses exchange normalization.
6. The application correlates requests by transport-local `ClientId` in `RequestKey` and client-order reservations (`src/app/main.cpp:780-807`), rather than the required stable `principal_id` ownership keys.
7. `OrderGatewayAdapter` is documented as the pure exchange-to-state conversion boundary and already exposes overloads for both `transport::ExchangeResponse` and `SubmitResult` (`include/order_gateway_adapter.hpp:70-105`), but the live path does not call it (`src/app/main.cpp:912-953`).
8. Adapter normalization is currently heuristic. `ExchangeResponse` becomes one of accepted/rejected/parse-error/transport-error, with every non-accepted value mapped to rejected (`src/orders/order_gateway_adapter.cpp:44-95`). `SubmitResult` uses case-insensitive substring matches such as `filled`, `full`, `partial`, or `cancel`, and falls back to `open` (`src/orders/order_gateway_adapter.cpp:131-159`). Missing result values are replaced by metadata whenever the value is zero or empty (`src/orders/order_gateway_adapter.cpp:121-129,216-240`), which cannot distinguish a legitimate zero from absence.
9. Adapter event IDs fall back to mutable identifiers and status text when correlation is absent (`src/orders/order_gateway_adapter.cpp:97-120,161-181`). They are not a durable `(principal_id, request_id)` identity.
10. The adapter currently offers a 4096-byte raw-response copy guarded only by size and case-insensitive secret-marker checks (`include/order_gateway_adapter.hpp:74-76,98-105`; `src/orders/order_gateway_adapter.cpp:15-42,245-255`). This is not an allowlist and is unsuitable for production persistence or labels.
11. WebSocket parsing bounds string values to 256 bytes and numeric tokens to 64 bytes (`src/exchange/hyperliquid_ws.cpp:50-52,156-178,194-265`). It extracts only top-level status/correlation/order identifiers/reason/quantities/sequence (`src/exchange/hyperliquid_ws.cpp:704-743`) and accepts only literal `status == "ok"`; explicit error markers become exchange rejection and every other shape becomes malformed (`src/exchange/hyperliquid_ws.cpp:745-757`).
12. The gateway removes a matched pending entry and remembers its numeric ID before it finishes classifying the response, then invokes the callback once (`src/exchange/hyperliquid_ws.cpp:691-760`). Duplicate and unknown IDs are distinguished but only returned to the caller of `handle_response`; they do not alter state (`src/exchange/hyperliquid_ws.cpp:690-696`).
13. A response without a parseable top-level ID yields a malformed result but cannot find or complete a pending request (`src/exchange/hyperliquid_ws.cpp:680-689`). Timeout, shutdown, capacity, and transport failures synthesize typed failures (`src/exchange/hyperliquid_ws.cpp:383-443,774-829`).
14. Completed WebSocket IDs are retained only in a bounded set, without their durable request context (`src/exchange/hyperliquid_ws.cpp:316-320,374-380`). Reconnect reconciliation can suppress retransmission based on in-memory open-order matches (`src/exchange/hyperliquid_ws.cpp:537-573`; `src/app/main.cpp:698-727`), but a suppressed request is not completed through a canonical persisted outcome.
15. `OrderGatewayRequestMetadata` lacks `principal_id`, `request_id`, transport phase, and explicit optionality; quantities and sequence again use zero as absence (`include/order_gateway_adapter.hpp:39-48`). The adapter does carry identifiers and quantities into `OrderEvent` and supplies reconciliation conversion helpers (`src/orders/order_gateway_adapter.cpp:189-240,258-270`).
16. Client action JSON is assembled manually and exposes the legacy top-level fields `ok`, `accepted`, `error`, `field`, `request_id`, `client_order_id`, and `exchange_order_id` (`src/app/main.cpp:186-221`). Error decoration mutates already-serialized JSON to add identifiers (`src/app/main.cpp:283-315`), creating a second response-construction path.

## Scope

- Replace `SubmitResult` as the application-facing completion contract with a canonical typed outcome.
- Parse every matched exchange response into bounded typed wire facts without applying business meaning in the parser.
- Normalize wire facts, transport failures, local pre-submit failures, simulated results, and reconciliation observations through one adapter API.
- Carry stable principal/request ownership, transport correlation, explicit optional quantities, exchange sequence, submission phase, failure category, and stable reason codes.
- Atomically hand normalized outcomes to the durable request/order store before projection or client response.
- Guarantee one gateway completion per transport request and one logical client completion per durable request.
- Define duplicate, malformed, uncorrelated, late, out-of-order, and contradictory response behavior.
- Preserve legacy client fields additively while introducing a versioned structured schema.
- Make reconciliation consume and emit the same outcome type, with monotonic convergence rules.
- Remove direct event construction and all generic `upstream_error` collapse from the live runtime.

## Explicit non-goals

- Changing exchange signing, nonce allocation, asset metadata, or request validation semantics.
- Adding batch-order response semantics; a response containing zero or multiple per-order results for a single-order request is malformed.
- Treating WebSocket delivery as exactly-once network delivery. The guarantee is exactly-once durable effect and at-most-once callback invocation per process; clients obtain effectively-once behavior by replaying `(principal_id, request_id)`.
- Persisting signed payloads, signatures, credentials, complete upstream bodies, or arbitrary exchange error text.
- Allowing multiple active writers for one Hyperliquid account. This plan consumes the operations-owned single-writer account lease and `FencedSubmissionPermit`; it does not implement lease acquisition or fencing.
- Using absent-open-snapshot membership alone as proof of fill, cancellation, or rejection.
- Retaining the heuristic adapter overloads as compatibility shims after cutover.

## Canonical outcome model

### Types

Place the following public types in `include/hyperliquid.hpp`; do not create a parallel model in the application:

```cpp
namespace hyperliquid {

enum class CanonicalOrderOutcome : std::uint8_t {
  accepted,          // exchange acknowledged, resting/execution state not proven
  open,              // explicitly resting with no fill
  partially_filled,  // positive fill and positive remainder
  filled,            // explicitly fully filled
  canceled,          // explicitly canceled
  rejected,          // definitive proof that this command did not create/alter an order
  indeterminate,     // submission may have taken effect; reconciliation is mandatory
};

enum class OutcomeSource : std::uint8_t {
  exchange_response,
  local_pre_submit,
  transport_failure,
  timeout,
  simulation,
  reconciliation,
};

enum class SubmissionPhase : std::uint8_t {
  reserved,       // durable request exists; no network write attempted
  queued,         // transport owns it; no bytes started
  write_started,  // any request bytes may have left the process
  awaiting_reply,
};

enum class OutcomeFailureCategory : std::uint8_t {
  none,
  validation,
  identity,
  reservation,
  risk,
  signing,
  capacity,
  dns,
  tcp,
  tls,
  websocket,
  timeout,
  shutdown,
  exchange_rejection,
  malformed_response,
  correlation,
  persistence,
  reconciliation,
  internal,
};

enum class OutcomeReason : std::uint16_t {
  none,
  acknowledged,
  resting,
  partial_fill,
  full_fill,
  canceled_by_exchange,
  exchange_rejected,
  invalid_request,
  unauthorized_principal,
  duplicate_request,
  ownership_conflict,
  risk_rejected,
  signer_unavailable,
  signing_failed,
  gateway_capacity,
  gateway_shutdown,
  dns_failure,
  tcp_failure,
  tls_failure,
  websocket_failure,
  response_timeout,
  malformed_json,
  missing_transport_id,
  unknown_transport_id,
  correlation_mismatch,
  unsupported_status,
  invalid_identifier,
  invalid_quantity,
  quantity_status_conflict,
  invalid_sequence,
  stale_sequence,
  conflicting_terminal_state,
  persistence_unavailable,
  reconciliation_unresolved,
  internal_error,
};

// Exact, normalized base-asset decimal. The canonical form has no exponent,
// leading '+', trailing fractional zeroes, or negative zero and is <= 64 bytes.
struct DecimalQuantity {
  std::string value;
};

struct OutcomeCorrelation {
  central::PrincipalId principal_id; // stable authenticated identity
  std::string request_id;            // 1..128 bytes; owned by principal
  std::string client_order_id;       // 1..128 bytes; owned by principal
  std::optional<std::string> exchange_order_id; // <=128 bytes
  std::uint64_t transport_id;        // connection/gateway local, never ownership
};

struct OutcomeQuantities {
  std::optional<DecimalQuantity> quantity;
  std::optional<DecimalQuantity> filled;
  std::optional<DecimalQuantity> remaining;
};

struct NormalizedOrderOutcome {
  CanonicalOrderOutcome outcome;
  OutcomeSource source;
  OutcomeFailureCategory failure_category;
  OutcomeReason reason;
  OutcomeCorrelation correlation;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
  SubmissionPhase submission_phase;
  bool retryable;
  bool reconciliation_required;
  bool simulated;
};

struct PersistedOrderOutcome {
  NormalizedOrderOutcome normalized;
  std::uint64_t durable_sequence; // allocated transactionally per account
  std::string response_json;      // canonical serializer output persisted atomically
};

}  // namespace hyperliquid
```

`failure_category == none` and `reason` in `{none, acknowledged, resting, partial_fill, full_fill, canceled_by_exchange}` are required for successful outcomes. `rejected` requires a non-`none` category and means there is definitive proof that no unknown exchange effect remains. `indeterminate` requires `reconciliation_required == true`. `retryable` describes whether the client may submit a *new* request after resolution; it never authorizes reuse of the same `request_id` for a different payload.

Durable request state, canonical outcome, and risk exposure are separate domains. T3 commits durable `submit_armed`; a successfully committed ambiguous T4 moves the durable request to `uncertain` with canonical outcome `indeterminate`, while risk retains maximum exposure as `submission_unknown`. A failed T4 commits none of those outcome changes: the request remains at its pre-existing `submit_armed` barrier until reconciliation can commit an outcome.

`DecimalQuantity` replaces `long double` at every response/state boundary. Parsing must validate digits and scale without binary floating-point conversion. Zero is a value, not absence. The store persists canonical decimal strings; arithmetic checks use the existing asset precision metadata or an exact decimal helper.

### Sequence domains

- `transport_id` correlates a frame only inside one gateway instance and is never an ownership key.
- `exchange_sequence` is optional because Hyperliquid may omit it. When present, it must be positive and is authoritative for observations of the same exchange order and sequence domain.
- `durable_sequence` is always present after commit, monotonically increasing per Hyperliquid account, and totally orders projection application and client replay.
- An absent exchange sequence never becomes `1`. The durable store allocates the durable sequence; the adapter does not synthesize an exchange sequence.

### Status and error mapping table

The parser returns exact bounded wire facts: envelope ID, explicit status token, explicit error marker, identifiers, optional exact quantities, optional sequence, and structural parse errors. It does not use substring matching. The adapter applies this precedence table in order:

| Wire/transport evidence | Additional invariant | Canonical outcome | Category / reason | Reconcile? |
|---|---|---|---|---|
| Local validation, identity, reservation, risk, or signing denial before `write_started` | The durable request proves no bytes were submitted | `rejected` | Exact local category and stable reason | No |
| Capacity or shutdown at `reserved`/`queued` | Gateway proves the write never started | `rejected` | `capacity/gateway_capacity` or `shutdown/gateway_shutdown` | No |
| DNS/TCP/TLS/WebSocket failure before `write_started` | Gateway proves no request bytes left | `rejected` | Matching transport category/reason | No |
| Any transport error, shutdown, or timeout at/after `write_started` | Exchange effect cannot be disproved | `indeterminate` | Exact transport category/reason | Yes |
| Explicit exchange error/rejection object | Correlation matches; response is structurally valid | `rejected` | `exchange_rejection/exchange_rejected`; retain only allowlisted exchange code | No |
| `accepted`, `acknowledged`, or response-level `ok` with no per-order disposition | Correlation matches; no contradictory fields | `accepted` | `none/acknowledged` | Yes |
| Exact disposition `open` or `resting` | Filled is absent or zero; remaining equals quantity when both exist | `open` | `none/resting` | No periodic-only |
| Exact disposition `partial` or `partially_filled` | Filled > 0, remaining > 0, and `filled + remaining == quantity` when quantity exists | `partially_filled` | `none/partial_fill` | No periodic-only |
| Exact disposition `filled` | Filled > 0; remaining is zero when present; filled equals quantity when both exist | `filled` | `none/full_fill` | No |
| Exact disposition `canceled` | Correlation matches; quantities are internally consistent if supplied | `canceled` | `none/canceled_by_exchange` | No |
| Both explicit error and success/disposition | Contradictory response | `indeterminate` | `malformed_response/unsupported_status` | Yes |
| Unknown or missing disposition without explicit rejection | Exchange effect is not proven | `indeterminate` | `malformed_response/unsupported_status` | Yes |
| Invalid, negative, non-finite, overlong, or inconsistent quantity | Matched transport ID | `indeterminate` | `malformed_response/invalid_quantity` or `quantity_status_conflict` | Yes |
| Zero/multiple per-order results for a single-order request | Matched transport ID | `indeterminate` | `malformed_response/malformed_json` | Yes |
| Missing/zero/overflow exchange sequence where the field is present | Matched transport ID | `indeterminate` | `malformed_response/invalid_sequence` | Yes |
| Body request/client/order ID conflicts with reserved context | Envelope transport ID matched | `indeterminate` | `correlation/correlation_mismatch` | Yes and trip readiness |
| Reconciliation proves current order state | Observation passes monotonic transition and identifier checks | `open`, `partially_filled`, `filled`, `canceled`, or `rejected` | Matching success/rejection reason | No once definitive |
| Reconciliation cannot establish a state | All authoritative queries succeeded but evidence is incomplete | `indeterminate` | `reconciliation/reconciliation_unresolved` | Yes; writer remains unready |

For cancel commands, a response-level `ok` without explicit cancel disposition is `accepted`, not `canceled`. For placement, response-level `ok` is `accepted`, not `open`. Quantities may corroborate an explicit disposition but may not invent one. An explicit disposition/quantity contradiction always becomes indeterminate rather than choosing either field.

## Concrete APIs and ownership

### Bounded parser output

Keep the wire parser private to the exchange transport (`src/exchange/hyperliquid_ws.cpp`) and add a typed internal result:

```cpp
struct ParsedExchangeResponse {
  std::uint64_t transport_id;
  std::optional<std::string> disposition;
  bool explicit_rejection;
  std::optional<std::string> exchange_error_code; // allowlist, <=64 bytes
  std::optional<std::string> body_request_id;
  std::optional<std::string> body_client_order_id;
  std::optional<std::string> exchange_order_id;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
};

using ParsedResponse = std::expected<ParsedExchangeResponse, WireParseFailure>;
```

`WireParseFailure` contains only a stable `OutcomeReason` and an optional parsed `transport_id`. No raw body or arbitrary exchange message crosses the parser boundary.

### Adapter normalization

The post-cutover `OrderGatewayAdapter` exposes only these entry points in `include/order_gateway_adapter.hpp`. W2-S adds them without deleting declarations still used by legacy callers; after caller migration W8-I removes the legacy public aliases/`to_event` overloads from its owned header, then W9-S removes their implementation and tests from only its exact files:

```cpp
struct SubmissionContext {
  OutcomeCorrelation correlation;
  OrderGatewayEventKind kind;
  SubmissionPhase phase;
  OutcomeQuantities requested_quantities;
  std::optional<std::uint64_t> last_exchange_sequence;
};

class OrderGatewayAdapter final {
 public:
  static std::expected<NormalizedOrderOutcome, NormalizationInvariantError>
  normalize_exchange(const SubmissionContext&, const ParsedExchangeResponse&);

  static NormalizedOrderOutcome normalize_wire_failure(
      const SubmissionContext&, const WireParseFailure&);

  static NormalizedOrderOutcome normalize_transport_failure(
      const SubmissionContext&, FailureCategory, OutcomeReason);

  static NormalizedOrderOutcome normalize_local_rejection(
      const SubmissionContext&, OutcomeFailureCategory, OutcomeReason);

  static std::expected<NormalizedOrderOutcome, NormalizationInvariantError>
  normalize_reconciliation(const SubmissionContext&,
                           const ReconciliationObservation&);
};
```

The adapter validates exact tokens and invariants, copies missing identifiers only from the immutable reserved context, and refuses mismatches. `NormalizationInvariantError` represents a programmer error before submission (for example, empty reserved principal/request ID); wire contradictions are successful normalization to `indeterminate`, not thrown errors.

### Gateway callback

Change the gateway-facing callback to deliver canonical outcomes, not `SubmitResult`, and make all three independently owned submission proofs mandatory:

```cpp
using NormalizedOutcomeCallback =
    std::function<void(NormalizedOrderOutcome)>;

void HyperliquidWebSocketGateway::submit(
    std::string payload,
    std::string signature,
    SubmissionContext context,
    LifecycleWritePermit lifecycle_permit,
    FencedSubmissionPermit fenced_permit,
    SubmissionToken submission_token,
    NormalizedOutcomeCallback callback);
```

The gateway owns transport ID allocation and phase transitions. At enqueue it validates the readiness-owned `LifecycleWritePermit`, operations-owned `FencedSubmissionPermit`, and durability-owned `SubmissionToken` against the same current account/fence, consumes the one-use proofs, and rejects stale, mismatched, expired, or reused proofs before any write. It inserts the allocated transport ID into its private copy of `SubmissionContext`; the caller cannot choose it. It calls the parser and then `OrderGatewayAdapter` for every matched frame and every synthesized transport result. There is no production submit overload omitting a proof or returning `SubmitResult` after cutover.

### Durable handoff

The identity/durability workstream owns the implementation, while this workstream consumes this exact interface:

```cpp
struct OutcomeCommitError {
  OutcomeFailureCategory category; // persistence or internal
  OutcomeReason reason;             // persistence_unavailable/internal_error
};

class DurableOutcomeSink {
 public:
  using Completion = std::function<void(
      std::expected<PersistedOrderOutcome, OutcomeCommitError>)>;

  virtual ~DurableOutcomeSink() = default;
  virtual void commit(NormalizedOrderOutcome outcome,
                      Completion completion) = 0;
  virtual std::optional<PersistedOrderOutcome> lookup(
      const central::PrincipalId& principal_id,
      std::string_view request_id) = 0;
};
```

`commit` performs one transaction keyed by `(principal_id, request_id)`: validate the reserved payload fingerprint, append/deduplicate the canonical order outcome, allocate `durable_sequence`, complete the request record, update durable client-order ownership keyed by `(principal_id, client_order_id)`, and persist the exact canonical response JSON. Repeating the same normalized outcome returns the existing `PersistedOrderOutcome`; a divergent repeat returns a conflict, trips readiness, and queues reconciliation. No application callback is invoked before successful commit.

If commit is unavailable after a possible submission, T4 has committed nothing: the pre-existing durable request remains `submit_armed`, no durable `uncertain` state or `indeterminate` outcome is fabricated, and risk continues to treat the full reservation as `submission_unknown`. The service stops new admissions, closes the affected client session without fabricating a response, and requires reconciliation plus replay. It must not release either durable key. Reconciliation later commits either `uncertain` with `indeterminate` when authoritative evidence remains incomplete or a definitive outcome.

### Client serializer/router

Create the sole pure serializer in response/state-owned `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp`; the router is only a consumer:

```cpp
std::string serialize_client_outcome(const PersistedOrderOutcome&);
```

The serializer accepts only persisted outcomes. `main.cpp` must not construct action JSON, decorate JSON, translate status, apply a direct `OrderEvent`, or choose deduplication completion. On a completed duplicate request, the router returns `PersistedOrderOutcome::response_json` byte-for-byte.

### Exact ownership table

| Concern | Sole owner | Must not be done by |
|---|---|---|
| JSON framing, bounds, exact token extraction | WebSocket parser | Adapter, store, `main.cpp` |
| Transport ID allocation, pending ownership, phase tracking, proof validation/consumption, one-shot gateway callback | WebSocket gateway consuming `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken` | Router/store; gateway must not mint any proof |
| Lifecycle generation proof | Readiness-owned `LifecycleWritePermit` | Operations, gateway, router |
| Account lease and one-use fence proof | Operations-owned lease and `FencedSubmissionPermit` | Readiness, gateway, durability |
| Durable arm proof | Durability-owned `SubmissionToken`, returned only after `submit_armed` commits | Gateway, readiness, operations |
| Semantic status/error mapping and invariant checks | `OrderGatewayAdapter` | Parser, `main.cpp`, serializer |
| Stable request/client-order ownership | Durable store keyed by principal | Connection ID, gateway |
| Durable sequence, idempotent append, request completion, replay JSON | Durable store | Adapter, in-memory registry |
| Monotonic order projection | State projector consuming committed outcomes | Gateway callback, parser |
| Client compatibility fields and structured schema | `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp`, consuming `PersistedOrderOutcome` | Router, error decorator, gateway, any second serializer |
| Reconciliation observations and query orchestration | Reconciliation coordinator; adapter normalizes each observation | Reconnect retransmission heuristic |
| Redaction and bounded observability fields | Typed parser + observability encoder | Call-site string filtering |

## Exactly-once ordering and response edge rules

### Normal matched response

Before allocating a pending entry or enqueueing payload bytes, the gateway must validate and consume the current `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`. Failure of any proof is a pre-write rejection; no pending entry, transport ID, or upstream write is created.

On the gateway strand/executor, perform these steps without an intervening callback:

1. Parse enough framing to obtain `transport_id`.
2. Find and atomically claim the pending entry; cancel its timeout.
3. Advance its phase to `awaiting_reply` if the write completed.
4. Parse the complete bounded response.
5. Normalize using the claimed immutable `SubmissionContext`.
6. Move the entry into a bounded tombstone containing transport ID, durable request key, client-order ID, phase, completion kind, and expiry.
7. Invoke `NormalizedOutcomeCallback` exactly once.
8. The outcome coordinator calls `DurableOutcomeSink::commit` exactly once.
9. After successful commit, apply the projection idempotently by `durable_sequence`, serialize/use the stored response, then invoke the engine completion exactly once.

A crash after commit but before network delivery is recovered by durable request replay. A callback exception is caught at the gateway boundary, recorded as an internal fault, and never causes a second callback.

### Malformed, duplicate, unknown, and late responses

- **Malformed without a transport ID:** do not guess a pending request and do not invoke any order callback. Increment a bounded protocol-error counter, log only a body hash/size and stable reason, and close/reconnect after three such frames in 60 seconds. Pending requests follow their existing timeout/reconciliation path.
- **Malformed with a matched transport ID:** claim the pending request once and emit `indeterminate/malformed_response/<specific reason>`; persist before responding.
- **Duplicate while tombstone retained:** parse only enough to classify it, increment `gateway_response_duplicate_total`, and never invoke the client callback or mutate the order. If its body hash differs from the first response, trip readiness and enqueue reconciliation.
- **Unknown transport ID:** drop without callback or state mutation, count `gateway_response_unknown_total`, and rate-limit logs. Never bind body-supplied request/client IDs to a request.
- **Late after timeout/transport indeterminate:** use the tombstone to parse and normalize the reply as `OutcomeSource::reconciliation`; append it only if it is a valid monotonic strengthening of the stored outcome. Update the projection and readiness, but never invoke the original client completion a second time. Replays return the original persisted request response plus the latest durable order status through query APIs.
- **After tombstone expiry:** treat the transport ID as unknown. Durable reconciliation, not an untrusted late frame, owns convergence.
- **Correlation mismatch:** transport ID selects the reserved context; body identifiers can only corroborate it. A mismatch emits indeterminate, trips readiness, and cannot transfer ownership.
- **Out-of-order sequence:** equal sequence plus identical normalized content is a duplicate; lower sequence is ignored as stale and counted; equal sequence with different content or a transition between conflicting terminal states trips readiness and reconciliation; greater sequence is accepted only if the transition is allowed.

Tombstone retention is the larger of 15 minutes or `2 × request_timeout`, capped at 65,536 entries. Capacity exhaustion stops admission rather than evicting unresolved tombstones. Completed, fully reconciled tombstones may be evicted oldest-first after the minimum retention.

## Client response schema and compatibility

The canonical serializer emits schema version 2 while preserving existing top-level fields:

```json
{
  "schema_version": 2,
  "ok": true,
  "accepted": true,
  "outcome": "partially_filled",
  "request_id": "request-123",
  "client_order_id": "client-456",
  "exchange_order_id": "789",
  "failure": null,
  "quantities": {
    "quantity": "10",
    "filled": "3.25",
    "remaining": "6.75"
  },
  "sequences": {
    "exchange": 42,
    "durable": 1007,
    "transport": 91
  },
  "reconciliation_required": false,
  "simulated": false
}
```

Compatibility rules:

- Keep `ok`, `accepted`, `request_id`, `client_order_id`, and optional `exchange_order_id` at the top level. Do not reintroduce error decoration.
- `ok` and `accepted` are `true` for `accepted`, `open`, `partially_filled`, `filled`, and `canceled`; they are `false` for `rejected` and `indeterminate`.
- On failure, retain the legacy top-level `error` field, but set it to the stable granular reason token (for example `response_timeout` or `exchange_rejected`), never `upstream_error`. Add `failure: {"category":"timeout","reason":"response_timeout","retryable":false}`. On success, `failure` is `null` and `error` is absent.
- Omit optional identifier/quantity/exchange sequence fields when absent; never encode absence as empty string, numeric zero, or fabricated sequence `1`.
- Quantities are JSON strings to preserve exact decimals. Sequence values are JSON unsigned integers.
- `indeterminate` always has `ok:false`, `accepted:false`, `retryable:false`, and `reconciliation_required:true`. Clients must replay the same request ID or query status; they must not create a replacement order.
- Dry-run uses the same schema with `outcome:"accepted"`, `source:"simulation"`, and `simulated:true`; it is persisted and replayed byte-for-byte. Production readiness remains false when dry-run is configured.
- During one advertised compatibility window, clients that ignore unknown fields continue to work. There is no legacy endpoint and no serializer fork. Removal of legacy top-level fields requires a later explicit protocol version.

## Bounded redaction and observability

Raw exchange bodies, arbitrary upstream `reason` text, payloads, signatures, envelopes, and credentials are never placed in `NormalizedOrderOutcome`, durable state, client JSON, metrics, or normal logs. Remove `bounded_raw_response`; marker-based rejection is not a redaction strategy.

Enforce these limits before allocation/copy across the parser boundary: frame 64 KiB, status/error code 64 bytes, decimal token 64 bytes, principal/request/client/exchange ID 128 bytes each, and at most one single-order result. Reject overlong matched data as indeterminate malformed response. Escape all client-controlled strings in the serializer.

Diagnostic events contain only:

- stable outcome/category/reason tokens;
- `transport_id`, `exchange_sequence`, and `durable_sequence`;
- outcome source and submission phase;
- byte length and SHA-256 body hash for malformed/duplicate comparison;
- keyed hashes of `principal_id`, `request_id`, `client_order_id`, and exchange order ID, rotated under the operations logging key.

No identifier or reason becomes a metric label. Required bounded-cardinality metrics are:

- `order_outcome_total{outcome,source}`;
- `order_failure_total{category,reason,phase}`;
- `gateway_response_total{classification}` where classification is delivered/malformed/duplicate/unknown/late/stale/conflict;
- `outcome_commit_total{result}` and commit latency histogram;
- `order_projection_lag` in durable sequences;
- `indeterminate_orders` gauge per configured account, not principal;
- `reconciliation_transition_total{from,to}`;
- exactly-once violation counters for duplicate callback, divergent durable duplicate, and conflicting terminal state.

Alert and mark the account writer unready on any exactly-once violation, correlation mismatch, persistence failure, projection lag above 100 sequences or 5 seconds, unresolved indeterminate outcome after one reconciliation cycle, or conflicting terminal state.

## Reconciliation convergence

Reconciliation must query authoritative open orders plus order-status/fill/cancel history. An order missing from the open snapshot is unresolved until history proves its terminal state. Every observation becomes a `ReconciliationObservation`, passes through `normalize_reconciliation`, commits through `DurableOutcomeSink`, and updates the projection by durable sequence.

Allowed strengthening transitions are:

- `accepted → open | partially_filled | filled | canceled | rejected`;
- `indeterminate → accepted | open | partially_filled | filled | canceled | rejected`;
- `open → partially_filled | filled | canceled`;
- `partially_filled → partially_filled | filled | canceled` when filled quantity is monotonic;
- identical terminal outcome → itself (idempotent duplicate).

`filled`, `canceled`, and `rejected` never transition to a different terminal state automatically. Conflicts are quarantined, preserve the earlier committed state, and keep readiness false for operator review. `accepted` and `indeterminate` must not survive successful initial reconciliation; if authoritative data is still insufficient, initial reconciliation is not successful and the writer remains unready. Runtime timeouts likewise pause new writes for that account until the request converges.

Reconnect handling may suppress a resend only after reconciliation has committed a definitive or accepted/open outcome for that exact `(principal_id, request_id)` and returned the corresponding persisted record. It must complete the pending coordinator from that record rather than silently dropping the transport ID.

## Ordered implementation slices

The producer/consumer order is mandatory. Slice 1 lands before every canonical-model consumer; Slice 2 lands before gateway and reconciliation-normalization consumers; Slice 3 and the external readiness/operations contract producers land before their state/gateway consumers; Slice 4 consumes Slices 2 and 3 plus the readiness-owned reconciliation contract; serialized integration Slice 6 consumes all prior contracts. An unavailable same-wave API is never described as parallel.

1. **Canonical model and serializer — response/state-owned contract.** W2-S updates `include/hyperliquid.hpp` with the enums/structs above, exact decimal parsing declarations, stable `to_string` functions, and `NormalizedOutcomeCallback`. It creates the sole serializer declaration and definition in `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp`. Legacy `SubmitResult`/`SubmitCallback` declarations remain only until W8-I migrates every public caller; W2-S does not delete them early. Every later slice consumes these contracts, so this producer lands first.
2. **Deterministic normalization — adapter-owned files.** W2-S adds the exact APIs and table above in `include/order_gateway_adapter.hpp` and `src/orders/order_gateway_adapter.cpp`, keeping the new layer pure and allocation-bounded while legacy callers remain. It does not delete compatibility declarations or implementations early. This slice consumes Slice 1 and lands before gateway and reconciliation normalization; W8-I later removes the migrated public aliases/overloads, and W9-S then removes heuristic `to_event` implementations, zero-as-absence fallback, substring matching, synthetic event IDs, raw-response retention, and their tests from only its exact source/test files.
3. **Durable atomic outcome handoff — durability-owned files.** After Slice 1, the identity/durability workstream implements `FenceToken`, `SubmissionToken`, and `DurableOutcomeSink` in its store files, extends durable request/order records with canonical outcome fields and decimal quantities, allocates per-account durable sequences transactionally, and supports idempotent same-value commit/divergent-value conflict. It exports persisted outcomes and the post-`submit_armed` token to Slices 4–6; those consumers do not start against placeholders.
4. **Projection and reconciliation normalization — state-owned files.** After Slices 2 and 3 and the readiness-owned reconciliation contract land, extend `OrderStatus`/records to represent accepted and indeterminate without pretending they are open/rejected; consume only committed outcomes; enforce transition/sequence rules; and implement `OrderGatewayAdapter::normalize_reconciliation` for readiness-produced observations. This slice owns `include/order_state.hpp`, `src/orders/order_state.cpp`, and response/state normalization tests. The readiness workstream remains sole owner of `include/reconciliation.hpp`, query orchestration, recovery checkpoints, and initial convergence.
5. **Bounded WebSocket parser and pending state — transport-owned files.** After Slice 2, durability has produced `SubmissionToken`, readiness has produced `LifecycleWritePermit`, and operations has produced the account lease and `FencedSubmissionPermit`, update the gateway header and `src/exchange/hyperliquid_ws.cpp`: replace loose top-level extraction with `ParsedResponse`, add phase tracking and contextual tombstones, require and consume all three proofs at enqueue, normalize all matched responses/failures through the adapter, and implement duplicate/unknown/late rules. Do not touch durable state or serialize client JSON.
6. **Serialized application/router integration — handoff to integration owner W8-I only.** After Slices 1–5, W8-I alone updates `src/app/main.cpp` and runtime composition to inject the stable authenticated principal, acquire all three proofs in canonical order, submit once, commit once, project once, and use the stored serialized response. After migrating every caller, W8-I removes the public `SubmitResult`/`SubmitCallback` declarations from its owned `include/hyperliquid.hpp` and removes legacy declarations from its other owned public headers. W8-I also deletes `action_response`, `dry_run_response`, `decorate_action_error`, direct `OrderEvent` construction, `upstream_error`, in-memory completion/release decisions, and synthetic sequence fallback. This plan supplies contracts and acceptance criteria but does not claim `src/app/main.cpp`.
7. **Contract tests — owning file producers.** Expand the response, adapter, gateway, client-response, reconnect, and reconciliation contract tests listed below only after their production contracts land. Test helpers may be shared; production files remain disjoint, W8-I owns the runtime integration scenario, and W9-S performs only the post-W8-I cleanup of its exact adapter/serializer tests.
8. **Clean cutover by exact owners.** W8-I completes public caller migration and removes legacy public declarations in its owned headers, including `SubmitResult`/`SubmitCallback` from `include/hyperliquid.hpp`. Only after that cutover, W9-S cleans legacy adapter/serializer implementation and tests in exactly `src/orders/order_gateway_adapter.cpp`, `src/protocol/client_outcome_serializer.cpp`, `tests/order_gateway_adapter_contracts.cpp`, `tests/client_response_contracts.cpp`, and `tests/response_fidelity_contracts.cpp`. W9-S does not edit public headers or runtime files. Search/build validation belongs to the orchestrator, not this planning phase.

## File-impact table

| File or area | Planned impact | Slice / owner | Shared conflict |
|---|---|---|---|
| `include/hyperliquid.hpp` | W2-S adds canonical types, exact quantities, and callback contract while retaining legacy declarations; W8-I removes `SubmitResult`/`SubmitCallback` after migrating every caller | 1 / W2-S, then 6 / W8-I | W8-I solely owns the post-migration public-header cutover |
| `include/client_outcome_serializer.hpp`, `src/protocol/client_outcome_serializer.cpp` | Sole serializer declaration/definition for `PersistedOrderOutcome`; W9-S may clean only the implementation after cutover | 1 / W2-S, then W9-S implementation cleanup | W9-S does not edit the public declaration |
| `include/order_gateway_adapter.hpp` | Sole normalization API; W8-I removes legacy public aliases/overloads at caller cutover | 2 / W2-S, then 6 / W8-I | No post-migration W9-S header edit |
| `src/orders/order_gateway_adapter.cpp` | Exact mapping/invariants; no substrings, floats, or event-ID synthesis; W9-S removes remaining legacy implementation/tests after W8-I cutover | 2 / W2-S, then W9-S cleanup | No public-header ownership |
| Durability-owned store interface/implementation and schema migration | `FenceToken`, post-`submit_armed` `SubmissionToken`, atomic outcome/request/order write, and replay | 3 / durability | Yes: identity and request-dedup schema |
| `include/order_state.hpp`, `src/orders/order_state.cpp` | Accepted/indeterminate projection, exact quantities, durable sequencing | 4 / state | Consumes durability record model |
| Readiness-owned `include/reconciliation.hpp` and coordinator implementation | External producer of observations, query orchestration, recovery checkpoints, and initial convergence; state adapter normalizes observations | Prerequisite to 4 / readiness | No response-state ownership of coordinator files |
| Readiness-owned `include/startup_lifecycle.hpp` | External producer of `LifecycleWritePermit`; gateway is a consumer only | Prerequisite to 5 / readiness | No response-state edits |
| Operations-owned `include/account_lease.hpp` | External producer of account lease and `FencedSubmissionPermit`; readiness and gateway consume them | Prerequisite to 5 / operations | No response-state edits |
| WebSocket gateway header | Canonical callback plus mandatory `SubmissionContext`, `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken` | 5 / transport | Consumes landed model, adapter, readiness, operations, and durability contracts |
| `src/exchange/hyperliquid_ws.cpp` | Typed parser, phase tracking, tombstones, proof-gated enqueue, canonical failure delivery, late/duplicate rules | 5 / transport | No |
| `src/app/main.cpp` | Integration handoff only: wire canonical producers/consumers and delete direct/manual paths | 6 / integration owner I | I is the sole editor |
| `tests/exchange_response_contracts.cpp` | Parser/status/error/quantity/correlation boundaries | 7 / transport tests | No |
| `tests/order_gateway_adapter_contracts.cpp` | Complete canonical mapping and invariants; remove legacy assertions only after W8-I cutover | 7 / W2-S, then W9-S cleanup | No public-header edit by W9-S |
| `tests/exchange_gateway_contracts.cpp` | Three-proof enqueue, one-shot callback, and phase-sensitive failures | 7 / transport tests | Consumes landed permit/token types |
| `tests/response_fidelity_contracts.cpp` | Persisted response byte fidelity and no raw leakage; remove legacy assertions only after W8-I cutover | 7 / W2-S, then W9-S cleanup | No public-header edit by W9-S |
| `tests/client_response_contracts.cpp` | Exact sole-serializer schema v2 plus legacy fields; remove obsolete assertions only after W8-I cutover | 7 / W2-S, then W9-S cleanup | No router serializer fork or public-header edit by W9-S |
| `tests/websocket_lifecycle_contracts.cpp`, `tests/websocket_reconnect_contracts.cpp` | permit expiry, timeout/shutdown/duplicate/late/reconnect behavior | 7 / transport/readiness tests | Consume operations lease contract |
| `tests/reconciliation_contracts.cpp`, `tests/reconnect_reconciliation_contracts.cpp` | transition lattice and initial convergence | 7 / readiness tests | Consume landed response normalizer and durability contract |
| Runtime integration test target containing the central-engine submission scenario | End-to-end permit order, durable-before-response, and replay; requirements handoff only | 7 / integration owner I | Uses identity/durability integration fixture |

## Tests and observable contracts

### Parser and normalization contracts

Table-drive exact wire fixtures so each case asserts the complete canonical record, not only `ok`:

1. A bare response-level `ok` maps to `accepted`, never `open` or `canceled`.
2. Exact open/resting, partial, filled, canceled, and rejected dispositions map to their canonical outcomes.
3. Status matching is exact and case-sensitive according to the documented exchange vocabulary; `partially`, `fulfilled`, `cancelRequested`, empty, and unknown tokens are indeterminate.
4. Explicit error wins over apparent success and yields indeterminate for a contradictory shape; an unambiguous error-only response is rejected.
5. Each `FailureCategory` boundary maps to its distinct category/reason, with pre-write versus post-write cases proving rejected versus indeterminate behavior.
6. Missing, zero, overflow, and nonnumeric transport IDs; malformed JSON; wrong field types; overlong strings/numbers; and single-order cardinality violations exercise correlated and uncorrelated rules.
7. Body request/client/exchange IDs absent, matching, and mismatching prove that reserved context is authoritative and ownership cannot change.
8. Quantity fields cover absence, exact zero, valid decimals, negative, exponent, non-finite, overflow length, excess precision, partial arithmetic mismatch, filled with nonzero remainder, open with positive fill, and canceled with inconsistent totals.
9. Exchange sequence covers absent, valid, zero-present, overflow, duplicate-equal, duplicate-divergent, lower/stale, and higher/valid transition.
10. Every canonical success outcome has `category:none`; every rejected/indeterminate outcome has the required stable category/reason and reconciliation flag.

### Callback and persistence ordering contracts

Use deterministic fake executors/transports/stores:

1. The production gateway API cannot be called without `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`; deterministic fakes prove stale, expired, mismatched, or reused proofs enqueue zero writes and the matching current triple can enqueue exactly once.
2. For accepted, each explicit disposition, explicit rejection, malformed matched response, timeout, DNS, TCP, TLS, WebSocket failure, capacity, shutdown, and reconnect exhaustion, gateway callback count is exactly one.
3. Response racing timeout and shutdown has one winner and one callback; the loser observes the claimed/tombstoned entry.
4. Duplicate identical response, divergent duplicate, unknown ID, malformed uncorrelated frame, and late post-timeout response never invoke the client completion twice.
5. The gateway callback observes that pending ownership moved to a tombstone before callback invocation.
6. The engine completion is not called until durable commit succeeds and projection has consumed its durable sequence.
7. Durable outcome-commit failure produces no fabricated client JSON or committed `indeterminate` outcome, leaves the pre-existing durable request `submit_armed`, retains risk as `submission_unknown`, marks admission unready, and lets reconciliation later commit `uncertain`/`indeterminate` or a definitive outcome for replay.
8. Crash simulation after durable commit but before client completion returns byte-identical stored JSON on replay.
9. Same-value duplicate commit returns the existing durable sequence/response; divergent commit trips the conflict path without overwriting.
10. Concurrent duplicate `(principal_id, request_id)` and `(principal_id, client_order_id)` submissions produce one exchange submission and one durable outcome; different principals do not share ownership.
11. Dry-run follows normalize/commit/project/serialize order and replay is byte-identical; it does not mint or consume live-submission proofs.

### Client response contracts

For all seven outcomes, assert exact JSON types and presence rules:

- legacy `ok`/`accepted` truth table;
- stable granular `error` only on rejected/indeterminate;
- structured `failure` category/reason/retryable parity with the persisted outcome;
- correlation IDs and optional exchange ID;
- exact decimal strings and absent-vs-zero distinction;
- exchange sequence omitted when absent and durable/transport sequences present;
- `reconciliation_required` and `simulated` flags;
- escaping and maximum-size boundaries;
- no `upstream_error`, raw body, arbitrary upstream reason, signature, payload, credential, or secret marker in output;
- duplicate replay is byte-for-byte identical.

### Reconciliation contracts

Exercise every allowed outcome transition and every prohibited regression/conflict. Prove readiness-produced observations strengthen committed accepted/`indeterminate` outcomes through the response-owned normalizer; missing open-order membership alone does not terminalize; filled quantities never decrease; same-sequence identical observations are idempotent; stale observations do not alter projection; conflicting terminals preserve the prior state and make readiness false; reconnect suppression produces a persisted completion rather than a dropped callback; and initial reconciliation cannot report success while durable `submit_armed`/`uncertain` requests or accepted/`indeterminate` outcomes remain unresolved.

### End-to-end integration contracts

Integration owner I runs the central-engine private command path with an authenticated stable principal, durable fake store, fake signer, scripted gateway, and the three real proof types. For each outcome/error boundary, observe canonical permit order, one submission, one commit, correct projection, one schema-v2 response from `client_outcome_serializer`, and byte-identical duplicate replay. Disconnect the originating transport before response and reconnect under a new connection ID to prove ownership and replay remain keyed only by principal/request IDs. Inject a store outage after exchange acceptance to prove no response or outcome is committed, the request remains `submit_armed`, risk remains `submission_unknown`, readiness closes, and reconciliation later commits either `uncertain`/`indeterminate` or a definitive outcome for replay.

## Rollout and migration

1. Add the canonical schema and nullable durable columns/records while old binaries can still read existing rows. Backfill historical completed requests by parsing only the service-generated stored response fields; rows with only generic `upstream_error`, missing quantities, or ambiguous success become durable `uncertain` with canonical `indeterminate/reconciliation_unresolved`, never guessed open/rejected.
2. Deploy parser/adapter shadow classification with no raw-body persistence. Compare old versus canonical classifications using bounded metrics. Any disagreement outside the known bare-`ok`/generic-error cases blocks cutover.
3. Run full account reconciliation and assign durable sequences to backfilled records. The writer remains unready until every `submit_armed`, `uncertain`, or otherwise ambiguous record converges.
4. Enable canonical commit/project/serializer as the authority for testnet and dry-run. Keep legacy top-level response fields additive in the single serializer.
5. Enable canonical authority on mainnet for one single-writer account only after store, signer, upstream, and initial reconciliation readiness are green. Start with zero unresolved outcomes and monitor commit latency, projection lag, duplicates, correlation mismatches, and indeterminate count.
6. Remove shadow comparison and all old runtime constructors/adapter overloads in the same release that makes typed normalization the sole path. No production fallback to direct `open` assignment or generic errors remains.
7. After the compatibility window, retain schema version 2 and legacy top-level fields until an independently versioned client protocol change explicitly removes them.

## Failure and rollback behavior

- Before cutover, rollback is a binary rollback while the additive durable schema remains. Do not reverse or delete outcome columns.
- After a possible live submission under the canonical path, never roll traffic back to a binary that cannot understand `submit_armed`/`uncertain` durable states and accepted/`indeterminate` outcomes. First stop order admission, relinquish the operations-owned account writer lease, drain callbacks, and run reconciliation.
- If reconciliation converges and projection lag is zero, roll back only to the immediately preceding canonical-capable binary. Stored response JSON remains the replay authority.
- If outcome persistence is unavailable after T3, stay unready and preserve the pre-existing `submit_armed` request and `submission_unknown` risk reservation. Do not commit a fabricated `uncertain`/`indeterminate` result, switch to in-memory deduplication, or send a direct response.
- If the parser encounters a new exchange status, classify it indeterminate, pause the account writer, reconcile, and deploy an explicit table entry. Do not enable substring or unknown-success fallback.
- If duplicate/correlation/terminal conflicts occur, preserve the first durable record, quarantine the conflicting evidence by stable hash/metadata, stop new writes for that account, and require operator-reviewed reconciliation.
- If the new client serializer is faulty but durable canonical outcomes are correct, stop admission and deploy a serializer-only canonical-capable rollback; never regenerate prior responses because durable replay must remain byte-identical.

## Production acceptance criteria

Production enablement requires all of the following observable facts:

1. Every gateway completion type enters `OrderGatewayAdapter` and yields one `NormalizedOrderOutcome`; there is no application use of `SubmitResult`, free-form status heuristics, or direct `OrderEvent` construction.
2. The source tree contains no live-order `upstream_error`, direct success-to-open assignment, synthetic exchange sequence `1`, manual action response decorator, or raw-response retention API.
3. All seven canonical outcomes and every category/reason boundary in the mapping table have passing parser, adapter, persistence, sole-serializer, callback, and integration coverage; the only serializer files are `include/client_outcome_serializer.hpp` and `src/protocol/client_outcome_serializer.cpp`.
4. Gateway enqueue requires current `LifecycleWritePermit`, `FencedSubmissionPermit`, and `SubmissionToken`; callbacks are at most once under response/timeout/shutdown races, durable outcome effects are exactly once under duplicates/crashes, and client replay is byte-identical.
5. The durable commit, order projection, and client response share the same canonical outcome and durable sequence, in that order.
6. Stable ownership is `(principal_id, request_id)` and `(principal_id, client_order_id)` across disconnect/reconnect; transport/client connection IDs are absent from durable keys.
7. Malformed uncorrelated, matched malformed, duplicate, unknown, late, stale, divergent, and correlation-mismatched responses exhibit the rules above without ownership transfer or duplicate callback.
8. Client schema version 2 preserves legacy fields additively, exposes granular structured failures, exact quantities, correlations, and sequences, and leaks no raw/signed/credential material.
9. Initial reconciliation resolves all durable `submit_armed`/`uncertain` requests and accepted/`indeterminate` prior outcomes, and runtime reconciliation monotonically converges without treating snapshot absence as terminal proof.
10. Readiness requires validated configuration, signer identity, durable store availability, upstream connectivity, successful initial reconciliation, zero unresolved writer-blocking outcomes, and consumption of the current operations-owned account lease/`FencedSubmissionPermit`; readiness does not own the lease.
11. Mainnet can be disabled without data rollback; stopping admission and reconciling always precede a canonical-capable binary rollback.
12. Operational dashboards and alerts expose bounded outcome, failure, callback, persistence, projection, and reconciliation signals without customer-controlled metric labels.

## Dependencies

- **Identity/durability workstream:** consumes the transport-owned bounded `central::PrincipalId` and this plan's `NormalizedOrderOutcome`/`PersistedOrderOutcome`; it produces durable request and client-order ownership, payload fingerprinting, `FenceToken`, the post-`submit_armed` `SubmissionToken`, `DurableOutcomeSink`, schema migration, and byte-identical replay. Its producers land before gateway and integration consumers.
- **Risk-controls workstream:** produces typed local rejections before signing/submission. This plan consumes its stable category/reason and normalizes it through `normalize_local_rejection`; risk consumes committed outcomes and retains maximum exposure as `submission_unknown` for unresolved submissions.
- **Transport-security workstream:** produces the bounded authenticated `central::PrincipalId` and safe session termination. It consumes persisted response JSON only and must not reinterpret outcomes.
- **Operations/validation workstream:** owns and produces the account lease and one-use `FencedSubmissionPermit`, plus redaction keys, metrics, alerts, canary gates, and rollback procedure. Readiness, durability predicates, gateway, and integration consume its lease/fence contract; response/state consumes only bounded observability interfaces.
- **Readiness/recovery workstream:** produces `LifecycleWritePermit`, owns the initial reconciliation gate and admission closure, and consumes the operations-owned lease/`FencedSubmissionPermit` plus indeterminate/conflict/projection-lag signals defined here. It does not own or mint the lease or fenced permit.
- **Exchange contract:** exact Hyperliquid disposition/error vocabulary must be encoded as explicit parser constants and locked by captured sanitized fixtures before mainnet enablement. Unknown values already have the conservative indeterminate behavior defined here, so this dependency cannot create an unsafe success fallback.

## Risks and resolved decisions

| Risk or decision | Conservative production default |
|---|---|
| Hyperliquid returns response-level `ok` without order disposition | Record `accepted`, require reconciliation; never infer open/canceled |
| Exchange omits quantities or sequence | Preserve absence explicitly; never substitute request values as observed exchange facts or fabricate sequence |
| Decimal precision differs by asset | Preserve canonical decimal strings and validate with asset metadata; never use `long double` in response/state contracts |
| A timeout occurs after bytes may have been written | Atomically commit durable `uncertain` with canonical `indeterminate`, retain `submission_unknown` risk exposure, pause writes, and reconcile before allowing replacement behavior |
| A status is new or structurally contradictory | Indeterminate plus readiness failure; add only an explicit reviewed mapping |
| Store fails after exchange reply | Emit no unpersisted response or fabricated outcome; retain the pre-existing `submit_armed` request and `submission_unknown` risk exposure, stop admission, then reconcile and replay |
| Late response conflicts with durable terminal state | Preserve first terminal record, quarantine hash/metadata, stop writer, operator-reviewed reconciliation |
| Tombstone memory pressure | Bound entries and stop new admission before unresolved correlation is evicted |
| Compatibility consumers depend on top-level fields | Preserve fields additively in one versioned serializer; granular reason replaces generic collapse |
| Raw response is desired for debugging | Store only stable typed fields plus body size/hash; no raw-body escape hatch in production |
| Reconnect discovers an order and suppresses resend | Commit a normalized reconciliation outcome and complete from durable state; never silently drop pending work |
| Multiple writers could reorder transport and exchange sequences | Prohibit them with the operations-owned account writer lease and `FencedSubmissionPermit`; readiness consumes that proof, and no distributed coordination is introduced |

There are no unresolved safety defaults: ambiguity committed through T4 maps durable `uncertain` to canonical `indeterminate`; T4 persistence failure leaves the pre-existing `submit_armed` record unchanged, emits no outcome/response, and closes admission; contradictory evidence blocks readiness rather than guessing a successful order state.
