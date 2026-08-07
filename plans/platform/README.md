# Platform roadmap status

Living companion to the HIP-3 trading monorepo plan. Tracks what landed in-tree
versus gates that still need credentials or protected environments.

## Phase status

| Phase | Status | Notes |
|---|---|---|
| 0 Monorepo skeleton | Landed | `engine/`, `sdk/python/`, `feeds/hip3`, `strategies/_template`, `policy/`, `deploy/*` |
| 1 Engine production-readiness | Source largely landed; DV open | See [DV remaining gates](dv-remaining-gates.md) |
| 2 Policy-as-config | Landed | YAML examples + render bridge + contract tests |
| 3 feeds/hip3 | Minimal runnable | C++ public MD (`hip3-feed`); expand coverage later |
| 4 Strategy template | Landed | Dry-run only; no live strategy requiring credentials |
| 5 Platform ops | Landed | Unified runbooks + monitoring layout |

## Non-negotiables

- Sole writer: strategies never get agent keys.
- No mainnet live writes until DV3 go/no-go evidence exists.
- Do not merge external feed repos into this tree.
