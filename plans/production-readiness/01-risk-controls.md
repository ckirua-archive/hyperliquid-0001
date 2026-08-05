# Server-side pre-trade risk controls

## Objective

Put a transport-independent, deterministic, fail-closed risk decision between durable request reservation and signing for every exposure-changing command. The service must reject an order before any nonce is allocated or payload is signed when the order violates a static policy, relies on unavailable or stale state, exceeds an account/position/exposure budget, or the runtime kill switch is engaged. The same canonical `RiskRejection` must be durably recorded, emitted as an audit event, counted in metrics, and normalized into the client response.

The production order path is:

1. authenticate and validate a `central::PrincipalId`;
2. parse and structurally validate the command;
3. durably reserve `(principal_id, request_id)` and claim `(principal_id, client_order_id)` using that canonical principal value;
4. construct one canonical intent and atomically run `RiskService::evaluate_and_reserve`;
5. durably record the allow/reject decision;
6. only for an allow, allocate a nonce, sign, and submit;
7. normalize the upstream result;
8. durably apply the normalized outcome and release, retain, or reconcile the risk reservation;
9. return the same normalized outcome to the client.

No transport connection identifier is an ownership or risk key. The service supports only one active writer for a Hyperliquid account; that restriction remains an invariant until nonce allocation, submission ordering, durable reservations, and reconciliation are designed as a distributed protocol.

## Current repository evidence

- The public order model keeps `price` and `size` as strings specifically to avoid lossy binary floating-point round trips, but contains no server-side risk result or policy interface (`include/hyperliquid.hpp:12-20`). Amend and batch request types already exist in the public model (`include/hyperliquid.hpp:28-45`).
- Current structural validation accepts positive ordinary decimal strings and rejects exponent, NaN, infinity, signs, repeated dots, and zero, but it does not bound digit count or compute notional (`src/exchange/hyperliquid.cpp:41-65`, `src/exchange/hyperliquid.cpp:96-118`).
- The router parses `asset`, `is_buy`, `price`, `size`, optional `reduce_only`, and optional time-in-force into `OrderRequest` (`src/protocol/command_router.cpp:374-434`). It recognizes place, cancel, amend, batch-place, and batch-cancel (`src/protocol/command_router.cpp:301-319`) and constructs amend/batch objects (`src/protocol/command_router.cpp:526-609`).
- Identity fields accepted by the router are printable strings of at most 256 bytes (`src/protocol/command_router.cpp:322-341`). They are request fields, not authenticated principal identity.
- The runtime handler routes a command and then permits only place or cancel to continue; other parsed write kinds currently return their router response without submission (`src/app/main.cpp:748-760`). Therefore amend and batch behavior must be designed now but cannot be advertised as live until their canonical submission paths exist.
- The current place/cancel flow checks signer availability before reserving request identity (`src/app/main.cpp:762-782`), and request/client-order ownership is keyed with the transport-local `client_id` (`src/app/main.cpp:780-807`). Risk must be inserted only after the identity/durability cutover, not bolted onto those transport-local registries.
- For placement, the runtime currently builds a payload and signs immediately after its in-memory reservations; there is no server risk call between parsing and signing (`src/app/main.cpp:839-884`). Dry-run is selected only after signing (`src/app/main.cpp:887-895`).
- Live submission currently calls the WebSocket gateway only for place/cancel and mutates in-memory order state from the callback (`src/app/main.cpp:903-953`). Unknown/non-definitive outcomes release the current in-memory reservations (`src/app/main.cpp:945-951`), which is unsafe for exposure accounting and must become a retained `submission_unknown` reservation pending reconciliation.
- Live order enablement is a validated runtime setting, opt-in, and mainnet requires a second confirmation (`include/runtime.hpp:26-37`). Existing runtime configuration covers endpoints, reconnects, admission rate, queue depth, and timeout, but has no risk policy (`include/runtime.hpp:31-52`). Invalid runtime configuration already prevents startup (`src/app/main.cpp:619-623`).
- The Python client optionally applies local size/notional caps before sending (`python/hyperliquid_engine/client.py:75-119`, `python/hyperliquid_engine/client.py:177-196`). These are advisory only: callers can omit them or bypass the client, so they cannot be production controls.
- The Python write API exposes only place and cancel (`python/hyperliquid_engine/client.py:177-224`). It raises only the response's string `error`, so stable server rejection codes can be adopted without making client-side checks authoritative (`python/hyperliquid_engine/client.py:53-65`).
- Existing metrics are process-local atomic counters with no I/O in increment methods (`include/metrics.hpp:170-179`) and currently expose aggregate accepted/rejected counts but no risk reasons or kill-switch state (`include/metrics.hpp:96-117`). Existing structured event serialization is deterministic and redacts credential-like fields (`include/observability.hpp:53-62`).
- The current account snapshot uses `long double` amounts (`include/account_state.hpp:25-42`), and current order state uses `long double` quantities (`include/order_state.hpp:45-71`). Neither is suitable as an authoritative risk arithmetic source; risk snapshots need exact decimal fields.

## Scope

### Controls that ship in the first, static slice

These require only validated immutable configuration and the parsed order:

- default-deny asset allowlist;
- maximum order size per asset;
- maximum limit-price notional per order;
- bounded exact decimal parsing and checked arithmetic;
- maximum batch item count and all-or-none batch evaluation;
- mandatory runtime kill switch, engaged at process start;
- deterministic rejection taxonomy and precedence;
- decision audit/metrics plumbing;
- configuration parsing, semantic validation, redaction, and startup gating.

Static controls run in dry-run, testnet-live, and mainnet-live modes. A dry-run request is not allowed to bypass them.

### Controls that require market/account/durable state

These ship after exact state ingestion and reservation accounting exist:

- reference-price bands and market-data freshness;
- exact current positions and worst-case open-order exposure;
- per-asset position and exposure limits;
- strict reduce-only semantics;
- principal, account, and process-global open-order count/notional limits;
- atomic risk budget reservation across concurrent requests;
- amend replacement deltas, batch cumulative deltas, unknown-submission retention, and reconciliation.

Production live readiness requires the full stateful slice. `static_only` is a rollout mode for dry-run/shadow/testnet, never an accepted mainnet mode.

## Explicit non-goals

- Client-side risk is not authoritative and is not expanded here. Existing Python limits may remain as early feedback, but server decisions are final.
- This plan does not implement authentication, principal derivation, durable idempotency, normalized upstream responses, exchange signing, or transport security. It consumes their contracts.
- This plan does not create a portfolio margin model, liquidation-price model, leverage optimizer, PnL engine, or cross-account netting.
- It does not permit stale-data exceptions, optimistic exposure estimates, floating-point fallback, policy-controlled retries, partial batch acceptance, or an automatic kill-switch reset.
- Cancels are not blocked by pre-trade exposure controls. Authorization/ownership and structural validation still apply to cancels.
- Runtime support for amend/batch submission is not added by the risk slice; risk interfaces cover those intent kinds so later runtime support cannot bypass policy.

## Target design and invariants

### Component boundary

`RiskService` is a pure policy coordinator over injected providers. It accepts canonical order intents and authenticated/durable context; it does not parse JSON, know WebSocket/HTTP types, sign, submit, or construct client JSON. `RiskSnapshotProvider` obtains a coherent exact snapshot. `RiskReservationStore` performs the compare-and-reserve operation that closes the time-of-check/time-of-use race. `RiskAuditSink` persists the decision/outbox record. An integration adapter translates `RiskRejection::code` to the canonical normalized outcome.

One evaluation observes exactly one `policy_epoch`, one account-state revision, one market revision, and one reservation-ledger revision. A configuration reload publishes a complete immutable policy atomically; in-flight evaluations finish on their captured epoch. Partial configuration is never visible.

### Command behavior

| Command | Risk behavior |
|---|---|
| place | Evaluate all controls and atomically reserve the full worst-case delta before signing. |
| cancel | Bypass exposure rejection and kill-switch rejection after authentication, ownership, and parsing. On a definitive cancel, release remaining reserved exposure; on an unknown result, retain it until reconciliation. |
| amend/modify | Treat as one atomic replacement: look up an owned active order, subtract its remaining reserved delta in a working snapshot, then evaluate and reserve the complete replacement. Never model it as a cancel followed by an unprotected place. |
| batch place | Evaluate every item in request order against a private working snapshot containing prior items. The first failing item returns its zero-based `item_index`; reserve one aggregate delta only if every item passes. No partial acceptance. |
| batch cancel | Same safety property as cancel. Apply releases only after definitive normalized outcomes; retain unknown items. |

The runtime must continue to reject or not advertise live amend/batch until payload signing, upstream normalization, durable outcomes, and reconciliation support those kinds. Parser support alone is not capability (`src/app/main.cpp:754-760`).

### Exact decimal and notional rules

Add one risk-only exact representation; do not reuse `long double` account/order fields:

```cpp
using DecimalUnits = boost::multiprecision::uint128_t;
using NotionalUnits = boost::multiprecision::uint256_t;

struct Decimal18 {
  DecimalUnits units;                 // value * 10^18, exact
  static constexpr std::uint8_t scale = 18;
};

std::expected<Decimal18, DecimalError> parse_positive_decimal18(
    std::string_view canonical);
std::expected<Decimal18, DecimalError> parse_nonnegative_decimal18(
    std::string_view canonical);
NotionalUnits multiply(Decimal18 left, Decimal18 right) noexcept; // scale 36
NotionalUnits as_notional(Decimal18 cap); // cap.units * 10^18, checked
```

`uint128_t`/`uint256_t` are fixed-precision Boost types, not arbitrary-precision allocation. Parsing is locale-free and accepts only `[0-9]+(\.[0-9]+)?`; order price/size must be greater than zero, while snapshot positions may be signed and zero. Reject more than 18 fractional digits rather than round. Strip leading integral zeroes for the digit-limit check, right-pad the fractional part to 18, and reject when the resulting scaled coefficient does not fit 128 bits. Configuration decimals use the same parser; therefore a configured cap and an order boundary compare exactly. Negative, exponent, whitespace, separators, NaN, infinity, signed zero, empty integer/fraction, and overflow produce `risk_decimal_out_of_range` for an otherwise structurally valid order; invalid configuration prevents startup.

Order notional is `price.units * size.units` in 256 bits at scale 36. A cap is compared as `cap.units * 10^18`; this multiplication is checked during configuration validation. The rule is inclusive: `size <= max_order_size` and `notional <= max_order_notional` pass; one exact unit above fails. There is no division and no rounding in admission.

For exposure, use the configured reference price, not the submitted price, so a deep off-market order cannot understate portfolio exposure. Signed quantity arithmetic uses a checked sign-plus-magnitude type backed by 128-bit magnitude. All additions, subtractions, absolute values, scale alignment, basis-point products, and aggregate additions are checked before use. Any runtime overflow or impossible sign transition rejects `risk_arithmetic_overflow`, emits a critical audit event, and engages the kill switch. It must never saturate or wrap.

### Reference price, price bands, and freshness

Each allowed asset has exactly one configured authoritative reference source. The initial production default is Hyperliquid oracle price; `mark` may be added only as an explicitly configured source with the same freshness contract. There is no source fallback inside a decision because fallback changes behavior during an outage.

A `MarketSnapshot` supplies positive exact prices, exchange event time, local receive time, and monotonic sequence. At evaluation time:

- reject `risk_market_snapshot_unavailable` if the provider failed or has never produced a complete snapshot;
- reject `risk_reference_price_unavailable` if the requested asset/reference field is absent, zero, invalid, or its sequence regressed;
- compute age from local monotonic `observed_at`, not wall-clock exchange time; reject `risk_market_data_stale` when `now - observed_at > max_market_age` (equality passes), when `observed_at` is in the future beyond a 50 ms clock tolerance, or when the feed is disconnected/unhealthy;
- separately alert on excessive exchange/local timestamp skew, but do not use exchange wall time as the only freshness proof.

Price-band comparison is exact and symmetric around the reference. For the configured side-specific `max_buy_deviation_bps` or `max_sell_deviation_bps`, require:

`abs(limit_price.units - reference.units) * 10'000 <= reference.units * max_deviation_bps`.

Both products use checked 256-bit arithmetic; equality passes. This rejects fat-finger prices on either side of the reference. `Alo`, `Gtc`, `Ioc`, and `reduce_only` receive the same price-band treatment. Stale/missing price data fails closed even for reduce-only placements and amendments; cancels remain available.

### Position, exposure, and reduce-only rules

The coherent snapshot contains signed settled position, every active order's signed remaining quantity and reserved reference notional, and pending/unknown reservations. For each candidate, compute the conservative fill scenario:

`projected_qty = settled_position + same-side remaining open quantity + candidate signed quantity`.

Opposite-side open orders are not netted against same-side orders because fill ordering is unknown. For a batch, accepted earlier items are included. Per-asset position limit is `abs(projected_qty) <= max_abs_position`. Per-asset exposure is `abs(projected_qty) * reference <= max_abs_exposure`. Account/global notional totals sum absolute per-asset projected reference notionals; there is no cross-asset netting.

`reduce_only=true` requires all of the following against settled position plus already definitively filled events, not an optimistic open-order net:

1. current position is non-zero, else `risk_reduce_only_no_position`;
2. order side is opposite the position sign, else `risk_reduce_only_wrong_side`;
3. candidate size plus same-side outstanding reduce-only quantities does not exceed the current absolute position, else `risk_reduce_only_exceeds_position`;
4. every possible fill up to the candidate amount strictly decreases absolute position and cannot cross through zero.

A false `reduce_only` flag receives no special exemption. When an account/asset is already at or above a configured position or exposure limit, only a valid `reduce_only=true` order may pass, and it must reduce the breached measure after including conservative outstanding quantities. This is the sole over-limit recovery path besides cancels.

### Principal, account, and global budgets

Every level has mandatory finite caps for `max_open_orders`, `max_reserved_reference_notional`, and `max_gross_reference_exposure`. Principal caps use the authenticated `central::PrincipalId`; account caps use the configured Hyperliquid account; global caps cover every account managed by the process. Asset controls remain independently applicable. The effective cap is the minimum of matching asset, principal override/default, account, and global caps; a missing principal override uses the mandatory default and never means unlimited.

Checks use prospective values and are inclusive. Unknown submissions, pending submissions, open orders, and unexpired durable reservations count against budgets. Definitive exchange rejection and definitive cancellation release their corresponding reservations. Timeouts, disconnects, malformed responses, and process restart do not release exposure; reconciliation must prove the order absent or terminal first.

Concurrent evaluations call one compare-and-reserve operation with expected snapshot/ledger revisions. A revision mismatch returns `risk_state_conflict`; the canonical flow may perform at most one fresh-snapshot reevaluation before signing, using the same durable request reservation. It must never spin, sign on a stale allow, or return a different result after a durable terminal decision.

### Runtime kill switch

`RuntimeRiskControl` starts engaged on every process start, remains engaged when configuration/state/reconciliation is unhealthy, and is checked before any placement/amend/batch work. Engage is idempotent, synchronous, allocation-free after reason validation, and always available. Disengage requires an authenticated operator from the operations control plane, a bounded non-empty reason, expected generation, valid full policy, connected healthy market/account providers, a successful initial reconciliation, healthy durable/audit stores, and confirmation that this process owns the sole-writer lease. It never resets automatically on timer, reconnect, config reload, or restart.

Engaging blocks new placements, amendments, and batch placements but permits authenticated cancels/batch cancels and reconciliation. In-flight requests that have not signed are rejected. Already-submitted requests retain reservations and are reconciled. The operation writes an audit record containing actor principal, reason category, generation, policy epoch, prior/new state, and timestamp; no token, key, raw request, or signature is logged. If engagement persistence/audit fails, local state still moves to killed and readiness remains false. If disengagement persistence/audit fails, the switch stays killed.

## Concrete C++ APIs and data models

The implementation must add these transport-neutral interfaces with the canonical type names and signatures below; implementations and consumers must not introduce local aliases or alternate outcome names.

`central::PrincipalId` is the identity workstream's validated, non-alias type containing 1–128 printable bytes. Risk APIs accept or own that type directly; raw string views and locally re-declared principal types are forbidden. `request_id` and `client_order_id` string views are prevalidated canonical values containing 1–128 printable bytes.

The declarations are grouped here to show call semantics, not file ownership: `RiskReservationStore` and its durable value/error dependencies come from the D-owned durability header and are only consumed by R.

```cpp
namespace hyperliquid::risk {

using PolicyEpoch = std::uint64_t;
using Revision = std::uint64_t;

struct RiskContext {
  std::string_view account;
  central::PrincipalId principal_id;
  std::string_view request_id;
  std::string_view client_order_id;
  std::chrono::steady_clock::time_point evaluated_at;
};

enum class IntentKind { place, amend, batch_place };
struct PlaceIntent { OrderRequest order; };
struct AmendIntent { std::uint64_t exchange_order_id; OrderRequest replacement; };
struct BatchPlaceIntent { std::span<const OrderRequest> orders; };
using OrderIntent = std::variant<PlaceIntent, AmendIntent, BatchPlaceIntent>;

enum class RiskCode {
  kill_switch,
  asset_not_allowed,
  decimal_out_of_range,
  arithmetic_overflow,
  batch_size_limit,
  order_size_limit,
  order_notional_limit,
  market_snapshot_unavailable,
  market_data_stale,
  reference_price_unavailable,
  price_band,
  account_snapshot_unavailable,
  account_state_stale,
  initial_reconciliation_required,
  reduce_only_no_position,
  reduce_only_wrong_side,
  reduce_only_exceeds_position,
  position_limit,
  asset_exposure_limit,
  principal_open_order_limit,
  principal_notional_limit,
  principal_exposure_limit,
  account_open_order_limit,
  account_notional_limit,
  account_exposure_limit,
  global_open_order_limit,
  global_notional_limit,
  global_exposure_limit,
  amend_target_unknown,
  amend_ownership_conflict,
  state_conflict,
  audit_unavailable,
  internal_failure,
};

struct RiskRejection {
  RiskCode code;
  std::optional<std::int64_t> asset;
  std::optional<std::size_t> item_index;
  PolicyEpoch policy_epoch;
  Revision snapshot_revision;
};

struct RiskDelta {
  std::int64_t asset;
  SignedDecimal18 worst_case_quantity;
  NotionalUnits reserved_reference_notional;
  std::uint32_t open_order_count;
};

struct RiskPermit {
  std::string reservation_id; // durable opaque identifier
  PolicyEpoch policy_epoch;
  Revision snapshot_revision;
  std::vector<RiskDelta> deltas;
};

struct MarketPrice {
  std::int64_t asset;
  Decimal18 reference_price;
  std::chrono::steady_clock::time_point observed_at;
  std::chrono::system_clock::time_point exchange_time;
  std::uint64_t sequence;
  bool feed_healthy;
};

struct PositionState { std::int64_t asset; SignedDecimal18 settled_quantity; };
struct OpenRisk {
  std::int64_t asset;
  central::PrincipalId principal_id;
  std::string client_order_id;
  SignedDecimal18 remaining_quantity;
  NotionalUnits reserved_reference_notional;
  bool reduce_only;
  RiskDisposition disposition; // authoritative D-owned value; submission_unknown retains maximum exposure
};

struct RiskSnapshot {
  std::string account;
  Revision account_revision;
  Revision market_revision;
  Revision ledger_revision;
  std::chrono::steady_clock::time_point account_observed_at;
  bool account_healthy;
  bool initial_reconciliation_complete;
  std::vector<MarketPrice> prices;     // sorted unique asset
  std::vector<PositionState> positions; // sorted unique asset
  std::vector<OpenRisk> open_risk;      // includes submission_unknown reservations
  AggregateRisk principal;
  AggregateRisk account_total;
  AggregateRisk global_total;
};

class RiskSnapshotProvider {
 public:
  virtual ~RiskSnapshotProvider() = default;
  virtual std::expected<RiskSnapshot, SnapshotError> snapshot(
      std::string_view account, const central::PrincipalId& principal_id,
      std::span<const std::int64_t> assets) const = 0;
};

class RiskReservationStore {
 public:
  virtual ~RiskReservationStore() = default;
  virtual std::expected<RiskPermit, ReserveError> compare_and_reserve(
      const RiskContext&, PolicyEpoch, Revision expected_account,
      Revision expected_market, Revision expected_ledger,
      std::span<const RiskDelta>) = 0;
  virtual std::expected<void, ReserveError> apply_outcome(
      std::string_view reservation_id,
      const hyperliquid::NormalizedOrderOutcome&) = 0;
  virtual std::expected<void, ReserveError> reconcile(
      std::string_view reservation_id, const ReconciledOrderState&) = 0;
};

class RiskAuditSink {
 public:
  virtual ~RiskAuditSink() = default;
  virtual std::expected<void, AuditError> record(const RiskDecisionRecord&) = 0;
};

class RiskService {
 public:
  std::expected<RiskPermit, RiskRejection> evaluate_and_reserve(
      const OrderIntent&, const RiskContext&);
};

class RuntimeRiskControl {
 public:
  KillSwitchSnapshot snapshot() const noexcept;
  void engage(KillReason reason) noexcept;
  std::expected<KillSwitchSnapshot, KillSwitchError> disengage(
      const central::PrincipalId& operator_principal, std::string_view reason,
      std::uint64_t expected_generation);
};

} // namespace hyperliquid::risk
```

`RiskPermit` is move-only and has no destructor-driven release: process death or an exception must not silently free durable exposure. Only a durable normalized outcome or reconciliation transition changes it. `RiskService` catches provider/policy exceptions at its outer boundary, engages the switch, and returns `risk_internal_failure` without signing.

### Configuration schema and validation

Load a versioned risk policy from a root-owned, non-world-writable JSON file named by `HL_RISK_CONFIG_FILE`. Environment variables must not carry a large nested policy. Parse once at startup and on explicit operations-plane reload; validate into immutable `RiskPolicy`, then atomically publish. Mainnet-live startup requires the file, `mode="full"`, and `startup_kill_switch=true`.

```json
{
  "schema_version": 1,
  "policy_id": "prod-mainnet-2026-08",
  "account": "0x1111111111111111111111111111111111111111",
  "mode": "full",
  "startup_kill_switch": true,
  "max_batch_orders": 20,
  "max_account_state_age_ms": 2000,
  "max_market_age_ms": 1000,
  "reference_source": "oracle",
  "limits": {
    "global": {"max_open_orders": 500, "max_reserved_reference_notional": "5000000", "max_gross_reference_exposure": "5000000"},
    "account": {"max_open_orders": 250, "max_reserved_reference_notional": "2500000", "max_gross_reference_exposure": "2500000"},
    "principal_default": {"max_open_orders": 25, "max_reserved_reference_notional": "100000", "max_gross_reference_exposure": "100000"},
    "principal_overrides": {
      "strategy-a": {"max_open_orders": 50, "max_reserved_reference_notional": "250000", "max_gross_reference_exposure": "250000"}
    }
  },
  "assets": {
    "0": {
      "max_order_size": "1.00000000",
      "max_order_notional": "100000",
      "max_abs_position": "5",
      "max_abs_exposure": "500000",
      "max_buy_deviation_bps": 100,
      "max_sell_deviation_bps": 100
    }
  }
}
```

Validation is all-or-nothing and reports only fixed code plus JSON path, never raw values. Require:

- exactly supported `schema_version`, non-empty bounded printable `policy_id`, and configured account equal to the signing account;
- no unknown or duplicate fields; every limit object and every listed field is mandatory;
- at least one asset; numeric asset keys canonical, non-negative, unique, and resolvable against exchange metadata;
- every decimal passes exact Decimal18 parsing, is positive, and supports all precomputed 256-bit conversions;
- every count is in `[1, 1'000'000]`; `max_batch_orders` is in `[1, 50]`; ages are in `[100 ms, 10 s]`; deviation bps are in `[1, 2000]` and less than 10,000;
- per-order notional cannot exceed principal-default, account, or global reserved-notional caps; per-asset max exposure cannot exceed account/global exposure caps; every principal override is no less restrictive than account/global effective caps;
- every principal override key parses into a canonical `central::PrincipalId` (1–128 printable bytes) and the resulting values are unique;
- `fail_closed` is not a configurable boolean: it is invariant behavior;
- policy reload cannot change account, decimal scale, reference source, or schema version in place. Such changes require a killed restart and reconciliation;
- a tighter live reload is allowed but engages the kill switch when current reservations exceed the new cap; a looser reload still requires explicit operator activation and never disengages the switch.

Any startup parse, validation, permission, ownership, or read error exits before listener readiness and signer use. Any live reload error leaves the prior policy active, emits `risk_policy_reload_rejected`, and does not change the kill state; if no valid prior full policy exists, remain killed and unready.

## Deterministic decision precedence

Structural/parser errors occur before risk. Within one risk evaluation, return the first applicable code in this fixed order; batch items are visited in request order, but request-wide checks precede item checks:

1. `risk_kill_switch`;
2. `risk_batch_size_limit`;
3. `risk_asset_not_allowed`;
4. `risk_decimal_out_of_range`, then `risk_arithmetic_overflow`;
5. `risk_order_size_limit`;
6. `risk_order_notional_limit`;
7. `risk_market_snapshot_unavailable`;
8. `risk_reference_price_unavailable`;
9. `risk_market_data_stale`;
10. `risk_price_band`;
11. `risk_account_snapshot_unavailable`;
12. `risk_account_state_stale`;
13. `risk_initial_reconciliation_required`;
14. amend target/ownership errors;
15. reduce-only errors in no-position, wrong-side, exceeds-position order;
16. `risk_position_limit`;
17. `risk_asset_exposure_limit`;
18. principal open-order, notional, then exposure limit;
19. account open-order, notional, then exposure limit;
20. global open-order, notional, then exposure limit;
21. `risk_state_conflict` from compare-and-reserve;
22. `risk_audit_unavailable`;
23. `risk_internal_failure`.

For a batch, apply this precedence to the whole request where possible, then to item zero through item N, updating the working snapshot after each provisional allow. If later aggregate checks fail, return the earliest item that causes the prospective aggregate to exceed the cap. Codes serialize exactly as the enum names prefixed above; messages are optional fixed operator-safe text and clients must branch only on `error` code. Responses include `request_id`, `client_order_id`, `policy_epoch`, and optional `asset`/`item_index`, never caps, positions, principal totals, or raw policy.

## Metrics and audit events

Extend metrics with allocation-free counters/gauges:

- `risk_decisions_total{result=allow|reject}`;
- `risk_rejections_total{code}` using the closed `RiskCode` set only;
- `risk_decision_latency`;
- `risk_snapshot_age_ms{kind=market|account}`;
- `risk_reservations{disposition}` and reserved notional gauges, where `disposition` uses only the closed D-owned `RiskDisposition` labels and includes `submission_unknown`;
- `risk_state_conflicts_total`, `risk_arithmetic_failures_total`;
- `risk_kill_switch` (0/1), `risk_kill_switch_transitions_total{direction}`;
- `risk_policy_epoch` and `risk_policy_reload_failures_total`.

Do not label metrics by principal, request, client order, account, or unbounded asset string. If per-asset metrics are required, use validated numeric asset IDs and a configured bounded allowlist.

Every decision emits one durable `risk_decision` audit record through the durable store/outbox before signing or responding. Fields are `decision_id`, `principal_id`, `request_id`, `client_order_id`, intent kind, allow/reject, rejection code, numeric asset(s), item index, policy ID/epoch, snapshot revisions/ages, reservation ID for allows, and timestamp. Record exact requested price/size only if the repository's audit retention policy classifies them as permitted business data; never record token, key, signature, signed payload, or raw request. Additional events are `risk_kill_switch_changed`, `risk_policy_loaded`, `risk_policy_reload_rejected`, `risk_provider_unhealthy`, `risk_arithmetic_failure`, and `risk_reconciliation_adjustment`.

Audit durability is part of admission: if an allow record cannot be committed atomically with the reservation, return `risk_audit_unavailable`, engage kill, and do not sign. A rejected decision should also be durable; if rejection audit fails, preserve the original client rejection when it is stricter, engage kill, increment the audit-failure counter, and make readiness false.

## Ordered implementation slices and file-level task graph

Workstream **R** implements only the risk-owned files identified below. Every cross-workstream item is a producer/consumer handoff, never shared ownership. The wave and gate ordering is mandatory: W5-R consumes the green W3-D durable interface and W4-L exact feed contract through fakes; it does not wait for or consume the W6-D SQLite implementation.

1. **W1-R — exact arithmetic and static policy (depends on G0).**
   - Add `include/risk_decimal.hpp`, `src/risk/risk_decimal.cpp`, `include/risk_config.hpp`, and `src/risk/risk_config.cpp`.
   - Implement fixed precision, JSON policy parsing, semantic/cross-limit validation, immutable policy epochs, and static per-item evaluation helpers.
   - Add `tests/risk_decimal_contracts.cpp` and `tests/risk_config_contracts.cpp`.
2. **W3-D producer handoff — durable contract only (depends on G2, W1-T, and W2-S).**
   - D lands `include/durable_order_store.hpp` and its contract coverage using `central::PrincipalId`, `hyperliquid::NormalizedOrderOutcome`, and the authoritative `RiskDisposition`, including `submission_unknown`. R consumes those declarations and defines no durable-state alias.
   - W3-D defines durable keys, statuses, `FenceToken`, `SubmissionToken`, transaction/store interfaces, recovery records, and outcome sinks. It deliberately lands no SQLite implementation or schema.
3. **W4-R — risk contract and pure evaluator (depends on G3, W1-R, and W2-S).**
   - Add `include/risk.hpp` and `src/risk/risk.cpp` with the risk-owned evaluator portions above, consuming rather than redeclaring W3-D's durable types and interfaces; implement fixed precedence, price bands, reduce-only logic, batch working snapshots, amend deltas, and conservative `submission_unknown` exposure.
   - Use fake snapshot/reservation/audit providers in `tests/risk_contracts.cpp`; no transport or SQLite fixtures.
4. **W4-L producer handoff — exact account state, reconciliation, and truthful health contracts (depends on G3, W1-L, and W2-S).**
   - L owns the W4-L account-state, reconciliation, and health contract files and exposes canonical decimal values plus freshness, sequence, revision, and lifecycle snapshot health signals.
   - L may execute alongside W4-R because both consume the green W3-D contract and own disjoint files; R never edits L-owned account-state, reconciliation, feed, or health files.
5. **W5-R — exact snapshot adapter (depends on G4, W4-R, and W4-L's exact account-state contract).**
   - Add only `include/risk_state.hpp` and `src/risk/risk_state.cpp` to build coherent exact snapshots over the W3-D durable-ledger interface and W4-L account/market feed.
   - Exercise compare-and-reserve concurrency and authoritative `RiskDisposition` handling with fakes; W5-R neither consumes nor waits for SQLite/schema implementation.
   - Never convert existing `long double` values or edit a producer's parser, store, or schema as part of this slice.
   - Add `tests/risk_state_contracts.cpp` and `tests/risk_concurrency_contracts.cpp`.
6. **W6-D implementation handoff — SQLite store, schema, and restore-safe fencing (depends on G5 and the frozen W3-D/W4/W5 contracts).**
   - D alone implements the SQLite schema/store, atomic decision/outbox transaction, outcome and risk-disposition transitions, unknown retention, restart recovery, reconciliation release, and restore-safe full-token fencing.
   - This implementation consumes the already-green risk, feed, audit, lease, projection, and durable contracts; it is not a prerequisite of W5-R.
7. **W6-O handoff — bounded production telemetry (depends on G5 and the W1-W5 component contracts).**
   - O owns only `include/metrics.hpp`, `include/observability.hpp`, `src/runtime/observability.cpp`, `tests/observability_contracts.cpp`, and `tests/phase9_observability_contracts.cpp` for this handoff.
   - O exposes bounded risk decision/disposition, policy epoch, provider/reconciliation, lease, audit/store, and kill-switch telemetry by consuming frozen interfaces. It does not own runtime composition, runtime wiring, or health/readiness files.
8. **W8-I handoff — sole runtime integration and public caller cutover (depends on G7).**
   - I owns the W8-I runtime, runtime-wiring, health, main, engine/public-header, adapter-header, and integration-test ledger. I injects `RiskService` and `RuntimeRiskControl`, wires authenticated engage/disengage/reload through the canonical composition root, and never allocates a nonce or signs before all required permits.
   - I passes `hyperliquid::NormalizedOrderOutcome` to the durable outcome/risk transaction, retains `submission_unknown`, and keeps cancel available while killed.
   - I does not enable amend/batch live submission; those capabilities remain disabled until their complete end-to-end contracts land.

### File impact and ownership

| File | Planned impact | Sole owner / handoff |
|---|---|---|
| `include/risk_decimal.hpp`, `src/risk/risk_decimal.cpp`, `include/risk_config.hpp`, `src/risk/risk_config.cpp`, `tests/risk_decimal_contracts.cpp`, `tests/risk_config_contracts.cpp` | Exact arithmetic, policy parsing/validation, immutable policy, and contracts | W1-R |
| `include/risk.hpp`, `src/risk/risk.cpp`, `tests/risk_contracts.cpp` | Transport-neutral risk API/evaluator and fake-backed contracts | W4-R |
| `include/risk_state.hpp`, `src/risk/risk_state.cpp`, `tests/risk_state_contracts.cpp`, `tests/risk_concurrency_contracts.cpp` | Coherent snapshot adapter over W3-D and W4-L interfaces | W5-R |
| `include/durable_order_store.hpp`, `tests/client_identity_contracts.cpp` | Durable contract and principal-bound identity coverage; no schema/SQLite implementation | W3-D |
| `src/persistence/sqlite_order_store.cpp`, `src/persistence/sqlite_schema.cpp`, `tests/durable_order_store_contracts.cpp`, `tests/sqlite_order_store_contracts.cpp`, `tests/durable_order_store_fault_contracts.cpp`, `tests/durable_order_store_restart_contracts.cpp` | SQLite/schema implementation of the frozen contracts after G5 | W6-D |
| `include/account_state.hpp`, `src/orders/account_state.cpp`, `include/reconciliation.hpp`, `src/orders/reconciliation.cpp`, `tests/reconciliation_contracts.cpp`, `tests/reconnect_reconciliation_contracts.cpp` | Exact account state and reconciliation feed contracts | W4-L; consumed by W5-R |
| `include/metrics.hpp`, `include/observability.hpp`, `src/runtime/observability.cpp`, `tests/observability_contracts.cpp`, `tests/phase9_observability_contracts.cpp` | Bounded production telemetry over frozen interfaces | W6-O |
| `src/app/main.cpp`, `include/runtime.hpp`, `src/runtime/runtime.cpp`, `include/runtime_wiring.hpp`, `src/runtime/runtime_wiring.cpp`, `include/health.hpp`, `src/runtime/health.cpp`, `include/engine.hpp`, `include/hyperliquid.hpp`, `include/hyperliquid_ws.hpp`, `include/order_gateway_adapter.hpp`, `tests/runtime_wiring_contracts.cpp`, `tests/runtime_security_contracts.cpp`, `tests/health_contracts.cpp`, `tests/startup_recovery_contracts.cpp`, `tests/production_contracts.cpp`, `tests/live_order_gate_contracts.cpp`, `tests/failure_shutdown_contracts.cpp` | Sole runtime composition, health, canonical call order, controls, and public caller cutover | W8-I |
| `deploy/central-engine.service`, `deploy/central-engine.env.example`, `deploy/central-engine-proxy.service`, `deploy/envoy/central-engine.yaml`, `deploy/firewall/central-engine.rules`, `deploy/monitoring/central-engine-alerts.yml`, `deploy/monitoring/central-engine-dashboard.json` | Deploy validated policy and operational settings | W9-P |
| `CMakeLists.txt` | Register risk sources and contract tests after owners land them | W11-B |
| `python/hyperliquid_engine/client.py` | No required enforcement change; client caps remain advisory | No R change |
| `src/protocol/command_router.cpp` | Reuse parser; no policy logic | No R change |

## Contract tests with observable behavior

### Decimal and static boundaries

- The largest accepted 128-bit Decimal18 coefficient parses exactly; the next unit, 19 fractional digits, exponent, sign, whitespace, NaN/infinity, empty fraction, and zero order size/price are rejected without wrap or rounding.
- Size exactly at `max_order_size` passes; one `10^-18` unit above returns `risk_order_size_limit`.
- Price × size exactly at `max_order_notional` passes; one exact notional unit above returns `risk_order_notional_limit`.
- Product operands near their maximum produce the exact 256-bit result. Every deliberately overflowing addition/scale conversion returns `risk_arithmetic_overflow`, engages kill, and never calls signer/gateway fakes.
- An unlisted asset returns `risk_asset_not_allowed`; no snapshot provider is called.

### Precedence

- A killed request with invalid asset, excessive size, stale state, and breached budgets returns only `risk_kill_switch`.
- An allowed asset with both size and notional violations returns `risk_order_size_limit`.
- Missing market and account snapshots return `risk_market_snapshot_unavailable` according to precedence.
- A stale price that is also out of band returns `risk_market_data_stale`; a fresh out-of-band price returns `risk_price_band`.
- A reduce-only order with wrong side and excessive size returns `risk_reduce_only_wrong_side`; no-position precedes wrong-side.
- Simultaneous principal/account/global breach returns the principal code; within each level count precedes notional, which precedes exposure.
- Batch request-wide failure has no item index; item failure reports the first causal zero-based index and fixed code regardless of map/container iteration order.

### Price and staleness

- Band equality at exactly configured bps passes on both buy and sell; one Decimal18 unit beyond fails.
- Freshness age exactly equal to the limit passes; one monotonic tick over fails.
- Never-seen, disconnected, regressed-sequence, zero/missing reference, and future-observed-time beyond tolerance fail closed with the specified codes.
- A stale reduce-only placement fails, while cancel remains callable and releases only on definitive outcome.

### Position, exposure, and reduce-only

- Long and short positions use symmetric absolute limits and correct side signs.
- Same-side outstanding orders and unknown reservations are added; opposite-side orders never reduce the worst-case candidate exposure.
- Reduce-only at exactly current absolute position passes; one unit above fails; same-side and zero-position cases return their dedicated codes; a fill cannot cross zero.
- At an existing breached limit, a valid reducing order passes only with `reduce_only=true` and demonstrably lowers the breached quantity/exposure; another exposure-increasing order fails.
- Reference-price exposure uses the snapshot reference, not a low submitted limit price.

### Principal/account/global concurrency and durability

- Two concurrent individually valid requests whose combined deltas exceed a cap result in exactly one permit and one `risk_state_conflict`/reevaluated limit rejection; never two permits.
- A duplicate durable `(principal_id, request_id)` returns its stored decision and does not reserve twice. The same textual request ID under another principal is independent.
- Restart reconstructs exact deltas for every persisted authoritative `RiskDisposition`; `submission_unknown` remains fully reserved. A timeout/disconnect leaves that disposition and delta counted. Definitive reject/cancel or reconciliation proof releases it once.
- A reservation/decision-audit transaction failure returns `risk_audit_unavailable` or `risk_internal_failure`, engages kill, leaves no signed submission, and does not create a partial ledger row.

### Amend and batch contracts

- Amend subtracts only the target order's remaining owned reservation, then evaluates the replacement atomically. Unknown target and wrong owner have deterministic codes.
- An amend that reduces one field but increases total worst-case exposure is evaluated on the net replacement and rejected when over cap.
- Batch cumulative exposure includes prior items; if item 2 breaches, no permit exists for items 0-1.
- Batch ordering is input ordering, all-or-none, and produces one aggregate reservation. Batch cancels remain permitted when killed.
- Runtime capability tests prove amend/batch never return an accepted/live response until their submission and normalized per-item outcomes are wired.

### Canonical flow and fail-closed behavior

- Instrumented fakes observe exact order: authenticated principal -> parse -> durable reserve -> risk snapshot/decision/reservation/audit -> sign -> submit -> normalized outcome -> durable apply -> response.
- Every risk rejection proves zero nonce allocations, signer calls, and gateway calls.
- Snapshot provider exception, reservation exception, policy lookup exception, arithmetic fault, audit/store outage, and initial reconciliation failure all reject, engage/retain kill as specified, and make readiness false.
- Cancel remains available during those failures subject to authenticated ownership and durable outcome handling.
- Client response and durable outcome contain the identical rejection code, policy epoch, request ID, and client-order ID.

## Deployment, migration, and rollout

1. **Build policy offline.** Inventory exchange asset IDs and conservative limits; generate schema-version-1 policy; peer-review account binding and caps. Install root-owned mode `0600` (or `0640` for a dedicated service group), on a read-only deployment mount. Start killed.
2. **Dry-run static enforcement.** Enable static controls in the current dry-run path before signing/envelope generation. Compare server rejects with client advisory caps, but do not loosen server policy to match clients.
3. **Shadow stateful evaluation on testnet.** In killed or testnet dry-run mode, calculate stateful decisions and metrics without granting permits. Shadow may observe discrepancies but cannot cause a live allow. Exercise stale/disconnect/restart/reconciliation faults.
4. **Testnet full enforcement.** Enable durable compare-and-reserve, audit transaction, exact state feeds, and one writer. Keep startup killed; complete initial reconciliation; explicitly disengage; use deliberately low caps and verify every boundary and recovery path.
5. **Mainnet canary.** One account, one process, one tightly capped principal, minimum assets, low order/notional/exposure counts. Require on-call review of policy epoch, zero shadow/enforced divergence, snapshot ages, reconciliation completion, store/audit health, and kill/cancel drill before operator activation.
6. **Controlled expansion.** Add principals/assets or increase caps through reviewed policy epochs. Every reload is explicit and audited. Never combine a software rollout, account change, and cap increase in one activation.

There is no migration compatibility mode that allows live orders without full risk. Existing in-memory request/client-order registries are replaced by principal-bound durable identity before production activation. Existing active orders are imported by initial reconciliation and assigned conservative global/account exposure; orders whose principal cannot be proven are assigned to a restricted `reconciled-unowned` bucket that counts against account/global limits and cannot be amended, only canceled by authorized operations.

## Failure and rollback behavior

- **Policy/config failure:** startup fails before readiness/signing. Reload retains the last valid policy and remains or becomes killed if safety cannot be proven.
- **Market/account feed stale or unavailable:** reject all place/amend/batch-place; allow cancels; readiness false; engage kill on provider unhealthy transition.
- **Durable store/audit unavailable:** no new permits or signing; engage kill; retain existing reservations from last durable state; readiness false.
- **Unknown submission:** retain full reservation in `submission_unknown`; reconcile before release. Never retry solely because the client timed out.
- **Arithmetic/invariant failure:** reject, critical audit/metric, engage kill, readiness false. No saturation or fallback.
- **Policy tightened below current exposure:** publish may complete only in killed state; existing orders are not auto-canceled by risk code. Operations chooses ordered cancels; activation remains blocked until reconciled state satisfies policy.
- **Software rollback:** first engage and durably record kill, stop admission, drain/mark in-flight submissions, reconcile, then deploy the previous binary. A previous binary that cannot read the current risk schema/reservation ledger must remain dry-run and unready; do not downgrade schema in place.
- **Emergency operation:** kill must not depend on market feeds. If the operations transport is unavailable, process termination prevents new signing, but durable unknown reservations remain for next-start reconciliation. Cancels require a healthy authenticated service path; direct exchange cancel procedure belongs to operations runbooks.

## Production acceptance gates

Production live order activation is prohibited until every gate is observed:

- a valid full schema-version-1 policy is loaded, account matches signer, assets resolve, file ownership/permissions pass, and the active epoch is visible;
- `RuntimeRiskControl` is engaged on startup and only a successful authenticated, audited generation-checked operation can disengage it;
- authenticated `central::PrincipalId` values and durable request/client-order ownership have replaced transport-local `client_id` for all risk and order keys;
- exact market, account, open-order, and reservation snapshots are healthy and within configured ages; initial reconciliation completed and imported all unknown/open exposure;
- one active writer lease is held for the account, with no second process capable of signing;
- allow decisions are durably and atomically recorded with reservations before nonce allocation/signing; unknown outcomes survive restart and count against caps;
- all boundary, precedence, staleness, reduce-only, concurrency, provider-failure, restart, audit-failure, kill-switch, and cancel-while-killed contracts pass;
- an integration trace proves the canonical call order and proves zero signer/gateway calls for every risk rejection class;
- readiness is false for killed, static-only, stale/unhealthy provider, unavailable durable/audit store, failed/unfinished reconciliation, invalid policy, signer mismatch, upstream disconnected, or missing sole-writer lease;
- metrics and audit records expose decision code/epoch/revisions without secrets or unbounded labels, and alerts exist for kill transition, stale snapshots, arithmetic/internal failure, audit/store failure, state conflict spikes, and reservation growth;
- testnet full enforcement and mainnet canary kill/cancel/restart/reconciliation drills have completed with no unexplained reservation or position divergence;
- amend and batch capabilities remain disabled until their end-to-end submission, normalization, partial-result, durability, and reconciliation contracts pass. Place/cancel readiness does not imply amend/batch readiness.

## Dependencies and cross-workstream consumers

- **Identity/durability provides:** authenticated, validated `central::PrincipalId`; durable keys `(principal_id, request_id)` and `(principal_id, client_order_id)` using that type; atomic request/ownership reservation; and durable decision/outcome storage. It consumes `RiskPermit.reservation_id`, exact deltas, policy/snapshot revisions, and the reservation lifecycle.
- **Response/state provides:** exactly `hyperliquid::NormalizedOrderOutcome`, including definitive acceptance/rejection/cancel versus `indeterminate`. Risk reservation storage consumes that type; client serialization consumes the same durable normalized rejection rather than rebuilding an error.
- **Readiness/recovery provides:** coherent startup reconciliation and exact market/account/open-order feed health, freshness, and revision signals. It consumes kill/policy/provider/reservation and O-owned lease health for readiness.
- **Operations/validation provides:** the account lease, `FencedSubmissionPermit`, bounded observability, deployment/permission requirements, alerts, and rollout gates. It consumes `RuntimeRiskControl` and policy publisher APIs and must not reach inside `RiskService`; W8-I alone integrates the secured engage/disengage/reload controls and health/readiness files.
- **Transport/security provides:** authenticated `central::PrincipalId` propagation and authorization for operator controls. Risk remains independent of sockets and connection IDs.
- **Signing/submission integration consumes:** a durable `RiskPermit` as the risk-admission proof before nonce allocation or signing. Gateway enqueue separately requires the landed `LifecycleWritePermit`, O-owned `FencedSubmissionPermit`, and D-owned `SubmissionToken`; no risk permit substitutes for any of them. Integration reports `hyperliquid::NormalizedOrderOutcome` back to the reservation store.

The current private handler is in `src/app/main.cpp:731-963`, but I is its sole owner. R, D, O, identity, response/state, and submission-permit producers land their interfaces first; I then performs the canonical-flow cutover without parallel handler branches.

## Risks and resolved design decisions

- **Snapshot coherence versus latency:** choose correctness. One coherent revisioned snapshot plus atomic compare-and-reserve is required; do not combine independently timed best-effort reads.
- **False rejects during feed disruption:** choose fail-closed and preserve cancels. Availability is subordinate to preventing unbounded exposure.
- **Reference manipulation/fallback:** choose one configured oracle source and no runtime fallback. A source change is a killed restart decision.
- **Decimal compatibility:** reject inputs beyond 18 fractional digits rather than round. This is observable and must be documented with the server protocol rollout; it prevents policy/signature divergence.
- **Batch partial upstream outcomes:** keep batch live capability disabled until per-item normalized/durable results can conservatively retain uncertain items. Risk admission remains all-or-none even if the exchange later reports mixed outcomes.
- **Already-over-limit account:** allow only provably strict `reduce_only=true` recovery orders and cancels; never grandfather new exposure.
- **Audit availability:** make allow-audit atomic with reservation. This may reject during an audit outage, but avoids untraceable signing.
- **Config hot reload:** permit only atomic reviewed policy publication while killed when safety changes; never auto-disengage.
- **Multiple writers:** prohibit them. A global process cap is not a distributed safety mechanism; sole-writer lease and readiness are mandatory.
