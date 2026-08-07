# Platform operations runbook

Covers engine + feed + strategies on one host/fleet.

## Crash / restart (engine)

See [crash-restart.md](crash-restart.md). Preserve the epoch ledger separately
from the application DB. Never auto-resubmit armed orders.

## Kill switch

See [mainnet-emergency-stop.md](mainnet-emergency-stop.md). Cancels remain
available while exposure-increasing work is blocked.

## Rate-limit pressure

Policy `rate.limit` / `rate.burst` (rendered into `HL_RISK_CONFIG_FILE`) feed the
engine admission token bucket. `HL_RATE_LIMIT` / `HL_BURST` override when set.
Account risk ceilings remain the hard exposure budget. Per-principal quotas are
fairness only. Back off strategies before raising account rate.

## Ambiguous submission

See [ambiguous-submission.md](ambiguous-submission.md). Treat as
`indeterminate` — never resend the same `request_id`.

## Feed outage

See [feed-outage.md](feed-outage.md). Strategies pause entries; engine still
cancels.

## Mainnet canary (DV3)

1. Assemble go/no-go bundle (checksum, risk version, restore evidence).
2. Deploy no-write candidate; verify identity/network/store.
3. Drain old writer; acquire newer fence; reconcile with egress denied.
4. Two-person approval: one non-marketable order ≤ min(policy, $5), cancel ≤ 15s.
5. Hold 30 minutes; archive `mainnet-canary-result.json` before raising ceilings.
