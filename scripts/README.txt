Local central-engine rehearsal
===============================

Prerequisites:

* Run from the repository root.
* An already-built, executable central-engine must exist at
  build-cxx26/central-engine (or be supplied with --engine).
* Install the Python package and its websocket-client dependency in the
  active environment: python -m pip install -e .
* Loopback TCP connections and an ephemeral local port must be available.

Exact invocation from the repository root:

    python scripts/local_engine_rehearsal.py --engine ./build-cxx26/central-engine

The script chooses a random 127.0.0.1 WebSocket port, starts the supplied
binary, and always terminates it when the rehearsal succeeds or fails. It
sets HL_NETWORK=testnet and HL_ENABLE_LIVE_ORDERS=0, authenticates with a
local-only token, pings the engine, and submits one bounded dry-run order with
fixed request_id and client_order_id values. It then repeats those IDs and
requires the deterministic cached response.

The key and address embedded in the script are deterministic test fixtures
only:

    private key: 0x0123456789012345678901234567890123456789012345678901234567890123
    address:     0x14791697260e4c9a71f18484c9f997b308e59325

Never replace them with production credentials. The rehearsal is hard-wired
to testnet and live order submission is disabled; it must not be used as a
production trading launcher.
