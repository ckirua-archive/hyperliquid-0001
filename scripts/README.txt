Local central-engine rehearsal
===============================

Prerequisites:

* Run from the repository root.
* An already-built, executable central-engine must exist at
  engine/build-cxx26/central-engine (or be supplied with --engine).
* Install the Python package and its websocket-client dependency in the
  active environment: python -m pip install -e ./sdk/python
* Loopback TCP connections and an ephemeral local port must be available.

Exact invocation from the repository root:

    python scripts/local_engine_rehearsal.py --engine ./engine/build-cxx26/central-engine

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

Manual bounded testnet smoke
============================

Prerequisites:

* Use a protected GitHub environment configured only for testnet. Set its
  HL_NETWORK environment variable to exactly testnet.
* Add environment-scoped secrets HL_TESTNET_ENGINE_URL and
  HL_TESTNET_ENGINE_TOKEN for the testnet engine. Add the separate protected
  secret HL_TESTNET_SMOKE_LIVE_OPT_IN with the exact value
  I_UNDERSTAND_THIS_SUBMITS_ONE_TESTNET_ORDER.
* Choose a current testnet asset index and positive price and size. Choose
  conservative positive maximum size and maximum notional values that bound
  that order. The order is rejected locally if either limit is exceeded.
* Keep the protected environment's required-reviewer rules enabled. Never use
  a mainnet engine URL, token, or environment for this workflow.

Exact invocation from the repository root, after assigning the reviewed
testnet values to the shell variables shown:

    gh workflow run testnet-smoke.yml --ref main \
      -f environment="$TESTNET_GITHUB_ENVIRONMENT" \
      -f confirmation=I_UNDERSTAND_THIS_SUBMITS_ONE_TESTNET_ORDER \
      -f asset="$TESTNET_ASSET" -f side="$TESTNET_SIDE" \
      -f price="$TESTNET_PRICE" -f size="$TESTNET_SIZE" \
      -f max_size="$TESTNET_MAX_SIZE" \
      -f max_notional="$TESTNET_MAX_NOTIONAL"

This workflow is manual-only. Submission requires both the typed dispatch
confirmation and the independent protected runtime opt-in secret. The runner
authenticates, pings, submits at most one bounded order, and attempts
cancellation whenever the engine returns an exchange order ID. The uploaded
testnet-smoke-result artifact contains only the timestamp, testnet marker,
result category, hashed correlation IDs, and configured limits; it never
contains credentials, signatures, signed envelopes, tokens, or request bodies.
