# Strategy template

Canonical skeleton for a HIP-3 strategy process.

## Rules

1. Connect to `feeds/hip3` (`hip3-feed` C++ binary) for public market data
   (JSON-lines TCP + `/ready` health). Build with
   `cmake -S feeds/hip3 -B feeds/hip3/build && cmake --build feeds/hip3/build`.
2. Connect to `central-engine` via `sdk/python` for all orders.
3. Namespace every `request_id` / `client_order_id` as `{principal}-{ulid}`.
4. Treat `indeterminate` as unresolved — never resend the same intent.
5. Honor engine kill / not-ready: stop new entries; cancels may still flow.
6. **Never** load `HL_AGENT_KEY` or open private Hyperliquid write sockets.

## Layout

- `strategy.py` — minimal dry-run rehearsal loop
- `requirements.txt` — depends on in-repo SDK path

First live strategy packages land beside this template only after Phase 1 DV2
and policy Phase 2 gates.
