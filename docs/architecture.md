# Architecture and safety model

## Platform boundary (HIP-3 monorepo)

```mermaid
flowchart TB
  subgraph clients [Strategies]
    SA[strategy]
  end
  subgraph monorepo [hyperliquid monorepo]
    SDK[sdk/python]
    FEED[feeds/hip3]
    ENG[engine/central-engine]
    POL[policy]
  end
  HL[(Hyperliquid HIP-3)]
  SA --> SDK
  SDK -->|authenticated WS or Unix| ENG
  FEED -->|public MD| SA
  FEED -->|public MD only| HL
  ENG -->|signed private WS plus HTTPS| HL
  POL --> ENG
```

Strategies never hold agent keys. Market data may be consumed from `feeds/hip3`;
all orders go through `central-engine`.

## Engine system boundary

`central-engine` is a single-process Boost.Asio application with two network
boundaries:

1. A client-facing WebSocket listener, on port `8080` by default.
2. Hyperliquid HTTPS and private WebSocket transports.

A loopback-only HTTP server exposes operational state separately. The process
uses one `boost::asio::io_context`; asynchronous transport work and signal-driven
shutdown are coordinated through that context.

```mermaid
flowchart LR
    C[Trading client] -->|WebSocket JSON| E[Engine admission]
    E --> R[Command router]
    R -->|read-only| H[Hyperliquid HTTPS info API]
    R -->|place or cancel| I[Identity admission]
    I --> S[Signed action builder]
    S -->|dry run| C
    S -->|live enabled| W[Hyperliquid private WebSocket]
    W --> O[Order state model]
    W --> C
    W -->|successful reconnect| Q[Open-order reconciliation]
    Q --> O
    M[Loopback health HTTP] --> E
```

## Components

### Client engine

`include/engine.hpp` owns the client-facing admission boundary:

- Attaches and detaches client connections.
- Enforces the shared-token authentication handshake.
- Applies per-client token-bucket rate limiting.
- Uses `BackpressureController` for global/account admission and queue bounds.
- Rejects messages larger than 64 KiB.
- Dispatches authenticated private commands asynchronously.
- Keeps user callbacks outside the engine mutex to permit safe reentrancy.

### Command protocol

`CommandRouter` strictly parses a single JSON object, rejects duplicate or
unknown fields, and converts valid commands into typed requests. Read-only
commands are delegated to `ClientQueryHandlers`.

The router contains typed parsing for amend and batch operations, but the
current executable only submits `place_order` and `cancel_order` upstream.
Other parsed write kinds return their local router acknowledgement and must not
be interpreted as exchange execution.

### Signing boundary

Trading decimals remain strings through validation and serialization, avoiding
a binary floating-point round trip before hashing. `SignedActionBuilder` obtains
a strictly increasing millisecond nonce, hashes the action, and delegates
secp256k1 signing to `Secp256k1ActionSigner`.

At startup, the executable derives the signer address from `HL_AGENT_KEY` and
compares it with `HL_AGENT_ADDRESS`. A mismatch leaves the signer unavailable;
write commands then fail with `signer_unavailable`.

### Exchange transport

Read-only account queries use `HttpTransport`. Live place/cancel submissions use
`HyperliquidWebSocketGateway`, which owns:

- Correlated numeric request IDs.
- A bounded pending-request set and write queue.
- Per-request deadlines.
- Structured response parsing.
- Bounded reconnect with exponential backoff.
- Deterministic replay of eligible pending requests.
- Exactly-once callback completion on terminal paths and shutdown.

A successful reconnect invokes reconciliation before replay. A validated open
order snapshot is applied atomically; malformed or incomplete snapshots do not
mutate local order state.

### Identity and order state

Two bounded registries protect write semantics:

- `RequestDeduplicator` keys requests by `(client_id, request_id)`. Definitive
  results may be cached for deterministic retry; retryable transport failures
  release the reservation.
- `ClientOrderRegistry` enforces ownership and uniqueness of
  `client_order_id` values per client.

`OrderStateModel` records typed transitions such as open, partial fill, fill,
cancel, rejection, and reconciliation outcomes. Sequence and identity checks
prevent stale or unrelated events from mutating an order.

### Operations

`HealthState` tracks `starting`, `ready`, `draining`, and `stopped` lifecycle
states. `HealthHttpServer` binds only to `127.0.0.1` and serves `/live`, `/ready`,
and `/metrics`. `EventLogger` writes bounded structured events to stdout.

## Safety invariants

- The default network is testnet.
- Live order submission is opt-in.
- Mainnet live submission requires both the live-order flag and a separate
  mainnet confirmation flag.
- Every runtime place/cancel command requires a request ID and client-order ID.
- Queue depth, request lifetime, reconnect attempts, and backoff are bounded.
- Credentials are not interpolated into configuration diagnostics.
- Health and metrics endpoints bind to loopback.
- Shutdown stops admission and completes pending transport callbacks.

## Sensitive-data boundary

The private key must only enter through a protected environment or secret
manager. Structured logs, health responses, metrics, cached idempotency
responses, and exchange response metadata are designed not to retain private
keys or raw request bodies.

Dry-run behavior needs a stronger operational warning: the engine still signs
the action and returns the serialized signed envelope in the client response.
That response does not contain the private key, but it should not be logged,
persisted, or shared as ordinary application telemetry.

## Startup and shutdown

Startup order:

1. Parse and validate runtime configuration.
2. Construct HTTP transport and signer.
3. Create query, identity, order-state, and reconciliation services.
4. Connect the upstream WebSocket gateway.
5. Construct admission controls and the client engine.
6. Start loopback health HTTP and the client WebSocket listener.
7. Mark readiness.

On `SIGINT` or `SIGTERM`, the process marks itself draining, stops the client
listener, stops health HTTP, closes the upstream gateway, drains the Asio loop,
and finally marks itself stopped.