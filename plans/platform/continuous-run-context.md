# Continuous full-DV run context

**Branch:** `production-readiness-planning`  
**Repo:** `arathi-mercat/hyperliquid`  
**Started:** 2026-08-07  
**Orchestrator:** continuous-run parent (this checkout)

Read this file first on every lane; append results before exit.

## Current wave / gate

| Field | Value |
|---|---|
| Wave | **Local DV2 lab** (CI/GitHub protected envs deferred forever for this run) |
| Gate G1 | **GREEN with explicit deferrals** (see Blockers / Deferrals) |
| Gate G2 | **PARTIAL** — local dry-run smoke **PASS**; live testnet place/cancel **blocked** (wallet absent on testnet) |
| Gate DV3 | **deferred** (`HIP3_NETWORK=mainnet` but no mainnet confirm intent) |
| Release binary checksum (frozen) | `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Local lab binary (this run) | `engine/build-cxx26/central-engine` sha256 `580fb3d966f9cf5c05b9558cd319338ef3ffd68ac25de0641b81bd761e6c307d` |
| Provenance | **host-lab** `g++-16` RelWithDebInfo/`engine/build-cxx26/central-engine` (not Docker-pinned GCC 16.1.0 image) |
| Live writers active | none (testnet live attempt did not rest) |

## Credential / environment readiness (names only — no secret values)

### Local `.env` path (active for this run)

| Name | Present? | Notes |
|---|---|---|
| `HIP3_USER` | yes | mapped → `HL_USER` |
| `HIP3_AGENT_ADDRESS` | yes | mapped → `HL_AGENT_ADDRESS` |
| `HIP3_AGENT_KEY` | yes | fed to `lab_secret_provider` only (never inline in engine) |
| `HIP3_NETWORK` | yes | value **mainnet**; lab **forces `HL_NETWORK=testnet`** |
| `HIP3_WALLET_NAME` | yes | dedicated-account label only |
| `HL_*` secrets in `/root/.env` | no | HIP3_* used instead |

**CI / GitHub Environments:** ignored for this run (deferred forever). Local lab: `scripts/local_dv2_lab.py` + `scripts/lab_secret_provider.py`.

### GitHub Environments (API inventory 2026-08-07) — deferred

| Environment (expected) | Present? | Notes |
|---|---|---|
| Protected testnet smoke env | **NO** — `environments.total_count=0` | Not used this run |
| Protected testnet soak env | **NO** | Not used this run |
| `production-release` | **NO** | Deferred |
| Mainnet canary env | **NO** | DV3 deferred |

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

**DV2 CI dispatch attempt (historical):** `gh workflow run testnet-smoke.yml` → HTTP 422. **Superseded by local lab path.**

## Toolchain

| Component | Observed |
|---|---|
| Host `g++-16` | present (experimental 16.0.1) |
| Docker | **absent** — Dockerfile.release matrix deferred |
| ASan/UBSan contracts | **PASS** (`engine/build-asan` — risk/live-order/backpressure/client-auth) |
| TSan contracts | **PASS** (`engine/build-tsan` — risk-config + backpressure) |
| Offline chaos model | **PASS** → `artifacts/dv1/operations-chaos-result.json` |
| Process local rehearsal | **PASS (dry-run)** via `scripts/local_dv2_lab.py` |
| Reproducible Docker build | **DEFERRED** (no Docker) |

## Lane ownership + results

| Lane | Status | Notes |
|---|---|---|
| O | done | context, gates, dispatch attempt |
| W1-P | **green** | `rate.limit`/`burst` embedded; engine admission loads policy rate; `HL_RATE_*` overrides |
| W1-A | **green** | principal/live-write contracts + deploy proxy→principal docs + template `HL_PRINCIPAL_TOKEN` |
| W1-E | **green (scaffold)** | protocol push draft + SDK `OrderEvent`/`subscribe_order_events`; `HL_PUSH_ORDER_EVENTS` flag default off |
| W1-B | **green w/ deferrals** | checksum frozen; ASan/TSan contracts; chaos offline; process rehearsal now unblocked locally |
| W2-S | **partial green** | `strategies/hip3-canary/` idle smoke + agent-key refuse; engine dry-run place/cancel deferred (lab env) |
| DV2 | **partial** | local dry-run **PASS**; live testnet **blocked** (wallet absent on testnet) |
| DV3 | **deferred** | mainnet keys present but no confirm intent |

## Artifact paths

| Artifact | Path / status |
|---|---|
| Release checksum | `artifacts/dv1/central-engine.sha256` → `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Local rehearsal | `artifacts/dv1/local-engine-rehearsal-result.json` (`success:false`, not a pass) |
| Offline chaos | `artifacts/dv1/operations-chaos-result.json` (`success:true`, offline model) |
| `testnet-smoke-result.json` | **PASS dry-run** → `artifacts/dv2/testnet-smoke-result.json` |
| Live attempt (not a pass) | `artifacts/dv2/testnet-live-attempt-result.json` (`testnet_wallet_absent`) |
| Soak / chaos live / deploy rehearsal | **deferred** (need testnet wallet or shortened soak after live green) |
| `mainnet-canary-result.json` | **missing / deferred** |

## Invariants (unchanged)

- Amend/batch disabled
- Strategies never receive `HL_AGENT_KEY` (hip3-canary refuses)
- Live orders only via protected workflows/scripts with caps
- Kill / dry-run defaults fail-closed
- Never claim DV pass without real result JSON

## Blockers / deferrals

1. **Testnet wallet absent for HIP3_*** — official SDK probe: `User or API Wallet does not exist` on testnet. Live place/cancel cannot complete until a testnet user+agent exists (or DV3 mainnet with explicit confirm).
2. **Docker missing** — Docker-pinned Release/repro deferred (owner: W1-B / infra)
3. ~~Secret-provider lab fixtures missing~~ — **resolved locally** via `scripts/lab_secret_provider.py` + `scripts/local_dv2_lab.py`
4. **GitHub Environments empty / workflow_dispatch** — deferred forever for this run (local `.env` path only)
5. **Ceilings** — remain conservative; **no** post-canary policy bump (canary not run)

## Next exact commands (local)

```bash
# Dry-run (engine up + ping/runtime_info):
python3 scripts/local_dv2_lab.py --startup-timeout 90

# Live place/cancel (requires testnet-registered HIP3_USER/agent):
python3 scripts/local_dv2_lab.py --live --startup-timeout 120
# Archives artifacts/dv2/testnet-smoke-result.json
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

### 2026-08-07 — DV2 / DV3 / closeout (CI path)
- DV2 dispatch failed (422 / no envs). No live artifacts.
- DV3 not started. Ceilings unchanged.

### 2026-08-07 — Local DV2 lab (this run)
- Switched DV path to `/root/.env` + `scripts/local_dv2_lab.py` (CI deferred).
- Engine fixes: sync private response ownership; genesis risk ledger; single refresh per evaluate; reserve stamps lease fence; lease expires_at ms compare; WS post uses `serialize_http()` body.
- Dry-run smoke **PASS** → `artifacts/dv2/testnet-smoke-result.json`.
- Live attempt: risk accept + arm, but exchange has no testnet wallet for these keys → `artifacts/dv2/testnet-live-attempt-result.json`.
- DV2 soak/chaos deferred (no successful live place). DV3 deferred (no mainnet confirm).
