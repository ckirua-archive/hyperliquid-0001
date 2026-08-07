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

## Proxy → principal binding

Public clients terminate TLS at `central-engine-proxy` (Envoy). The proxy must
forward a single trusted principal identity to the engine Unix listener:

- Set engine `HL_CLIENT_AUTH_MODE=proxy_mtls` and `HL_TRUSTED_PROXY_UID` to the
  proxy service UID.
- Envoy injects exactly one forwarded-principal header that the engine maps to
  `UpgradeRequest::forwarded_principal` (see `engine/include/client_auth.hpp`).
- Operator principals listed in the auth config may receive `can_operate`;
  trading principals receive per-credential `can_submit_orders` from the
  credential registry (`HL_CLIENT_CREDENTIAL_REGISTRY`).
- Shared `HL_CLIENT_TOKEN` is migration-only: once the registry is configured,
  shared-token sessions are `legacy_read_only` and cannot place/cancel live.

Strategies authenticate with a **per-principal** bearer token (`HL_PRINCIPAL_TOKEN`
or `--engine-token`), never with `HL_AGENT_KEY`.

## Feed outage

Strategies pause **entries**. Engine continues to accept authenticated **cancels**.

## Mainnet canary

Follow DV3 in `plans/production-readiness/README.md` and
`plans/platform/dv-remaining-gates.md`: one non-marketable order, cancel,
reconcile, 30-minute hold, archive `mainnet-canary-result.json` before raising
ceilings.

## Local mainnet lab + notebook

Long-lived engine for interactive place/cancel (same HIP3→HL mapping as the canary):

```bash
# Start (writes /tmp/hl-engine-lab.json; token only in lab dir client.token)
python3 scripts/local_mainnet_lab.py start --live --startup-timeout 120

# Notebook: notebooks/place_cancel_canary.ipynb (~$10 non-marketable buy + cancel)

# Stop
python3 scripts/local_mainnet_lab.py stop
```

One-shot canary (starts engine, place+cancel, exits): `scripts/local_mainnet_canary.py --live`.
