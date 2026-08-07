# feeds/hip3

Public-only HIP-3 market-data process (C++).

## Contract

- Connects to Hyperliquid **public** info/WS endpoints only.
- Discovers HIP-3 universe, ingests trades (subset), normalizes events, and
  serves them locally (TCP/JSON lines by default).
- Exposes `/live` and `/ready` health HTTP on loopback.
- **Never** loads private keys, agent wallets, or submits orders.

Strategies consume this feed independently of engine liveness. Feed outage
should pause strategy entries; the engine can still cancel.

## Build / run

```bash
cmake -S feeds/hip3 -B feeds/hip3/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build feeds/hip3/build --parallel
ctest --test-dir feeds/hip3/build --output-on-failure

./feeds/hip3/build/hip3-feed --help
./feeds/hip3/build/hip3-feed --offline   # local contract / dry skeleton
```

Environment knobs match `deploy/feed/hip3-feed.env.example`
(`HIP3_INFO_URL`, `HIP3_WS_URL`, `HIP3_DEX`, `HIP3_SERVE_ADDR`,
`HIP3_HEALTH_ADDR`, `HIP3_OFFLINE`).

See `deploy/feed/` for the systemd unit template.
