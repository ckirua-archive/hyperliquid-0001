#!/usr/bin/env python3
from __future__ import annotations

import argparse
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
import hashlib
import json
import os
from pathlib import Path
import secrets
from typing import Any

from hyperliquid_engine import EngineClient, Order


LIVE_CONFIRMATION = "I_UNDERSTAND_THIS_SUBMITS_ONE_TESTNET_ORDER"
RUNTIME_OPT_IN_ENV = "HL_TESTNET_SMOKE_LIVE_OPT_IN"
DEFAULT_RESULT_PATH = "testnet-smoke-result.json"


class SmokeFailure(Exception):
    def __init__(self, category: str) -> None:
        super().__init__(category)
        self.category = category


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Submit one explicitly authorized, bounded testnet smoke order."
    )
    parser.add_argument("--network")
    parser.add_argument("--live-confirmation")
    parser.add_argument("--asset")
    parser.add_argument("--side")
    parser.add_argument("--price")
    parser.add_argument("--size")
    parser.add_argument("--max-size")
    parser.add_argument("--max-notional")
    parser.add_argument("--timeout", default="10")
    parser.add_argument("--result", default=DEFAULT_RESULT_PATH)
    return parser


def _positive_decimal(value: str | None, name: str) -> Decimal:
    if value is None:
        raise SmokeFailure("validation_failed")
    try:
        parsed = Decimal(value)
    except (InvalidOperation, ValueError):
        raise SmokeFailure("validation_failed") from None
    if not parsed.is_finite() or parsed <= 0:
        raise SmokeFailure("validation_failed")
    return parsed


def _canonical(value: Decimal) -> str:
    return format(value, "f")


def _redacted(value: str) -> str:
    digest = hashlib.sha256(value.encode("ascii")).hexdigest()[:16]
    return f"sha256:{digest}"


def _new_id(kind: str) -> str:
    return f"testnet-smoke-{kind}-{secrets.token_hex(8)}"


def _exchange_order_id(payload: Any) -> int | None:
    if not isinstance(payload, dict) or "exchange_order_id" not in payload:
        return None
    raw = payload["exchange_order_id"]
    if isinstance(raw, bool):
        raise SmokeFailure("cleanup_failed")
    if isinstance(raw, int):
        order_id = raw
    elif isinstance(raw, str) and raw.isascii() and raw.isdecimal() and len(raw) <= 20:
        order_id = int(raw)
    else:
        raise SmokeFailure("cleanup_failed")
    if order_id < 0 or order_id > 18_446_744_073_709_551_615:
        raise SmokeFailure("cleanup_failed")
    return order_id


def _result_document(
    *,
    testnet: bool,
    success: bool,
    category: str,
    correlation_ids: dict[str, str],
    max_size: str | None,
    max_notional: str | None,
) -> dict[str, Any]:
    return {
        "timestamp": datetime.now(timezone.utc).isoformat(timespec="seconds").replace(
            "+00:00", "Z"
        ),
        "testnet": testnet,
        "success": success,
        "category": category,
        "correlation_ids": correlation_ids,
        "limits": {
            "max_size": max_size,
            "max_notional": max_notional,
        },
    }


def main() -> int:
    args = _parser().parse_args()
    request_id = _new_id("request")
    client_order_id = _new_id("client")
    cancel_request_id = _new_id("cancel-request")
    cancel_client_order_id = _new_id("cancel-client")
    correlations = {
        "request": _redacted(request_id),
        "client_order": _redacted(client_order_id),
        "cancel_request": _redacted(cancel_request_id),
        "cancel_client_order": _redacted(cancel_client_order_id),
    }
    testnet = args.network == "testnet"
    max_size_text: str | None = None
    max_notional_text: str | None = None
    category = "validation_failed"
    success = False

    try:
        if not testnet or os.environ.get("HL_NETWORK") != "testnet":
            raise SmokeFailure("network_rejected")
        if args.live_confirmation != LIVE_CONFIRMATION:
            raise SmokeFailure("manual_opt_in_required")
        if os.environ.get(RUNTIME_OPT_IN_ENV) != LIVE_CONFIRMATION:
            raise SmokeFailure("runtime_opt_in_required")

        if args.asset is None or not args.asset.isascii() or not args.asset.isdecimal():
            raise SmokeFailure("validation_failed")
        asset = int(args.asset)
        if asset > 2_147_483_647:
            raise SmokeFailure("validation_failed")
        if args.side not in {"buy", "sell"}:
            raise SmokeFailure("validation_failed")

        price = _positive_decimal(args.price, "price")
        size = _positive_decimal(args.size, "size")
        max_size = _positive_decimal(args.max_size, "max_size")
        max_notional = _positive_decimal(args.max_notional, "max_notional")
        max_size_text = _canonical(max_size)
        max_notional_text = _canonical(max_notional)
        if size > max_size or price * size > max_notional:
            raise SmokeFailure("limit_rejected")

        timeout = _positive_decimal(args.timeout, "timeout")
        if timeout > Decimal("30"):
            raise SmokeFailure("validation_failed")
        engine_url = os.environ.get("HL_TESTNET_ENGINE_URL", "")
        engine_token = os.environ.get("HL_TESTNET_ENGINE_TOKEN", "")
        if not engine_url or not engine_token or "mainnet" in engine_url.lower():
            raise SmokeFailure("configuration_rejected")

        category = "authentication_or_ping_failed"
        client = EngineClient(
            url=engine_url,
            token=engine_token,
            timeout=float(timeout),
            max_order_size=max_size,
            max_order_notional=max_notional,
        )
        with client:
            client.ping()
            category = "runtime_attestation_failed"
            runtime_info = client.runtime_info()
            if runtime_info.payload.get("network") != "testnet":
                raise SmokeFailure("network_rejected")
            category = "submission_failed"
            response = client.place_order(
                Order(
                    asset=asset,
                    is_buy=args.side == "buy",
                    price=_canonical(price),
                    size=_canonical(size),
                ),
                request_id=request_id,
                client_order_id=client_order_id,
            )
            order_id = _exchange_order_id(dict(response.payload))
            if order_id is None:
                raise SmokeFailure("cleanup_failed")
            category = "cleanup_failed"
            client.cancel_order(
                asset,
                order_id,
                request_id=cancel_request_id,
                client_order_id=cancel_client_order_id,
            )
        category = "success"
        success = True
    except SmokeFailure as exc:
        category = exc.category
    except Exception:
        pass

    document = _result_document(
        testnet=testnet,
        success=success,
        category=category,
        correlation_ids=correlations,
        max_size=max_size_text,
        max_notional=max_notional_text,
    )
    encoded = json.dumps(document, sort_keys=True, separators=(",", ":"))
    try:
        Path(args.result).write_text(encoded + "\n", encoding="utf-8")
    except OSError:
        print(encoded)
        return 1
    print(encoded)
    return 0 if success else 1


if __name__ == "__main__":
    raise SystemExit(main())
