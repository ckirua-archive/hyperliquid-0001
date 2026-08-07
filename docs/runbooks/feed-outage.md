# Feed outage

## Symptoms

- `hip3-feed` `/ready` returns non-200
- Strategies report missing market data
- Platform alert `Hip3FeedNotReady`

## Immediate actions

1. Confirm engine `/ready` and kill-switch state — **cancels must remain available**.
2. Pause strategy **entries** (template already treats feed-not-ready as pause).
3. Do not restart the engine solely for a feed outage.
4. Check public Hyperliquid WS/info reachability from the feed host.
5. Review `journalctl -u hip3-feed` for upstream close / discovery errors.

## Recovery

1. Restore feed; wait for `/ready` 200.
2. Resume strategy entries only after feed and engine are both ready.
3. Reconcile open orders via engine queries before re-arming quotes.
