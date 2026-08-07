# Client WebSocket protocol

The client-facing listener uses one JSON request followed by one JSON response
on an authenticated WebSocket connection. The default URL is
`ws://127.0.0.1:8080`.

Messages larger than 64 KiB are rejected. Objects are parsed strictly: malformed
JSON, duplicate fields, unknown fields, invalid types, and unsupported commands
produce stable machine-readable errors.

## Authentication

Authentication must be the first successful operation:

```json
{"op":"auth","token":"local-client-token"}
```

Success:

```json
{"ok":true,"event":"authenticated"}
```

Failure:

```json
{"error":"unauthorized"}
```

A nonempty `HL_CLIENT_TOKEN` must be configured on the engine. Authentication
comparison is constant-time with respect to token contents.

## Ping

```json
{"op":"ping"}
```

```json
{"ok":true,"event":"pong"}
```

Ping requires authentication.

## Private command envelope

The canonical form nests a command object:

```json
{
  "op": "private",
  "command": {
    "op": "runtime_info"
  }
}
```

The engine also accepts legacy private-command shapes internally, but new
clients should use `command` with an object value.

## Read-only commands

Supported operations:

- `runtime_info`
- `balances`
- `positions`
- `open_orders`

Example:

```json
{"op":"private","command":{"op":"open_orders"}}
```

`runtime_info` returns the configured network:

```json
{"ok":true,"network":"testnet"}
```

The other read-only responses preserve the upstream information response body.
They do not require request or client-order identities.

## Place order

```json
{
  "op": "private",
  "command": {
    "op": "place_order",
    "asset": 0,
    "is_buy": true,
    "price": "1000",
    "size": "0.001",
    "reduce_only": false,
    "time_in_force": "Gtc",
    "request_id": "strategy-a-request-1",
    "client_order_id": "strategy-a-order-1"
  }
}
```

Fields:

| Field | Type | Rule |
|---|---|---|
| `asset` | integer | Nonnegative Hyperliquid asset index. |
| `is_buy` | boolean | `true` for buy, `false` for sell. |
| `price` | string | Positive decimal string; retained as text for signing. |
| `size` | string | Positive decimal string; retained as text for signing. |
| `reduce_only` | boolean | Optional; defaults to `false`. |
| `time_in_force` | string | Optional; defaults to `Gtc`. Allowed values are `Gtc`, `Ioc`, and `Alo`. |
| `request_id` | string | Required, printable ASCII, 1–256 bytes. |
| `client_order_id` | string | Required, printable ASCII, 1–256 bytes. |

The Python `Order` supplies defaults for `reduce_only` and `time_in_force`. Its
explicit identity limit is 128 characters and it generates identities when
none are supplied.

## Cancel order

```json
{
  "op": "private",
  "command": {
    "op": "cancel_order",
    "asset": 0,
    "order_id": 123456,
    "request_id": "strategy-a-request-2",
    "client_order_id": "strategy-a-order-1"
  }
}
```

`asset` and `order_id` must be nonnegative integers. Both identity fields are
required.

## Write responses

Dry-run success:

```json
{
  "ok": true,
  "dry_run": true,
  "request_id": "strategy-a-request-1",
  "client_order_id": "strategy-a-order-1",
  "envelope": {}
}
```

The actual `envelope` contains the complete signed action. Treat the response as
sensitive even though it does not contain the private key.

Live accepted placement responses have this stable outer shape:

```json
{
  "ok": true,
  "accepted": true,
  "request_id": "strategy-a-request-1",
  "client_order_id": "strategy-a-order-1",
  "exchange_order_id": "123456"
}
```

The exchange order ID is omitted when unavailable or inapplicable. A failure
has `ok: false`, a machine-readable `error`, and the available correlation
fields:

```json
{
  "ok": false,
  "error": "duplicate_request",
  "request_id": "strategy-a-request-1",
  "client_order_id": "strategy-a-order-1"
}
```

Representative error codes include:

- `missing_field`, `invalid_field`, `invalid_action`
- `signer_unavailable`, `signing_failed`
- `duplicate_request`, `duplicate_client_order_id`, `ownership_conflict`
- `capacity_exhausted`
- `upstream_unavailable`, `upstream_error`

Transport-level admission may instead return errors such as `unauthorized`,
`rate_limited`, `global_rate_limited`, `account_rate_limited`, `queue_full`,
`message_too_large`, or `malformed_json`.

## Idempotency

Request identity is keyed by `(client connection identity, request_id)`.
Client-order identity is reserved against the authenticated client.

- A duplicate request still in flight returns `duplicate_request`.
- A definitive completed result may be returned from the bounded cache.
- A non-definitive transport failure releases identity admission so the caller
  can retry using the same IDs.
- Cross-client reuse of an owned client-order ID is rejected.

Clients should generate stable identities before submission and retain them
through timeout/retry handling. Do not generate a new ID merely because the
client did not observe a response.

## Python API

The synchronous SDK exports:

```python
from hyperliquid_engine import EngineClient, EngineClientError, EngineResponse, Order
from hyperliquid_engine import OrderEvent, iter_order_events
```

`EngineClient.connect()` authenticates automatically. Public operations are:

- `ping()`
- `runtime_info()`
- `place_order()`
- `cancel_order()`

Every method sends one request and waits for one response. `require_ok()` raises
`EngineClientError` when the engine returns an unsuccessful object. The SDK is
synchronous and does not multiplex concurrent requests on one socket.

## Push order / fill events (scaffold)

When `HL_PUSH_ORDER_EVENTS=1` is enabled on the engine (default **off**), the
authenticated connection may receive unsolicited push frames after durable
projection commit. Until the full listener is wired, clients should treat this
as optional and keep request/response place/cancel as the source of truth.

Push frame shape (stable draft):

```json
{
  "ok": true,
  "event": "order",
  "kind": "fill",
  "request_id": "strategy-a-request-1",
  "client_order_id": "strategy-a-order-1",
  "exchange_order_id": "123456",
  "state": "partially_filled",
  "principal_id": "mm-core"
}
```

`kind` is one of `accepted`, `open`, `partially_filled`, `filled`, `canceled`,
`rejected`, `indeterminate`. The Python helper `iter_order_events` consumes
these frames when present and ignores unrelated messages. Strategies must never
resend on `indeterminate`.

Subscribe (client-initiated, reserved):

```json
{"op":"subscribe","channel":"order_events"}
```

Until the engine advertises the flag in `runtime_info`, subscribe may return
`{"error":"unsupported"}`. The SDK stub records intent without requiring the
server push path to be live.