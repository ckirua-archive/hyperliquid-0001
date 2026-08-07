# Platform deploy

Unified host story for the HIP-3 trading monorepo:

| Unit | Path | Role |
|---|---|---|
| `central-engine.service` | `deploy/engine/` | Sole writer (orders) |
| `central-engine-proxy.service` | `deploy/engine/` | mTLS public ingress → Unix |
| `hip3-feed.service` | `deploy/feed/` | Public market data |
| Strategies | `strategies/*` | One process per principal; no agent keys |

## Boot order

1. Render policy → `HL_RISK_CONFIG_FILE` (see `scripts/render_engine_policy.py`).
2. Start `central-engine` (kill engaged until ready guards pass).
3. Start proxy only after engine `/ready`.
4. Start `hip3-feed` (independent of engine).
5. Start strategy processes once feed `/ready` and engine `/ready` are green.

## Feed outage

Strategies pause **entries**. Engine continues to accept authenticated **cancels**.

## Mainnet canary

Follow DV3 in `plans/production-readiness/README.md` and
`plans/platform/dv-remaining-gates.md`: one non-marketable order, cancel,
reconcile, 30-minute hold, archive `mainnet-canary-result.json` before raising
ceilings.
