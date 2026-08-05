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
**Status:** Complete — deterministic identity and idempotency contracts pass in Debug and sanitized builds.

**Goal:** Make order correlation correct for multiple orders per client.

- Replace the temporary connection-ID state key with client-provided request and client-order IDs.
- Require bounded, printable, nonempty `request_id` and `client_order_id` metadata on every place and cancel write; preserve read-only and dry-run behavior.
- Validate client-order-ID uniqueness and ownership for each client, rejecting cross-client reuse.
- Persist in-flight and completed request identities with bounded TTL; completed entries may cache only a bounded redacted response, never payloads, signatures, or private keys.
- Define behavior for retries after timeout or uncertain upstream outcomes: cache a definitive response, and release admission on transport failure so the caller can retry with the same identity.
- Correlate every accepted, rejected, and cached client response with the original request and client-order IDs, independently of connection ID.

**Acceptance:**
- Place and cancel commands require both `request_id` and `client_order_id`; missing or invalid metadata produces stable validation errors, while duplicate and unknown fields remain rejected.
- A single client can submit concurrent orders and cancels without state collisions or cross-request responses; request deduplication is keyed by `(client_id, request_id)`, and duplicate in-flight requests return `duplicate_request`.
- Client-order identity is reserved before signing, enforces ownership and uniqueness per `(client_id, client_order_id)`, and reserves, completes, or releases exactly once on every success and failure path.
- Completed request identities retain a bounded TTL and optional bounded redacted response for deterministic replay; identity state never stores signed payloads, signatures, private keys, or request bodies.
- Definitive upstream responses complete and cache the request for retries, including accepted and rejected action outcomes; transport failures release the identity so a retry with the same IDs is admitted.
- Accepted, rejected, and cached action-completion JSON includes both `request_id` and `client_order_id`, and successful order state is correlated using the supplied client-order ID rather than the connection ID.

## Phase 8 — Failure and shutdown semantics
**Status:** Complete — deterministic failure, deadline, and shutdown contracts pass in Debug and sanitized builds.

**Goal:** Make failure behavior explicit and recoverable.

- Distinguish validation, signing, timeout, DNS/TCP/TLS, WebSocket, exchange rejection, and malformed-response errors.
- Complete every pending request exactly once during shutdown.
- Test shutdown during signing, write, reconnect, read, and reconciliation.
- Define bounded retry and admission-release behavior for every terminal path.

**Acceptance:**
- Public `FailureCategory` values are stable and machine-readable: `validation`, `signing`, `timeout`, `dns`, `tcp`, `tls`, `websocket`, `exchange_rejection`, `malformed_response`, `shutdown`, `capacity`, and `unknown`; `Error` and `SubmitResult` expose the category without changing existing aggregate initialization or messages.
- Every accepted pending request has a bounded deadline (with configured timeouts normalized to a nonzero minimum); timeout completes it exactly once with category `timeout`, removes it from pending state, and never replays it.
- Shutdown completes every pending callback exactly once with category `shutdown` and leaves no request stuck, including shutdown during signing, write, reconnect, read, or reconciliation.
- Every terminal path releases retry/admission state exactly once when retry is allowed, while definitive exchange outcomes remain available for deterministic identity-based retries and rejected outcomes use `exchange_rejection`.
- Deterministic local tests cover resolver, connect, TLS, WebSocket handshake/read/write, malformed response, exchange rejection, timeout, shutdown, retry, and admission-release paths, including exactly-once callback and no-replay invariants.

## Phase 9 — Production observability and operations
**Status:** Complete — observability, endpoint, redaction, and configuration contracts pass in Debug and sanitized builds.

**Goal:** Operate the gateway safely.

- Add a local loopback-only HTTP server with liveness, readiness, and metrics endpoints.
- Export active clients, pending requests, queue depth, reconnect attempts, upstream latency samples and aggregate statistics, accepted/rejected/timeout counts, and reconciliation age.
- Add structured redacted logs with bounded request IDs and event IDs.
- Add configuration validation for endpoint, reconnect, rate-limit, queue, and timeout bounds.
- Add secret-manager or protected-environment loading and rotation behavior.

**Acceptance:**
- `GET /live` returns deterministic JSON and HTTP 200 while lifecycle state is `starting`, `ready`, or `draining`; it returns HTTP 503 when the state is `stopped`.
- `GET /ready` returns deterministic JSON and HTTP 200 only in the `ready` state; it returns HTTP 503 in `starting`, `draining`, and `stopped` states.
- `GET /metrics` returns deterministic JSON containing active clients, pending requests, queue depth, reconnect attempts, upstream latency samples plus average/minimum/maximum, accepted requests, rejected requests, timeout count, and reconciliation age.
- The local HTTP API is loopback-only, accepts bounded GET requests, exposes its bound port, and returns deterministic 404, 405, and 413 responses for unknown routes, non-GET methods, and oversized request lines respectively.
- Lifecycle events identify `starting`, `ready`, `draining`, and `stopped` states; structured events contain only bounded redacted request/event IDs and never credentials, signed payloads, signatures, private keys, or request bodies.
- Configuration validation rejects invalid endpoints and out-of-range reconnect, rate-limit, queue, and timeout values with stable machine-readable error codes while preserving compatible environment defaults.
- Secret loading and rotation use protected environment or secret-manager inputs; credential values are never logged, serialized into health/metrics responses, or included in structured events.

## Phase 10 — Performance and release hardening

**Status:** Implementation complete — GCC 16 Debug, AddressSanitizer/UBSan,
and ThreadSanitizer contract suites pass 34/34 locally; clean-root release
builds are byte-identical. Live testnet validation remains an explicit
protected-environment workflow that records a redacted result artifact.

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
