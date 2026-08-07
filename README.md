# HIP-3 trading platform

Self-contained monorepo for Hyperliquid HIP-3 trading: one account writer
(`central-engine`), public market data, strategy runtimes, shared policy/SDK,
and a unified deploy stack.

> [!CAUTION]
> This software can submit real orders. Testnet and dry-run mode are the
> defaults. Do not enable live orders until credentials, limits, monitoring,
> and the protected testnet smoke workflow have been reviewed. Strategies never
> hold `HL_AGENT_KEY` and never open private write WebSockets to Hyperliquid.

## Package map

| Package | Owns |
|---|---|
| [`engine/`](engine/) | Auth, admission, signing, durable idempotency, server risk, reconciliation, health |
| [`sdk/python/`](sdk/python/) | Typed client, identity helpers, advisory local caps |
| [`feeds/hip3/`](feeds/hip3/) | Public HIP-3 book/trades/universe and local serve protocol |
| [`strategies/`](strategies/) | Signal → intent; consume feed; submit via SDK |
| [`policy/`](policy/) | Versioned account + principal limits for the engine |
| [`deploy/`](deploy/) | systemd/proxy/firewall/monitoring for engine and feed |

**Boundary rule:** market data may be consumed directly from `feeds/hip3`. All
**orders** go engine-only. Account rate limits and exposure are enforced only
in the engine (policy-backed).

## Build

### Engine (CMake, GCC 16+ with C++26 reflection)

```bash
cmake -S engine -B engine/build-cxx26 -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-16
cmake --build engine/build-cxx26 --parallel
ctest --test-dir engine/build-cxx26 --output-on-failure
```

### Python SDK

```bash
python3 -m pip install -e ./sdk/python
```

### HIP-3 feed (C++, CMake)

```bash
cmake -S feeds/hip3 -B feeds/hip3/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build feeds/hip3/build --parallel
ctest --test-dir feeds/hip3/build --output-on-failure
```

## Safe local rehearsal

```bash
python3 -m pip install -e ./sdk/python
python3 scripts/local_engine_rehearsal.py \
  --engine ./engine/build-cxx26/central-engine
```

## Documentation

- [AGENTS.md](AGENTS.md) — ownership and sole-writer invariants
- [Architecture](docs/architecture.md)
- [Configuration](docs/configuration.md)
- [Client protocol](docs/protocol.md)
- [Development](docs/development.md)
- [Production readiness](plans/production-readiness/README.md)
- [Platform roadmap](plans/platform/README.md)

## Release gates

CI builds the engine with the pinned GCC 16 toolchain and runs Release,
ASan/UBSan, TSan, and reproducibility gates. Protected testnet smoke/soak are
manual workflows. See `.github/workflows/`.
