# Policy

Versioned account and principal limits consumed by `central-engine`.

## Files

| File | Purpose |
|---|---|
| `account.example.yaml` | Account rate ceiling, global risk, kill defaults |
| `principals.example.yaml` | Per-strategy `principal_id`, quotas, max size/notional |

Copy examples to operator-managed paths (never commit populated secrets). The
engine loads a compiled JSON risk document via `HL_RISK_CONFIG_FILE`. Use
`scripts/render_engine_policy.py` to merge the YAML examples into that JSON
shape, then point `HL_RISK_CONFIG_FILE` at the rendered file.

Account ceilings are hard. Sum of principal quotas may exceed the account
ceiling; admission still enforces the account limit.
