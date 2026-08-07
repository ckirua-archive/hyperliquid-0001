# Python SDK (`hyperliquid_engine`)

Typed synchronous client for `central-engine`. Advisory local size/notional
caps only — authoritative risk lives in the engine + `policy/`.

```bash
python3 -m pip install -e ./sdk/python
```

Strategies must never load `HL_AGENT_KEY`. Use namespaced
`request_id` / `client_order_id` values (`{principal}-{ulid}`).
