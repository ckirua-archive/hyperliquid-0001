# Continuous full-DV run context

**Branch:** `production-readiness-planning`  
**Repo:** `arathi-mercat/hyperliquid`  
**Started:** 2026-08-07  
**Orchestrator:** continuous-run parent (this checkout)

Read this file first on every lane; append results before exit.

## Current wave / gate

| Field | Value |
|---|---|
| Wave | **Closeout** (offline product + DV1 host-lab complete; live DV blocked) |
| Gate G1 | **GREEN with explicit deferrals** (see Blockers / Deferrals) |
| Gate G2 | **RED / blocked** — no DV2 live artifacts |
| Gate DV3 | **not started** (requires G2) |
| Release binary checksum (frozen) | `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Provenance | **host-lab** `g++-16` RelWithDebInfo/`engine/build-cxx26/central-engine` (not Docker-pinned GCC 16.1.0 image) |
| Live writers active | none |

## Credential / environment readiness (names only — no secret values)

### GitHub Environments (API inventory 2026-08-07)

| Environment (expected) | Present? | Notes |
|---|---|---|
| Protected testnet smoke env | **NO** — `environments.total_count=0` | Blocks DV2 smoke |
| Protected testnet soak env | **NO** | Blocks DV2 soak |
| `production-release` | **NO** | Blocks gated release publish |
| Mainnet canary env | **NO** | Blocks DV3 |

### Workflow secret / var **names** required

| Kind | Name |
|---|---|
| var | `HL_TESTNET_PROTECTED_ENVIRONMENT` |
| var | `HL_TESTNET_DEDICATED_ACCOUNT` |
| secret | `HL_TESTNET_ENGINE_URL` |
| secret | `HL_TESTNET_ENGINE_TOKEN` |
| secret | `HL_TESTNET_SMOKE_LIVE_OPT_IN` |
| secret | `HL_TESTNET_SOAK_LIVE_OPT_IN` |

**Concurrency:** `protected-testnet-live-orders`

**DV2 dispatch attempt:** `gh workflow run testnet-smoke.yml` → HTTP 422 (workflow dispatch unavailable on remote workflow id / envs absent). **No smoke artifact claimed.**

## Toolchain

| Component | Observed |
|---|---|
| Host `g++-16` | present (experimental 16.0.1) |
| Docker | **absent** — Dockerfile.release matrix deferred |
| ASan/UBSan contracts | **PASS** (`engine/build-asan` — risk/live-order/backpressure/client-auth) |
| TSan contracts | **PASS** (`engine/build-tsan` — risk-config + backpressure) |
| Offline chaos model | **PASS** → `artifacts/dv1/operations-chaos-result.json` |
| Process local rehearsal | **DEFERRED** → `artifacts/dv1/local-engine-rehearsal-result.json` (`lab_env_incomplete`) |
| Reproducible Docker build | **DEFERRED** (no Docker) |

## Lane ownership + results

| Lane | Status | Notes |
|---|---|---|
| O | done | context, gates, dispatch attempt |
| W1-P | **green** | `rate.limit`/`burst` embedded; engine admission loads policy rate; `HL_RATE_*` overrides |
| W1-A | **green** | principal/live-write contracts + deploy proxy→principal docs + template `HL_PRINCIPAL_TOKEN` |
| W1-E | **green (scaffold)** | protocol push draft + SDK `OrderEvent`/`subscribe_order_events`; `HL_PUSH_ORDER_EVENTS` flag default off |
| W1-B | **green w/ deferrals** | checksum frozen; ASan/TSan contracts; chaos offline; process rehearsal deferred |
| W2-S | **partial green** | `strategies/hip3-canary/` idle smoke + agent-key refuse; engine dry-run place/cancel deferred (lab env) |
| DV2 | **blocked** | no envs/secrets; no result JSON |
| DV3 | **blocked** | requires G2 |

## Artifact paths

| Artifact | Path / status |
|---|---|
| Release checksum | `artifacts/dv1/central-engine.sha256` → `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Local rehearsal | `artifacts/dv1/local-engine-rehearsal-result.json` (`success:false`, not a pass) |
| Offline chaos | `artifacts/dv1/operations-chaos-result.json` (`success:true`, offline model) |
| `testnet-smoke-result.json` | **missing** |
| Soak / chaos live / deploy rehearsal | **missing** |
| `mainnet-canary-result.json` | **missing** |

## Invariants (unchanged)

- Amend/batch disabled
- Strategies never receive `HL_AGENT_KEY` (hip3-canary refuses)
- Live orders only via protected workflows/scripts with caps
- Kill / dry-run defaults fail-closed
- Never claim DV pass without real result JSON

## Blockers / deferrals

1. **GitHub Environments empty** — create protected envs + wire secret/var names before DV2/DV3 (owner: platform ops)
2. **Docker missing** — Docker-pinned Release/repro deferred (owner: W1-B / infra)
3. **Secret-provider lab fixtures missing** — process-level `local_engine_rehearsal` deferred (`HL_SIGNER_SECRET_REF`, durable paths, risk JSON)
4. **workflow_dispatch 422** — remote workflow not dispatchable from this branch/token state until envs+workflow align
5. **Ceilings** — remain conservative; **no** post-canary policy bump (canary not run)

## Next exact commands (when credentials exist)

```bash
# Confirm environments exist:
gh api repos/arathi-mercat/hyperliquid/environments --jq '.environments[].name'

# DV2 smoke (caps enforced by workflow):
gh workflow run testnet-smoke.yml -f environment=<protected> \
  -f confirmation=I_UNDERSTAND_THIS_SUBMITS_ONE_TESTNET_ORDER \
  -f asset=0 -f side=buy -f price=<non-marketable> -f size=0.001 \
  -f max_size=1 -f max_notional=100
# Archive downloaded testnet-smoke-result.json here; only then soak→chaos→deploy rehearsal→DV3.
```

## Append log

### 2026-08-07 — W0 (orchestrator)
- Created context; GH envs=0; Docker absent; g++-16 present.

### 2026-08-07 — W1-P
- Policy YAML `rate.limit`/`burst`; render embeds `rate` in risk JSON; fail-closed invalid rates.
- `RiskPolicy::admission_rate`; `peek_admission_rate_limits`; runtime applies policy rate unless `HL_RATE_*` set.
- Tests: `policy/test_account_ceiling.py`, `risk-config-contracts` (incl. ASan/TSan).

### 2026-08-07 — W1-A
- `live_order_gate` principal without submit capability → forbidden.
- Deploy README proxy→principal binding; template prefers `HL_PRINCIPAL_TOKEN`.

### 2026-08-07 — W1-E
- `docs/protocol.md` push scaffold; SDK `events.py`; `HL_PUSH_ORDER_EVENTS` config flag (default off).

### 2026-08-07 — W1-B / G1
- Frozen checksum `e957e022…8df5`; ASan+TSan contracts green; offline chaos green.
- Process rehearsal deferred (structured JSON, not a fake pass).
- G1 accepted with deferrals above.

### 2026-08-07 — W2-S
- Added `strategies/hip3-canary/`; idle + agent-key refuse OK; live engine dry-run deferred.

### 2026-08-07 — DV2 / DV3 / closeout
- DV2 dispatch failed (422 / no envs). No live artifacts.
- DV3 not started. Ceilings unchanged.
- Closeout: this file is the audit trail; remaining work is credentialed live DV only.
