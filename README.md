# Hyperliquid Central Engine

A centralized C++ trading gateway for Hyperliquid, with an authenticated
WebSocket client protocol and a small synchronous Python SDK.

> [!CAUTION]
> This software can submit real orders. Testnet and dry-run mode are the
> defaults. Do not enable live orders until credentials, limits, monitoring,
> and the protected testnet smoke workflow have been reviewed.

## What it provides

- Authenticated, rate-limited WebSocket access for local trading clients.
- Hyperliquid account queries over HTTPS.
- secp256k1 signing and correlated private WebSocket submissions.
- Required request and client-order identities for idempotent writes.
- Bounded queues, request deadlines, reconnect, replay, and reconciliation.
- Typed local order state and structured exchange response handling.
- Loopback liveness, readiness, and metrics endpoints.
- A synchronous Python client with optional order-size and notional limits.

The production executable currently submits `place_order` and `cancel_order`
commands upstream. Read-only commands include `runtime_info`, `balances`,
`positions`, and `open_orders`.

## Repository layout

```text
src/
  app/        executable assembly and client WebSocket server
  engine/     authentication, rate limiting, and backpressure
  exchange/   Hyperliquid payloads, signing, HTTP, and WebSocket transport
  orders/     account/order state, identity registry, and reconciliation
  protocol/   client command parsing, queries, and request deduplication
  runtime/    configuration, health, metrics, and observability
include/      public C++ interfaces
python/       hyperliquid_engine Python package
tests/        deterministic C++ contract executables
benchmarks/   engine benchmark
deploy/       systemd unit and environment template
scripts/      local rehearsal, reproducibility, and testnet smoke tooling
```

## Requirements

- GCC 16 or newer with C++26 reflection support
- CMake 3.31 or newer
- Ninja
- Boost.System
- OpenSSL
- nlohmann-json
- msgpack-cxx
- libsecp256k1
- Python 3.10 or newer for the client and operational scripts

The pinned release environment is defined by `Dockerfile.release`.

## Build and test

```bash
cmake -S . -B build-cxx26 -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-16
cmake --build build-cxx26 --parallel
ctest --test-dir build-cxx26 --output-on-failure
```

CMake intentionally rejects compilers without the required reflection
implementation.

## Safe local rehearsal

Install the Python client and run the deterministic testnet dry-run rehearsal:

```bash
python3 -m pip install -e .
python3 scripts/local_engine_rehearsal.py \
  --engine ./build-cxx26/central-engine
```

The rehearsal chooses an ephemeral loopback port, uses fixed test-only
credentials, disables live orders, authenticates, pings the engine, submits one
bounded dry-run order, and verifies deterministic idempotent replay. It never
submits an exchange order.

## Python client

```python
from hyperliquid_engine import EngineClient, Order

with EngineClient(
    "ws://127.0.0.1:8080",
    token="replace-with-local-client-token",
    max_order_size="0.01",
    max_order_notional="25",
) as client:
    client.ping()
    response = client.place_order(
        Order(
            asset=0,
            is_buy=True,
            price="1000",
            size="0.001",
            time_in_force="Gtc",
        ),
        request_id="strategy-a-request-1",
        client_order_id="strategy-a-order-1",
    )
    print(response.payload)
```

The Python limits are client-side safeguards, not substitutes for account-level
exchange limits or deployment controls.

## Running the engine

Start from the testnet-oriented template:

```bash
cp deploy/central-engine.env.example /tmp/central-engine.env
# Populate required values through a protected environment or secret manager.
set -a
. /tmp/central-engine.env
set +a
./build-cxx26/central-engine 8080
```

Required runtime identity values are `HL_USER`, `HL_AGENT_ADDRESS`, and
`HL_AGENT_KEY`. Set a nonempty `HL_CLIENT_TOKEN` for client authentication.
`HL_NETWORK` defaults to `testnet`, and live submission is disabled unless
explicitly enabled.

Never commit a populated environment file. The agent key is used to sign even
in dry-run mode, and dry-run responses contain the resulting signed envelope;
treat those responses as sensitive operational data.

## Documentation

- [Architecture and safety model](docs/architecture.md)
- [Runtime configuration and operations](docs/configuration.md)
- [Client WebSocket protocol](docs/protocol.md)
- [Development and verification](docs/development.md)
- [Operational script instructions](scripts/README.txt)
- [Completed hardening phases and remaining context](FUTURE_PHASES.md)

## Release gates

CI builds with the pinned GCC 16 toolchain and runs:

- Release contract tests
- AddressSanitizer and UndefinedBehaviorSanitizer
- ThreadSanitizer
- Byte-for-byte reproducibility verification
- A separate manual, protected, bounded testnet smoke workflow

See `.github/workflows/release-gates.yml` and
`.github/workflows/testnet-smoke.yml`.