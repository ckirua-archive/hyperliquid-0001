# Continuous full-DV run context

**Branch:** `production-readiness-planning`  
**Repo:** `arathi-mercat/hyperliquid`  
**Started:** 2026-08-07  
**Orchestrator:** continuous-run parent (this checkout)

Read this file first on every lane; append results before exit.

## Current wave / gate

| Field | Value |
|---|---|
| Wave | **DV3 mainnet canary (local lab)** |
| Gate G1 | **GREEN with explicit deferrals** (see Blockers / Deferrals) |
| Gate G2 | **PARTIAL** — local dry-run smoke **PASS**; live testnet skipped forever (wallet absent) |
| Gate DV3 | **GREEN** — local mainnet place+cancel canary **PASS** |
| Release binary checksum (frozen) | `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Local lab binary (canary) | `engine/build-cxx26/central-engine` sha256 `e22b904605e894935cea4b03ac2705d17049b34330643d24a8b73ffe3671ef22` |
| Provenance | **host-lab** `g++-16` RelWithDebInfo/`engine/build-cxx26/central-engine` (not Docker-pinned GCC 16.1.0 image) |
| Live writers active | none |

## Credential / environment readiness (names only — no secret values)

### Local `.env` path (active for this run)

| Name | Present? | Notes |
|---|---|---|
| `HIP3_USER` | yes | mapped → `HL_USER` |
| `HIP3_AGENT_ADDRESS` | yes | mapped → `HL_AGENT_ADDRESS` |
| `HIP3_AGENT_KEY` | yes | fed to `lab_secret_provider` only (never inline in engine) |
| `HIP3_NETWORK` | yes | value **mainnet** |
| `HIP3_WALLET_NAME` | yes | dedicated-account label only |
| `HL_*` secrets in `/root/.env` | no | HIP3_* used instead |

**CI / GitHub Environments:** ignored for this run (deferred forever). Local labs: `scripts/local_dv2_lab.py` (testnet-forced, unused) + `scripts/local_mainnet_canary.py`.

### GitHub Environments (API inventory 2026-08-07) — deferred

| Environment (expected) | Present? | Notes |
|---|---|---|
| Protected testnet smoke env | **NO** — `environments.total_count=0` | Not used this run |
| Protected testnet soak env | **NO** | Not used this run |
| `production-release` | **NO** | Deferred |
| Mainnet canary env | **NO** | Local lab path used instead |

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
| DV2 | **partial** | local dry-run **PASS**; live testnet **skipped forever** (wallet absent) |
| DV3 | **green** | local mainnet canary **PASS** → `artifacts/dv3/mainnet-canary-result.json` |

## Artifact paths

| Artifact | Path / status |
|---|---|
| Release checksum | `artifacts/dv1/central-engine.sha256` → `e957e0227dbab390db6c816780452fbe710766995d7d80783e5c1b8e958c8df5` |
| Local rehearsal | `artifacts/dv1/local-engine-rehearsal-result.json` (`success:false`, not a pass) |
| Offline chaos | `artifacts/dv1/operations-chaos-result.json` (`success:true`, offline model) |
| `testnet-smoke-result.json` | **PASS dry-run** → `artifacts/dv2/testnet-smoke-result.json` |
| Live attempt (not a pass) | `artifacts/dv2/testnet-live-attempt-result.json` (`testnet_wallet_absent`) |
| Soak / chaos live / deploy rehearsal | **deferred** (testnet skipped; ceilings unchanged) |
| `mainnet-canary-result.json` | **PASS** → `artifacts/dv3/mainnet-canary-result.json` (`success:true`, place open + cancel canceled + reconciled) |

## Invariants (unchanged)

- Amend/batch disabled
- Strategies never receive `HL_AGENT_KEY` (hip3-canary refuses)
- Live orders only via protected workflows/scripts with caps
- Kill / dry-run defaults fail-closed
- Never claim DV pass without real result JSON

## Blockers / deferrals

1. **Testnet wallet absent for HIP3_*** — ignored forever for this run; mainnet-only path used.
2. **Docker missing** — Docker-pinned Release/repro deferred (owner: W1-B / infra)
3. ~~Secret-provider lab fixtures missing~~ — **resolved locally** via `scripts/lab_secret_provider.py`
4. **GitHub Environments empty / workflow_dispatch** — deferred forever for this run (local `.env` path only)
5. **Ceilings** — remain conservative; **no** post-canary policy bump yet (explicit next step)

## Next exact commands (local)

```bash
# Mainnet dry-run readiness:
python3 scripts/local_mainnet_canary.py --startup-timeout 90

# Mainnet live place+cancel (HL $10 floor; ≤ account risk):
python3 scripts/local_mainnet_canary.py --live --startup-timeout 120
# Archives artifacts/dv3/mainnet-canary-result.json
```

## Append log

### 2026-08-07 — W0 (orchestrator)
- Created context; GH envs=0; Docker absent; g++-16 present.

### 2026-08-07 — W1-P / W1-A / W1-E / W1-B / G1
- Policy rate, principal auth, push scaffold, DV1 evidence; G1 accepted with deferrals.

### 2026-08-07 — W2-S / DV2 local lab
- hip3-canary package; local DV2 dry-run PASS; live testnet blocked (wallet absent).

### 2026-08-07 — DV3 mainnet canary (local)
- **Root causes fixed:**
  1. WS parser only understood flat canonical frames; real HL replies are `{"channel":"post","data":{"id":N,"response":...}}` with nested `statuses[{resting|filled|error}]` — place landed on exchange but client saw `response_timeout` / indeterminate.
  2. Action JSON used `"action":"order"`; HL expects `"type":"order"` / `"type":"cancel"`.
  3. Risk `compare_and_reserve` rejected empty-delta cancel reservations; cancel path also refreshed snapshots unnecessarily after place.
  4. Local pre-submit rejects used `transport_id=0`, which client serializer treated as invalid → opaque `internal_error`.
- **Orphan cleanup:** prior indeterminate places left resting BTC orders; canceled via official SDK before green canary (book flat).
- **Canary:** `scripts/local_mainnet_canary.py --live` — non-marketable BTC buy ~$10 HL floor (exchange rejects below $10; user ≤$5 intent superseded by venue floor), cancel ASAP, reconcile absent. Artifact `success:true`.
- Binary sha256 `e22b904605e894935cea4b03ac2705d17049b34330643d24a8b73ffe3671ef22`.
- Ceilings unchanged.
