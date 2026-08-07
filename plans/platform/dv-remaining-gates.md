# Remaining deployment-validation (DV) gates

Production-readiness **source** for the engine is largely present under
`engine/` (identity, risk, SQLite durability, lease/fence, principal auth
surfaces, runtime wiring, deploy units, ops scripts). Live-write authorization
still depends on DV evidence that cannot be completed without protected
credentials and a dedicated testnet/mainnet account.

## What is implementable offline (expected in-tree)

- Contract tests for risk, identity, durable store, lease, health, auth
- Policy JSON schema + YAML examples + render bridge
- Deployment unit templates, firewall, monitoring JSON
- Smoke/soak/chaos **scripts** and CI workflow scaffolding
- Dry-run / no-write local rehearsal

## DV gates still open (require credentials / protected env)

Aligned with `plans/production-readiness/README.md` deployment validation:

| Gate | Requirement | Blocker without credentials |
|---|---|---|
| **DV1** | No-write lab: Release/ASan/TSan/repro checksums, proxy mTLS lab, isolated restore, monitoring inject | Full Docker release matrix + signed provenance; lab host |
| **DV2 smoke** | One non-marketable testnet place/cancel ≤ $5 equiv; cleanup proof | Protected testnet account + agent key |
| **DV2 soak** | 2h / 72h soak within caps; restart/replay | Same + long-lived runner |
| **DV2 chaos** | Crash, partition, split-writer, restore drills | Same |
| **DV2 deploy rehearsal** | Exact-checksum no-write canary + rollback | Same |
| **DV3** | Mainnet canary: one non-marketable order, 30m hold, archive evidence | Mainnet account + two-person approval |

## Frozen defaults until DV green

- `HL_NETWORK=testnet` (or dry-run) by default
- Live orders disabled unless explicitly enabled
- Mainnet live requires `HL_CONFIRM_MAINNET_LIVE_ORDERS`
- Kill switch starts engaged
- Amend/batch remain disabled

## How to advance

1. Run Release/sanitizer/repro gates on the pinned GCC 16 image (`engine/Dockerfile.release`).
2. Execute `scripts/testnet_smoke.py` via the protected workflow only.
3. Archive schema-versioned artifacts bound to binary checksum before raising ceilings.
4. Never claim testnet/mainnet pass without the signed result JSON artifacts.
