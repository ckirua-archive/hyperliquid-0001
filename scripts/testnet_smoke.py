#!/usr/bin/env python3
from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import stat
from typing import Any, Callable, Mapping, Protocol

from hyperliquid_engine import EngineClient, Order


LIVE_CONFIRMATION = "I_UNDERSTAND_THIS_SUBMITS_ONE_TESTNET_ORDER"
RUNTIME_OPT_IN_ENV = "HL_TESTNET_SMOKE_LIVE_OPT_IN"
RUNTIME_OPT_IN_VALUE = "ENABLE_BOUNDED_TESTNET_SMOKE"
PROTECTED_ENV = "HL_TESTNET_PROTECTED_ENVIRONMENT"
PROTECTED_VALUE = "approved"
ACCOUNT_ENV = "HL_TESTNET_DEDICATED_ACCOUNT"
DEFAULT_RESULT_PATH = "testnet-smoke-result.json"
ABSOLUTE_MAX_SIZE = Decimal("1")
ABSOLUTE_MAX_NOTIONAL = Decimal("100")
ABSOLUTE_MAX_TIMEOUT_SECONDS = Decimal("30")
SCHEMA_VERSION = 1
_ID_RE = re.compile(r"\Ahl-testnet-(?:smoke|soak)-(?:request|client|cancel-request|cancel-client)-[0-9a-f]{16}-[0-9]{4}\Z")


class SmokeFailure(Exception):
    def __init__(self, category: str) -> None:
        super().__init__(category)
        self.category = category


class ClientFactory(Protocol):
    def __call__(self, **kwargs: Any) -> Any: ...


@dataclass(frozen=True, slots=True)
class SmokeConfig:
    asset: int
    side: str
    price: Decimal
    size: Decimal
    max_size: Decimal
    max_notional: Decimal
    timeout: Decimal
    account: str
    engine_url: str
    engine_token: str


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Submit and clean up one independently authorized, bounded testnet order."
    )
    parser.add_argument("--network", choices=("testnet",), required=True)
    parser.add_argument("--live-confirmation", required=True)
    parser.add_argument("--asset", required=True)
    parser.add_argument("--side", choices=("buy", "sell"), required=True)
    parser.add_argument("--price", required=True)
    parser.add_argument("--size", required=True)
    parser.add_argument("--max-size", required=True)
    parser.add_argument("--max-notional", required=True)
    parser.add_argument("--timeout", default="10")
    parser.add_argument("--result", default=DEFAULT_RESULT_PATH)
    return parser


def _positive_decimal(value: str | None, _name: str) -> Decimal:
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
    normalized = value.normalize()
    text = format(normalized, "f")
    return "0" if text in {"-0", ""} else text


def _redacted(value: str) -> str:
    digest = hashlib.sha256(value.encode("utf-8")).hexdigest()[:16]
    return f"sha256:{digest}"


def _new_run_id() -> str:
    return secrets.token_hex(8)


def _identities(kind: str, run_id: str, sequence: int) -> dict[str, str]:
    if kind not in {"smoke", "soak"} or not re.fullmatch(r"[0-9a-f]{16}", run_id):
        raise SmokeFailure("internal_identity_failed")
    suffix = f"{run_id}-{sequence:04d}"
    values = {
        "request": f"hl-testnet-{kind}-request-{suffix}",
        "client_order": f"hl-testnet-{kind}-client-{suffix}",
        "cancel_request": f"hl-testnet-{kind}-cancel-request-{suffix}",
        "cancel_client_order": f"hl-testnet-{kind}-cancel-client-{suffix}",
    }
    if sequence < 1 or sequence > 9999 or not all(_ID_RE.fullmatch(v) for v in values.values()):
        raise SmokeFailure("internal_identity_failed")
    return values


def _exchange_order_id(payload: Any) -> int | None:
    if not isinstance(payload, Mapping) or "exchange_order_id" not in payload:
        return None
    raw = payload["exchange_order_id"]
    if isinstance(raw, bool):
        raise SmokeFailure("response_invalid")
    if isinstance(raw, int):
        order_id = raw
    elif isinstance(raw, str) and raw.isascii() and raw.isdecimal() and len(raw) <= 20:
        order_id = int(raw)
    else:
        raise SmokeFailure("response_invalid")
    if order_id < 0 or order_id > 18_446_744_073_709_551_615:
        raise SmokeFailure("response_invalid")
    return order_id


def _validate_environment(args: argparse.Namespace, env: Mapping[str, str]) -> SmokeConfig:
    if args.network != "testnet" or env.get("HL_NETWORK") != "testnet":
        raise SmokeFailure("network_rejected")
    if env.get(PROTECTED_ENV) != PROTECTED_VALUE:
        raise SmokeFailure("protected_environment_required")
    if args.live_confirmation != LIVE_CONFIRMATION:
        raise SmokeFailure("manual_confirmation_required")
    if env.get(RUNTIME_OPT_IN_ENV) != RUNTIME_OPT_IN_VALUE:
        raise SmokeFailure("independent_live_opt_in_required")

    account = env.get(ACCOUNT_ENV, "")
    if not account or len(account) > 128 or any(ord(char) < 33 or ord(char) > 126 for char in account):
        raise SmokeFailure("dedicated_account_required")
    if args.asset is None or not args.asset.isascii() or not args.asset.isdecimal():
        raise SmokeFailure("validation_failed")
    asset = int(args.asset)
    if asset > 2_147_483_647:
        raise SmokeFailure("validation_failed")

    price = _positive_decimal(args.price, "price")
    size = _positive_decimal(args.size, "size")
    max_size = _positive_decimal(args.max_size, "max_size")
    max_notional = _positive_decimal(args.max_notional, "max_notional")
    timeout = _positive_decimal(args.timeout, "timeout")
    if max_size > ABSOLUTE_MAX_SIZE or max_notional > ABSOLUTE_MAX_NOTIONAL:
        raise SmokeFailure("absolute_limit_rejected")
    if size > max_size or price * size > max_notional:
        raise SmokeFailure("order_limit_rejected")
    if timeout > ABSOLUTE_MAX_TIMEOUT_SECONDS:
        raise SmokeFailure("duration_limit_rejected")

    engine_url = env.get("HL_TESTNET_ENGINE_URL", "")
    engine_token = env.get("HL_TESTNET_ENGINE_TOKEN", "")
    if not engine_url or not engine_token:
        raise SmokeFailure("credentials_required")
    lowered_url = engine_url.lower()
    if "mainnet" in lowered_url or "api.hyperliquid.xyz" in lowered_url:
        raise SmokeFailure("network_rejected")
    return SmokeConfig(
        asset=asset,
        side=args.side,
        price=price,
        size=size,
        max_size=max_size,
        max_notional=max_notional,
        timeout=timeout,
        account=account,
        engine_url=engine_url,
        engine_token=engine_token,
    )


def _runtime_attestation(client: Any) -> None:
    payload = dict(client.runtime_info().payload)
    if payload.get("network") != "testnet":
        raise SmokeFailure("runtime_network_rejected")


def _open_orders(client: Any) -> list[Mapping[str, Any]]:
    if hasattr(client, "open_orders"):
        payload = client.open_orders().payload
    else:
        payload = client._request(  # The packaged client has no public read-only helper yet.
            {"op": "private", "command": {"op": "open_orders"}}
        ).require_ok().payload
    if not isinstance(payload, Mapping) or not isinstance(payload.get("open_orders"), list):
        raise SmokeFailure("reconciliation_failed")
    orders = payload["open_orders"]
    if any(not isinstance(item, Mapping) for item in orders):
        raise SmokeFailure("reconciliation_failed")
    return orders


def _find_open_order_id(client: Any, client_order_id: str) -> int | None:
    for item in _open_orders(client):
        observed_client = item.get("client_order_id", item.get("cloid"))
        if observed_client != client_order_id:
            continue
        candidate = item.get("exchange_order_id", item.get("order_id", item.get("oid")))
        if candidate is None:
            raise SmokeFailure("reconciliation_failed")
        return _exchange_order_id({"exchange_order_id": candidate})
    return None


def _reconcile_absent(client: Any, client_order_id: str, order_id: int | None) -> None:
    for item in _open_orders(client):
        observed_client = item.get("client_order_id", item.get("cloid"))
        if observed_client == client_order_id:
            raise SmokeFailure("cleanup_failed")
        candidate = item.get("exchange_order_id", item.get("order_id", item.get("oid")))
        if order_id is not None and str(candidate) == str(order_id):
            raise SmokeFailure("cleanup_failed")


def _outcome_category(payload: Mapping[str, Any]) -> str | None:
    outcome = payload.get("outcome")
    if outcome == "indeterminate" or payload.get("reconciliation_required") is True:
        return "indeterminate_outcome"
    if payload.get("ok") is False or outcome == "rejected":
        return "exchange_rejected"
    return None


def _result_document(
    *,
    success: bool,
    category: str,
    account: str | None,
    correlations: Mapping[str, str],
    limits: Mapping[str, Any],
    cleanup: Mapping[str, Any],
    timestamp: datetime,
) -> dict[str, Any]:
    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "testnet_smoke",
        "timestamp": timestamp.astimezone(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "network": "testnet",
        "success": success,
        "category": category,
        "dedicated_account": _redacted(account) if account else None,
        "correlation_ids": {key: _redacted(value) for key, value in correlations.items()},
        "limits": dict(limits),
        "counts": {"attempted": 1 if correlations else 0, "submitted": 1 if cleanup.get("submission_observed") else 0},
        "cleanup": dict(cleanup),
    }


def run_smoke(
    args: argparse.Namespace,
    *,
    environ: Mapping[str, str] | None = None,
    client_factory: ClientFactory = EngineClient,
    run_id_factory: Callable[[], str] = _new_run_id,
    now: Callable[[], datetime] = lambda: datetime.now(timezone.utc),
) -> tuple[int, dict[str, Any]]:
    env = os.environ if environ is None else environ
    category = "validation_failed"
    account: str | None = env.get(ACCOUNT_ENV)
    correlations: dict[str, str] = {}
    limits: dict[str, Any] = {
        "max_size": None,
        "max_notional": None,
        "max_duration_seconds": str(ABSOLUTE_MAX_TIMEOUT_SECONDS),
        "max_order_count": 1,
    }
    cleanup: dict[str, Any] = {
        "cancel_attempted": False,
        "cancel_confirmed": False,
        "reconciled_absent": False,
        "submission_observed": False,
    }
    success = False

    try:
        config = _validate_environment(args, env)
        account = config.account
        limits.update(
            max_size=_canonical(config.max_size),
            max_notional=_canonical(config.max_notional),
            max_duration_seconds=_canonical(config.timeout),
        )
        correlations = _identities("smoke", run_id_factory(), 1)
        client = client_factory(
            url=config.engine_url,
            token=config.engine_token,
            timeout=float(config.timeout),
            max_order_size=config.max_size,
            max_order_notional=config.max_notional,
        )
        with client:
            category = "authentication_or_ping_failed"
            client.ping()
            category = "runtime_attestation_failed"
            _runtime_attestation(client)
            order_id: int | None = None
            submission_failure: str | None = None
            try:
                category = "submission_failed"
                response = client.place_order(
                    Order(
                        asset=config.asset,
                        is_buy=config.side == "buy",
                        price=_canonical(config.price),
                        size=_canonical(config.size),
                    ),
                    request_id=correlations["request"],
                    client_order_id=correlations["client_order"],
                )
                cleanup["submission_observed"] = True
                payload = dict(response.payload)
                order_id = _exchange_order_id(payload)
                submission_failure = _outcome_category(payload)
                if order_id is None and submission_failure is None:
                    submission_failure = "response_invalid"
            except SmokeFailure as exc:
                submission_failure = exc.category
            except Exception:
                submission_failure = "submission_failed"
            finally:
                cleanup_failure = False
                if order_id is None:
                    category = "reconciliation_failed"
                    order_id = _find_open_order_id(client, correlations["client_order"])
                if order_id is not None:
                    cleanup["cancel_attempted"] = True
                    category = "cleanup_failed"
                    try:
                        cancel = client.cancel_order(
                            config.asset,
                            order_id,
                            request_id=correlations["cancel_request"],
                            client_order_id=correlations["cancel_client_order"],
                        )
                        cancel_payload = dict(cancel.payload)
                        if _outcome_category(cancel_payload) is not None:
                            raise SmokeFailure("cleanup_failed")
                        cleanup["cancel_confirmed"] = True
                    except Exception:
                        cleanup_failure = True
                category = "reconciliation_failed"
                _reconcile_absent(client, correlations["client_order"], order_id)
                cleanup["reconciled_absent"] = True
                if cleanup_failure:
                    raise SmokeFailure("cleanup_failed")
            if submission_failure is not None:
                raise SmokeFailure(submission_failure)
            if not cleanup["cancel_confirmed"]:
                raise SmokeFailure("cleanup_failed")
            category = "success"
            success = True
    except SmokeFailure as exc:
        category = exc.category
    except Exception:
        # Exception text is deliberately excluded because transports often embed credentials.
        category = category if category != "validation_failed" else "unexpected_failure"

    document = _result_document(
        success=success,
        category=category,
        account=account,
        correlations=correlations,
        limits=limits,
        cleanup=cleanup,
        timestamp=now(),
    )
    return (0 if success else 1), document


def write_result(path: str, document: Mapping[str, Any]) -> bool:
    encoded = json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n"
    target = Path(path)
    try:
        if target.is_symlink():
            return False
        target.write_text(encoded, encoding="utf-8")
        target.chmod(stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        return False
    return True


def main() -> int:
    args = _parser().parse_args()
    code, document = run_smoke(args)
    encoded = json.dumps(document, sort_keys=True, separators=(",", ":"))
    if not write_result(args.result, document):
        print(encoded)
        return 1
    print(encoded)
    return code


if __name__ == "__main__":
    raise SystemExit(main())
