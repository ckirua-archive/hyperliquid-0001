# Runtime configuration and operations

The executable reads configuration from environment variables and accepts the
client WebSocket port as its first positional argument:

```bash
./engine/build-cxx26/central-engine 8080
```

The port defaults to `8080` when omitted. Invalid or missing required runtime
configuration causes startup to fail with a redacted diagnostic.

## Identity and trading controls

| Variable | Required | Default | Meaning |
|---|---:|---|---|
| `HL_USER` | Yes | — | Hyperliquid account address. Must be an Ethereum address with 40 hexadecimal digits and optional `0x` prefix. |
| `HL_AGENT_ADDRESS` | Yes | — | Expected address derived from the agent key. A mismatch makes signing unavailable. |
| `HL_AGENT_KEY` | Yes | — | secp256k1 agent private key. Load only from a protected environment or secret manager. |
| `HL_NETWORK` | No | `testnet` | Exactly `testnet` or `mainnet`. Selects the first-party REST and WebSocket endpoints. |
| `HL_ENABLE_LIVE_ORDERS` | No | disabled | Enables live submission only for `1`, `true`, or `yes`, case-insensitively. |
| `HL_CONFIRM_MAINNET_LIVE_ORDERS` | No | disabled | Additional mainnet live-order gate. Mainnet remains dry-run unless this and `HL_ENABLE_LIVE_ORDERS` are enabled. |
| `HL_CLIENT_TOKEN` | Migration only | empty | Shared token for legacy `auth` messages. When a principal credential registry is configured, shared-token sessions are `legacy_read_only` and **cannot** authorize live writes. Prefer per-principal bearer credentials or proxy mTLS with forwarded principal. |

Dry-run mode still validates and signs place/cancel actions. The response
contains the signed envelope; treat it as sensitive and do not route it into
ordinary logs or telemetry.

## Transport and admission

| Variable | Default | Validated bounds or rule |
|---|---:|---|
| `HL_ENDPOINT_HOST` | Network endpoint | Nonempty valid host; override for proxies or private fixtures. |
| `HL_ENDPOINT_PORT` | `443` | Valid TCP service/port string. |
| `HL_ENDPOINT_TARGET` | `/ws` | Valid absolute WebSocket request target. |
| `HL_MAX_RECONNECT_ATTEMPTS` | `3` | `1..1000` |
| `HL_RECONNECT_INITIAL_BACKOFF_MS` | `100` | Positive, at most one hour. |
| `HL_RECONNECT_MAX_BACKOFF_MS` | `5000` | At least the initial backoff and at most one hour. |
| `HL_RATE_LIMIT` | Policy `rate.limit` else `100` | Finite value in `(0, 1,000,000]`. Overrides policy when set. |
| `HL_BURST` | Policy `rate.burst` else `20` | Finite value in `(0, 1,000,000]`. Overrides policy when set. |
| `HL_MAX_QUEUE_DEPTH` | `128` | `1..1,000,000`; also bounds pending upstream work. |
| `HL_REQUEST_TIMEOUT_MS` | `30000` | Positive, at most 24 hours. |
| `HL_PUSH_ORDER_EVENTS` | No | disabled | Opt-in scaffold for unsolicited order/fill push frames after durable projection. Default off; request/response remains authoritative. |

Production-like defaults are provided in
`deploy/engine/central-engine.env.example`. Do not place credentials in that tracked
file.

## Health and metrics

The operational HTTP server binds to `127.0.0.1` only.

| Route | Success condition | Response status |
|---|---|---|
| `GET /live` | Process is starting, ready, or draining | `200`; stopped is `503` |
| `GET /ready` | Process is ready | `200`; all other lifecycle states are `503` |
| `GET /metrics` | Server is running | `200` |

Unknown routes return `404`, non-GET methods return `405`, and oversized
requests return `413`. Responses are JSON.

Example:

```bash
curl --fail http://127.0.0.1:8081/ready
curl --fail http://127.0.0.1:8081/metrics
```

Metrics include active clients, pending requests, queue depth, reconnect
attempts, upstream latency aggregates, accepted/rejected/timeout counts, and
reconciliation age.

## Safe testnet startup

Use a protected shell or service environment. Placeholder values below are not
valid credentials:

```bash
export HL_NETWORK=testnet
export HL_ENABLE_LIVE_ORDERS=0
export HL_CLIENT_TOKEN='local-client-token'
export HL_HEALTH_PORT=8081
export HL_USER='0x...account address...'
export HL_AGENT_ADDRESS='0x...agent address...'
export HL_AGENT_KEY='0x...protected private key...'

./engine/build-cxx26/central-engine 8080
```

Prefer `scripts/local_engine_rehearsal.py` for local verification because it
supplies deterministic test-only fixtures and hard-disables live orders.

## Mainnet gate

Mainnet selection alone does not enable live submission. All of the following
must be true:

1. `HL_NETWORK=mainnet`
2. `HL_ENABLE_LIVE_ORDERS` is enabled
3. `HL_CONFIRM_MAINNET_LIVE_ORDERS` is enabled
4. The configured agent address matches the address derived from the key
5. The client request passes authentication, admission, identity, and command
   validation

Do not use the testnet smoke workflow against a mainnet URL or environment.

## Policy files → engine config

Human-editable YAML lives under `policy/`. Render to the engine risk JSON schema:

```bash
python3 scripts/render_engine_policy.py \
  --account policy/account.example.yaml \
  --principals policy/principals.example.yaml \
  --out /etc/central-engine/risk.json \
  --print-env
```

| Policy field | Engine binding |
|---|---|
| account + limits + assets | `HL_RISK_CONFIG_FILE` (JSON document) |
| `rate.limit` / `rate.burst` | Engine admission token bucket (embedded in risk JSON); fail-closed if present but invalid |
| `HL_RATE_LIMIT` | Optional override of policy `rate.limit` |
| `HL_BURST` | Optional override of policy `rate.burst` |
| principal overrides | Embedded in risk JSON `limits.principal_overrides` |

Invalid policy fails closed at load. Account ceilings remain hard even when the
sum of principal quotas is higher. When policy omits `rate`, engine defaults
(`100` / `20`) apply unless overridden by `HL_RATE_*`.

## systemd deployment

`deploy/engine/central-engine.service` provides a hardened baseline:

- Dedicated `central-engine` user and group.
- Read-only system protection and private temporary directory.
- CPU, memory, task, file-descriptor, and message-queue limits.
- `SIGTERM` shutdown with bounded startup and stop timeouts.
- Readiness check against the loopback health port.

Install the binary and configuration using deployment-specific ownership:

```text
/usr/local/bin/central-engine
/etc/central-engine/central-engine.env
/var/lib/central-engine
```

The environment file must be readable only by the service identity or its
secret-injection mechanism. Review the supplied limits against expected client
count and traffic before enabling live submission.