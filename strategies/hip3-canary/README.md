# hip3-canary

First strategy package copied from `_template` for continuous-run dry-run proof.

- Principal default: `hip3-canary` (override with `HL_STRATEGY_PRINCIPAL` / `--principal`)
- Refuses `HL_AGENT_KEY`
- Prefer `HL_PRINCIPAL_TOKEN` for engine auth
- Live path only through the engine after DV2 green; this package is dry-run first

## Dry-run rehearsal

```bash
python3 strategies/hip3-canary/strategy.py --skip-feed --dry-run-order \
  --engine-url ws://127.0.0.1:8080 --engine-token "$HL_PRINCIPAL_TOKEN"
```

Without a running lab engine, use `--skip-feed` without `--dry-run-order` for idle smoke.
