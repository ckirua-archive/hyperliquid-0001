# feeds/hip3

Public-only HIP-3 market-data process.

## Contract

- Connects to Hyperliquid **public** info/WS endpoints only.
- Discovers HIP-3 universe, ingests book/trades (or a subset), normalizes
  events, and serves them locally (TCP/JSON lines by default).
- Exposes `/live` and `/ready` health HTTP on loopback.
- **Never** loads private keys, agent wallets, or submits orders.

Strategies consume this feed independently of engine liveness. Feed outage
should pause strategy entries; the engine can still cancel.

## Build / run

```bash
cargo build --manifest-path feeds/hip3/Cargo.toml --release
./feeds/hip3/target/release/hip3-feed --help
```

See `deploy/feed/` for the systemd unit template.
