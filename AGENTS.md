# Agent ownership and invariants

## Sole-writer invariant

- `central-engine` is the **only** process that may sign or submit private
  Hyperliquid write actions for the shared account.
- Strategies **never** receive `HL_AGENT_KEY`, agent wallets, or private write
  WebSocket credentials.
- Strategies submit intents through the engine SDK (authenticated WS or Unix
  socket). Market data comes from `feeds/hip3`, not from the engine.

## Package ownership

| Path | Owner scope | Must not |
|---|---|---|
| `engine/` | Gateway, risk, durability, signing | Strategy logic, public MD fanout |
| `sdk/python/` | Client helpers and advisory caps | Authoritative risk or keys |
| `feeds/hip3/` | Public MD only (C++ `hip3-feed`) | Orders, keys, account state writes; do not pull in external feed repos (e.g. feed-rs) |
| `strategies/*` | Signal → intent | Agent keys, bypassing engine |
| `policy/` | Account + principal ceilings | Hot-path strategy code |
| `deploy/` | Units, proxy, firewall, monitoring | Source invariants |

## Identity conventions

- `principal_id`: stable strategy name (e.g. `mm-core`).
- `request_id`: `{principal}-{ulid}`; durable key `(principal_id, request_id)`.
- `client_order_id`: `{principal}-{ulid}`; unique per account via engine.
- Account rate / risk ceilings in policy are hard limits. Per-principal quotas
  are fairness only; account admission always wins.

## Safety defaults

- Prefer testnet + dry-run. Do not enable mainnet live writes without DV gates.
- Ambiguous upstream outcomes are `indeterminate` — never auto-resend.
- Amend/batch stay disabled until production-readiness plans complete them.
- Kill switch starts engaged; cancels remain available while killed.

## Production-readiness

Engine live-write gates live under `plans/production-readiness/`. Platform
integration and remaining DV documentation live under `plans/platform/`.
