#!/usr/bin/env python3
from __future__ import annotations

import argparse
from datetime import datetime, timezone
from decimal import Decimal
import json
import os
import time
from typing import Any, Callable, Mapping

from hyperliquid_engine import EngineClient, Order

try:
    from scripts import testnet_smoke as safety
except ImportError:  # Direct execution adds scripts/ rather than the repository root.
    import testnet_smoke as safety


LIVE_CONFIRMATION = "I_UNDERSTAND_THIS_RUNS_A_BOUNDED_TESTNET_SOAK"
RUNTIME_OPT_IN_ENV = "HL_TESTNET_SOAK_LIVE_OPT_IN"
RUNTIME_OPT_IN_VALUE = "ENABLE_BOUNDED_TESTNET_SOAK"
DEFAULT_RESULT_PATH = "testnet-soak-result.json"
ABSOLUTE_MAX_ORDER_COUNT = 20
ABSOLUTE_MAX_DURATION_SECONDS = Decimal("900")
ABSOLUTE_MAX_RATE_PER_MINUTE = Decimal("6")


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Run a bounded, cancel-and-reconcile testnet-only soak."
    )
    parser.add_argument("--network", choices=("testnet",), required=True)
    parser.add_argument("--live-confirmation", required=True)
    parser.add_argument("--asset", required=True)
    parser.add_argument("--side", choices=("buy", "sell"), required=True)
    parser.add_argument("--price", required=True)
    parser.add_argument("--size", required=True)
    parser.add_argument("--max-size", required=True)
    parser.add_argument("--max-notional", required=True)
    parser.add_argument("--max-orders", required=True)
    parser.add_argument("--max-duration-seconds", required=True)
    parser.add_argument("--max-rate-per-minute", required=True)
    parser.add_argument("--timeout", default="10")
    parser.add_argument("--result", default=DEFAULT_RESULT_PATH)
    return parser


def _validate(args: argparse.Namespace, env: Mapping[str, str]) -> tuple[safety.SmokeConfig, int, Decimal, Decimal]:
    if args.network != "testnet" or env.get("HL_NETWORK") != "testnet":
        raise safety.SmokeFailure("network_rejected")
    if env.get(safety.PROTECTED_ENV) != safety.PROTECTED_VALUE:
        raise safety.SmokeFailure("protected_environment_required")
    if args.live_confirmation != LIVE_CONFIRMATION:
        raise safety.SmokeFailure("manual_confirmation_required")
    if env.get(RUNTIME_OPT_IN_ENV) != RUNTIME_OPT_IN_VALUE:
        raise safety.SmokeFailure("independent_live_opt_in_required")

    if args.max_orders is None or not args.max_orders.isascii() or not args.max_orders.isdecimal():
        raise safety.SmokeFailure("validation_failed")
    max_orders = int(args.max_orders)
    duration = safety._positive_decimal(args.max_duration_seconds, "max_duration_seconds")
    rate = safety._positive_decimal(args.max_rate_per_minute, "max_rate_per_minute")
    if max_orders < 1 or max_orders > ABSOLUTE_MAX_ORDER_COUNT:
        raise safety.SmokeFailure("count_limit_rejected")
    if duration > ABSOLUTE_MAX_DURATION_SECONDS:
        raise safety.SmokeFailure("duration_limit_rejected")
    if rate > ABSOLUTE_MAX_RATE_PER_MINUTE:
        raise safety.SmokeFailure("rate_limit_rejected")

    # Reuse smoke's order, account, URL and immutable absolute-limit validation only
    # after substituting the independently checked soak authorization.
    smoke_env = dict(env)
    smoke_env[safety.RUNTIME_OPT_IN_ENV] = safety.RUNTIME_OPT_IN_VALUE
    smoke_args = argparse.Namespace(
        network=args.network,
        live_confirmation=safety.LIVE_CONFIRMATION,
        asset=args.asset,
        side=args.side,
        price=args.price,
        size=args.size,
        max_size=args.max_size,
        max_notional=args.max_notional,
        timeout=args.timeout,
    )
    config = safety._validate_environment(smoke_args, smoke_env)
    return config, max_orders, duration, rate


def _document(
    *,
    success: bool,
    category: str,
    account: str | None,
    limits: Mapping[str, Any],
    cycles: list[Mapping[str, Any]],
    invariants: Mapping[str, bool],
    timestamp: datetime,
) -> dict[str, Any]:
    submitted = sum(1 for cycle in cycles if cycle["submission_observed"])
    canceled = sum(1 for cycle in cycles if cycle["cancel_confirmed"])
    reconciled = sum(1 for cycle in cycles if cycle["reconciled_absent"])
    return {
        "schema_version": safety.SCHEMA_VERSION,
        "kind": "testnet_soak",
        "timestamp": timestamp.astimezone(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "network": "testnet",
        "success": success,
        "category": category,
        "dedicated_account": safety._redacted(account) if account else None,
        "limits": dict(limits),
        "counts": {
            "attempted": len(cycles),
            "submitted": submitted,
            "canceled": canceled,
            "reconciled": reconciled,
        },
        "invariants": dict(invariants),
        "cycles": list(cycles),
    }


def run_soak(
    args: argparse.Namespace,
    *,
    environ: Mapping[str, str] | None = None,
    client_factory: safety.ClientFactory = EngineClient,
    run_id_factory: Callable[[], str] = safety._new_run_id,
    monotonic: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
    now: Callable[[], datetime] = lambda: datetime.now(timezone.utc),
) -> tuple[int, dict[str, Any]]:
    env = os.environ if environ is None else environ
    account = env.get(safety.ACCOUNT_ENV)
    category = "validation_failed"
    success = False
    cycles: list[Mapping[str, Any]] = []
    limits: dict[str, Any] = {
        "max_size": None,
        "max_notional": None,
        "max_orders": None,
        "max_duration_seconds": None,
        "max_rate_per_minute": None,
    }
    invariants = {
        "network_attested_each_cycle": False,
        "all_identifiers_unique": False,
        "all_submitted_orders_canceled": False,
        "all_orders_reconciled_absent": False,
        "duration_within_limit": False,
        "rate_within_limit": False,
    }

    try:
        config, max_orders, duration, rate = _validate(args, env)
        account = config.account
        limits.update(
            max_size=safety._canonical(config.max_size),
            max_notional=safety._canonical(config.max_notional),
            max_orders=max_orders,
            max_duration_seconds=safety._canonical(duration),
            max_rate_per_minute=safety._canonical(rate),
        )
        run_id = run_id_factory()
        interval = Decimal("60") / rate
        started = monotonic()
        deadline = started + float(duration)
        identities_seen: set[str] = set()
        category = "authentication_or_ping_failed"
        client = client_factory(
            url=config.engine_url,
            token=config.engine_token,
            timeout=float(config.timeout),
            max_order_size=config.max_size,
            max_order_notional=config.max_notional,
        )
        with client:
            client.ping()
            for sequence in range(1, max_orders + 1):
                target = started + float(interval) * (sequence - 1)
                delay = target - monotonic()
                if delay > 0:
                    if monotonic() + delay > deadline:
                        category = "duration_limit_reached"
                        break
                    sleep(delay)
                if monotonic() > deadline:
                    category = "duration_limit_reached"
                    break

                ids = safety._identities("soak", run_id, sequence)
                if identities_seen.intersection(ids.values()):
                    raise safety.SmokeFailure("identity_collision")
                identities_seen.update(ids.values())
                cycle: dict[str, Any] = {
                    "sequence": sequence,
                    "correlation_ids": {key: safety._redacted(value) for key, value in ids.items()},
                    "submission_observed": False,
                    "cancel_attempted": False,
                    "cancel_confirmed": False,
                    "reconciled_absent": False,
                    "category": "started",
                }
                cycles.append(cycle)
                order_id: int | None = None
                cycle_failure: str | None = None
                cycle_stage = "runtime_attestation_failed"
                try:
                    safety._runtime_attestation(client)
                    cycle_stage = "submission_failed"
                    response = client.place_order(
                        Order(
                            asset=config.asset,
                            is_buy=config.side == "buy",
                            price=safety._canonical(config.price),
                            size=safety._canonical(config.size),
                        ),
                        request_id=ids["request"],
                        client_order_id=ids["client_order"],
                    )
                    cycle["submission_observed"] = True
                    payload = dict(response.payload)
                    order_id = safety._exchange_order_id(payload)
                    cycle_failure = safety._outcome_category(payload)
                    if order_id is None and cycle_failure is None:
                        cycle_failure = "response_invalid"
                except safety.SmokeFailure as exc:
                    cycle_failure = exc.category
                except Exception:
                    cycle_failure = cycle_stage
                finally:
                    cleanup_failure = False
                    if order_id is None:
                        order_id = safety._find_open_order_id(client, ids["client_order"])
                    if order_id is not None:
                        cycle["cancel_attempted"] = True
                        try:
                            cancel = client.cancel_order(
                                config.asset,
                                order_id,
                                request_id=ids["cancel_request"],
                                client_order_id=ids["cancel_client_order"],
                            )
                            if safety._outcome_category(dict(cancel.payload)) is not None:
                                raise safety.SmokeFailure("cleanup_failed")
                            cycle["cancel_confirmed"] = True
                        except Exception:
                            cleanup_failure = True
                    safety._reconcile_absent(client, ids["client_order"], order_id)
                    cycle["reconciled_absent"] = True
                    if cleanup_failure:
                        raise safety.SmokeFailure("cleanup_failed")
                if cycle_failure is not None:
                    cycle["category"] = cycle_failure
                    raise safety.SmokeFailure(cycle_failure)
                if not cycle["cancel_confirmed"]:
                    raise safety.SmokeFailure("cleanup_failed")
                cycle["category"] = "success"

            elapsed = monotonic() - started
            invariants.update(
                network_attested_each_cycle=len(cycles) > 0 and all(c["category"] == "success" for c in cycles),
                all_identifiers_unique=len(identities_seen) == len(cycles) * 4,
                all_submitted_orders_canceled=all(
                    not c["submission_observed"] or c["cancel_confirmed"] for c in cycles
                ),
                all_orders_reconciled_absent=all(c["reconciled_absent"] for c in cycles),
                duration_within_limit=elapsed <= float(duration),
                rate_within_limit=True,
            )
            if len(cycles) != max_orders:
                raise safety.SmokeFailure(category)
            if not all(invariants.values()):
                raise safety.SmokeFailure("invariant_failed")
            category = "success"
            success = True
    except safety.SmokeFailure as exc:
        category = exc.category
    except Exception:
        category = category if category != "validation_failed" else "unexpected_failure"

    document = _document(
        success=success,
        category=category,
        account=account,
        limits=limits,
        cycles=cycles,
        invariants=invariants,
        timestamp=now(),
    )
    return (0 if success else 1), document


def main() -> int:
    args = _parser().parse_args()
    code, document = run_soak(args)
    encoded = json.dumps(document, sort_keys=True, separators=(",", ":"))
    if not safety.write_result(args.result, document):
        print(encoded)
        return 1
    print(encoded)
    return code


if __name__ == "__main__":
    raise SystemExit(main())
