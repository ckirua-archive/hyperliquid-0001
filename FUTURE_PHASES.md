# Future Phases

## Baseline

Completed in the current implementation:

- C++26 GCC 16 build with C++23 fallback removed; reflection-enabled build is required.
- Centralized client engine with authentication, per-client and global rate limits, bounded backpressure, and asynchronous private-command completion.
- Private WebSocket submission with request correlation, bounded reconnect, pending-request replay, and lifecycle observability.
- Typed order lifecycle conversion for placement, fill, cancel, rejection, and reconciliation boundaries.
- Health state, metrics, deterministic contract tests, and sanitizer coverage.

The current deterministic Debug suite passes 28/28 tests. No real exchange credentials or live testnet traffic are part of the local verification.

## Phase 5 — Exchange response fidelity
**Status:** Complete — deterministic response fidelity contracts pass in Debug and sanitizer builds.

**Goal:** Preserve enough exchange data to model order state correctly.

- Extend `SubmitResult` with correlation ID, exchange order ID, client order ID, status/reason, quantities, and sequence where supplied.
- Preserve structured rejection categories instead of collapsing all failures to `upstream_error`.
- Parse successful, rejected, malformed, and partially filled responses from the Hyperliquid private protocol.
- Map typed responses through `OrderGatewayAdapter` into `OrderStateModel`.
- Keep raw payload retention bounded and redacted.

**Acceptance:**
- Typed `SubmitResult` metadata is optional and preserves request/correlation ID, exchange order ID, client order ID, status, reason/category, quantity, filled quantity, remaining quantity, and sequence; absent fields retain defaults.
- The WebSocket response parser reads top-level metadata when present and maps accepted placement to open, fills to partial/filled based on quantities, cancels to canceled, and failures to rejected while retaining structured reason/category.
- `OrderGatewayAdapter` maps the typed response metadata and lifecycle outcome into the corresponding `OrderStateModel` transition without losing correlation or order identity.
- Client serialization exposes only the stable redacted response contract and never retains or emits signatures, private keys, signed payloads, or unbounded raw response bodies.

## Phase 6 — Reconnect reconciliation

**Status:** Complete — deterministic Phase 6 contracts pass in Debug and sanitizer builds.

**Goal:** Converge local order state after transport disruption.

- Trigger reconciliation after a successful WebSocket reconnect.
- Fetch open orders from the exchange.
- Parse the snapshot into `OpenOrderRecord` values.
- Apply `OrderGatewayAdapter::reconcile()` atomically.
- Mark locally pending orders missing from the exchange snapshot as indeterminate or failed according to the protocol policy.
- Prevent duplicate submissions while an order is pending reconciliation.
- Add a local TLS/WebSocket upstream fixture for deterministic reconnect tests.

**Acceptance:**
- Strict typed snapshot parsing accepts complete `frontendOpenOrders` arrays and valid `{"ok":true,"open_orders":[...]}` wrappers while rejecting malformed, unidentified, terminal, nonfinite, negative, or inconsistent order quantities.
- Validated snapshots are reconciled atomically through `OrderGatewayAdapter::reconcile()`; invalid or incomplete snapshots cause no mutation of the local order model.
- Reconciliation and pending replay are gated to successful reconnects only, not the initial connection; pending requests whose order identity is present in the validated snapshot are suppressed.
- All other pending requests replay exactly once in deterministic request-ID order, with duplicate and delayed responses converging without duplicate placement.
- Disconnect, reconnect, replay, snapshot update, and missing-order scenarios converge according to the protocol policy.

## Phase 7 — Client identity and idempotency

**Goal:** Make order correlation correct for multiple orders per client.

- Replace the temporary connection-ID state key with a client-provided order/request ID.
- Validate uniqueness and ownership of client order IDs.
- Persist in-flight and completed request identities with bounded TTL.
- Define behavior for retries after timeout when the exchange may already have accepted the order.
- Correlate every client response with the original request ID.

**Acceptance:** one client can submit concurrent orders and cancels without state collisions or cross-request responses.

## Phase 8 — Failure and shutdown semantics

**Goal:** Make failure behavior explicit and recoverable.

- Add per-request deadlines.
- Distinguish validation, signing, timeout, DNS/TCP/TLS, WebSocket, exchange rejection, and malformed-response errors.
- Complete every pending request exactly once during shutdown.
- Test shutdown during signing, write, reconnect, read, and reconciliation.
- Define bounded retry and admission-release behavior for every terminal path.

**Acceptance:** no request remains stuck, no callback fires twice, and every terminal failure has a stable machine-readable category.

## Phase 9 — Production observability and operations

**Goal:** Operate the gateway safely.

- Add liveness and readiness HTTP endpoints.
- Export active clients, pending requests, queue depth, reconnect attempts, upstream latency, rejection counts, timeout counts, and reconciliation age.
- Add structured redacted logs with request IDs and event IDs.
- Add configuration validation for endpoint, reconnect, rate-limit, queue, and timeout bounds.
- Add secret-manager or protected-environment loading and rotation behavior.

**Acceptance:** operators can distinguish healthy, degraded, reconnecting, draining, and stopped states without exposing credentials or signed payloads.

## Phase 10 — Performance and release hardening

**Goal:** Validate production latency and deployment behavior.

- Benchmark authentication, parsing, signing, admission, callback delivery, and WebSocket submission separately.
- Track p50/p95/p99 latency and allocation counts for fixed-size control messages and private orders.
- Run GCC 16 C++26 Release, AddressSanitizer/UBSan, and ThreadSanitizer gates in CI.
- Add CPU, memory, file-descriptor, and queue-capacity limits.
- Reproduce the production build in a clean container or deployment unit.
- Run testnet smoke tests with redacted credentials and explicit order-size limits.

**Acceptance:** release artifacts build reproducibly, sanitizer gates pass, resource bounds are enforced, and testnet smoke validation is recorded.

## Recommended sequencing

1. Exchange response fidelity.
2. Reconnect reconciliation.
3. Client identity and idempotency.
4. Failure and shutdown semantics.
5. Observability and operations.
6. Performance and release hardening.

Do not enable unrestricted live orders before Phases 5–8 are complete and testnet validation has passed.
