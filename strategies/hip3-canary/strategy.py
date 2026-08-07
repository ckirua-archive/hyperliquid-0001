"""HIP-3 hip3-canary strategy: feed + engine SDK, namespaced IDs, no agent keys.

Consumes in-repo C++ `hip3-feed` for public MD; submits intents via engine SDK.
"""

Dry-run / rehearsal oriented. Does not place live orders unless the engine is
configured for live writes (operators only — never from this process's env).

Authenticate with a per-principal engine token (`HL_PRINCIPAL_TOKEN` preferred;
`HL_CLIENT_TOKEN` is a shared migration fallback and must not be used for live
writes once principal credentials are configured).
"""

from __future__ import annotations

import argparse
import json
import os
import secrets
import socket
import sys
from typing import Any
from urllib.parse import urlsplit

# Prefer in-repo SDK when installed editable; allow path bootstrap otherwise.
try:
    from hyperliquid_engine import EngineClient, EngineClientError, Order
except ImportError:  # pragma: no cover
    sys.path.insert(
        0,
        os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "sdk", "python")
        ),
    )
    from hyperliquid_engine import EngineClient, EngineClientError, Order


PRINCIPAL = os.environ.get("HL_STRATEGY_PRINCIPAL", "hip3-canary")


def namespaced_id(kind: str) -> str:
    """Stable principal-prefixed identity for request_id / client_order_id."""
    return f"{PRINCIPAL}-{kind}-{secrets.token_hex(8)}"


def feed_ready(health_url: str, timeout_s: float = 2.0) -> bool:
    parts = urlsplit(health_url)
    host = parts.hostname or "127.0.0.1"
    port = parts.port or 80
    path = parts.path or "/ready"
    try:
        with socket.create_connection((host, port), timeout=timeout_s) as sock:
            req = (
                f"GET {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n"
            )
            sock.sendall(req.encode())
            data = sock.recv(1024).decode("utf-8", errors="replace")
        return " 200 " in data.split("\r\n", 1)[0]
    except OSError:
        return False


def read_feed_line(host: str, port: int, timeout_s: float = 5.0) -> dict[str, Any] | None:
    with socket.create_connection((host, port), timeout=timeout_s) as sock:
        sock.settimeout(timeout_s)
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0].decode("utf-8", errors="replace").strip()
    if not line:
        return None
    return json.loads(line)


def handle_engine_response(payload: dict[str, Any]) -> None:
    """Never resend on indeterminate / ambiguous outcomes."""
    state = payload.get("state") or payload.get("outcome") or payload.get("status")
    if state == "indeterminate" or payload.get("category") == "indeterminate":
        print("indeterminate outcome — not resending; await reconciliation", flush=True)
        return
    if payload.get("ok") is False and "ready" in str(payload.get("error", "")).lower():
        print("engine not ready — pausing entries", flush=True)
        return
    if payload.get("error") == "kill_switch" or payload.get("code") == "kill_switch":
        print("kill engaged — entries blocked; cancels still allowed via engine", flush=True)
        return
    print(json.dumps(payload, sort_keys=True), flush=True)


def resolve_engine_token(explicit: str) -> str:
    if explicit:
        return explicit
    principal = os.environ.get("HL_PRINCIPAL_TOKEN", "")
    if principal:
        return principal
    return os.environ.get("HL_CLIENT_TOKEN", "")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine-url", default=os.environ.get("ENGINE_WS_URL", "ws://127.0.0.1:8080"))
    parser.add_argument(
        "--engine-token",
        default="",
        help="Principal bearer token (else HL_PRINCIPAL_TOKEN, then HL_CLIENT_TOKEN)",
    )
    parser.add_argument(
        "--principal",
        default=PRINCIPAL,
        help="Principal id used to namespace request/client-order identities",
    )
    parser.add_argument("--feed-host", default=os.environ.get("HIP3_FEED_HOST", "127.0.0.1"))
    parser.add_argument("--feed-port", type=int, default=int(os.environ.get("HIP3_FEED_PORT", "9100")))
    parser.add_argument(
        "--feed-health",
        default=os.environ.get("HIP3_FEED_HEALTH", "http://127.0.0.1:9101/ready"),
    )
    parser.add_argument(
        "--dry-run-order",
        action="store_true",
        help="submit one dry-run place_order through the engine after feed touch",
    )
    parser.add_argument("--skip-feed", action="store_true")
    return parser.parse_args()


def main() -> int:
    if os.environ.get("HL_AGENT_KEY"):
        raise SystemExit(
            "refusing to start: HL_AGENT_KEY must not be present in strategy env"
        )

    args = parse_args()
    global PRINCIPAL
    PRINCIPAL = args.principal

    if not args.skip_feed:
        if not feed_ready(args.feed_health):
            print("feed not ready — entries paused (engine cancels unaffected)", flush=True)
        else:
            event = read_feed_line(args.feed_host, args.feed_port)
            print(f"feed event: {event and event.get('kind')}", flush=True)

    if not args.dry_run_order:
        print("hip3-canary idle (pass --dry-run-order to exercise engine SDK)", flush=True)
        return 0

    token = resolve_engine_token(args.engine_token)
    if not token:
        raise SystemExit(
            "HL_PRINCIPAL_TOKEN / --engine-token required for engine connect "
            "(HL_CLIENT_TOKEN is migration-only)"
        )

    request_id = namespaced_id("req")
    client_order_id = namespaced_id("ord")
    with EngineClient(
        args.engine_url,
        token=token,
        max_order_size="0.01",
        max_order_notional="25",
    ) as client:
        try:
            client.ping()
        except EngineClientError as exc:
            print(f"engine ping failed: {exc}", flush=True)
            return 1
        try:
            response = client.place_order(
                Order(
                    asset=0,
                    is_buy=True,
                    price="1000",
                    size="0.001",
                    time_in_force="Gtc",
                ),
                request_id=request_id,
                client_order_id=client_order_id,
            )
            handle_engine_response(dict(response.payload))
        except EngineClientError as exc:
            handle_engine_response({"ok": False, "error": str(exc)})
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
