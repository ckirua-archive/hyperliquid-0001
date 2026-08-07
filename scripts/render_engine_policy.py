#!/usr/bin/env python3
"""Merge policy YAML into the engine risk JSON document.

The C++ engine loads JSON via HL_RISK_CONFIG_FILE. This bridge keeps human-
editable YAML under policy/ while producing the exact schema consumed by
hyperliquid::risk::parse_and_validate_risk_policy.

Account rate.limit / rate.burst are embedded in the risk document so the
engine can apply them to admission. HL_RATE_LIMIT / HL_BURST remain optional
overrides when set in the process environment.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any


def _load_yaml(path: Path) -> dict[str, Any]:
    try:
        import yaml  # type: ignore
    except ImportError as exc:  # pragma: no cover
        raise SystemExit(
            "PyYAML is required: python3 -m pip install pyyaml"
        ) from exc
    data = yaml.safe_load(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise SystemExit(f"{path}: expected a YAML mapping")
    return data


def _aggregate(block: dict[str, Any], label: str) -> dict[str, Any]:
    required = (
        "max_open_orders",
        "max_reserved_reference_notional",
        "max_gross_reference_exposure",
    )
    missing = [key for key in required if key not in block]
    if missing:
        raise SystemExit(f"{label} missing fields: {missing}")
    return {
        "max_open_orders": int(block["max_open_orders"]),
        "max_reserved_reference_notional": str(
            block["max_reserved_reference_notional"]
        ),
        "max_gross_reference_exposure": str(
            block["max_gross_reference_exposure"]
        ),
    }


def _parse_rate(rate: dict[str, Any]) -> dict[str, float]:
    """Accept rate.limit/burst or legacy account_rate_limit/account_burst."""
    limit = rate.get("limit", rate.get("account_rate_limit"))
    burst = rate.get("burst", rate.get("account_burst"))
    if limit is None or burst is None:
        raise SystemExit(
            "rate requires limit and burst "
            "(or legacy account_rate_limit / account_burst)"
        )
    try:
        limit_f = float(limit)
        burst_f = float(burst)
    except (TypeError, ValueError) as exc:
        raise SystemExit(f"rate.limit/burst must be numeric: {exc}") from exc
    if not (0.0 < limit_f <= 1_000_000.0) or not (0.0 < burst_f <= 1_000_000.0):
        raise SystemExit(
            "rate.limit and rate.burst must be finite values in (0, 1_000_000]"
        )
    return {"limit": limit_f, "burst": burst_f}


def render(account: dict[str, Any], principals: dict[str, Any]) -> dict[str, Any]:
    limits = account.get("limits")
    if not isinstance(limits, dict):
        raise SystemExit("account YAML requires limits.{global,account,principal_default}")

    overrides: dict[str, Any] = {}
    principal_root = principals.get("principals", principals)
    if not isinstance(principal_root, dict):
        raise SystemExit("principals YAML requires a principals mapping")
    for name, body in principal_root.items():
        if not isinstance(body, dict):
            raise SystemExit(f"principal {name!r} must be a mapping")
        overrides[str(name)] = _aggregate(body, f"principal {name}")

    assets = account.get("assets")
    if not isinstance(assets, dict) or not assets:
        raise SystemExit("account YAML requires a non-empty assets mapping")
    rendered_assets: dict[str, Any] = {}
    for asset_key, body in assets.items():
        if not isinstance(body, dict):
            raise SystemExit(f"asset {asset_key!r} must be a mapping")
        rendered_assets[str(asset_key)] = {
            "max_order_size": str(body["max_order_size"]),
            "max_order_notional": str(body["max_order_notional"]),
            "max_abs_position": str(body["max_abs_position"]),
            "max_abs_exposure": str(body["max_abs_exposure"]),
            "max_buy_deviation_bps": int(body["max_buy_deviation_bps"]),
            "max_sell_deviation_bps": int(body["max_sell_deviation_bps"]),
        }

    document: dict[str, Any] = {
        "schema_version": int(account["schema_version"]),
        "policy_id": str(account["policy_id"]),
        "account": str(account["account"]),
        "network": str(account["network"]),
        "mode": str(account["mode"]),
        "startup_kill_switch": bool(account["startup_kill_switch"]),
        "max_batch_orders": int(account["max_batch_orders"]),
        "max_account_state_age_ms": int(account["max_account_state_age_ms"]),
        "max_market_age_ms": int(account["max_market_age_ms"]),
        "reference_source": str(account["reference_source"]),
        "limits": {
            "global": _aggregate(limits["global"], "limits.global"),
            "account": _aggregate(limits["account"], "limits.account"),
            "principal_default": _aggregate(
                limits["principal_default"], "limits.principal_default"
            ),
            "principal_overrides": overrides,
        },
        "assets": rendered_assets,
    }

    rate = account.get("rate")
    if isinstance(rate, dict):
        parsed = _parse_rate(rate)
        document["rate"] = parsed
        document["_render_meta"] = {
            "env_mapping": {
                "HL_RATE_LIMIT": parsed["limit"],
                "HL_BURST": parsed["burst"],
                "HL_RISK_CONFIG_FILE": "<path-to-rendered-json>",
            },
            "note": (
                "HL_RATE_* override policy rate when set; "
                "engine loads rate.limit/burst from risk JSON otherwise"
            ),
        }
    return document


def strip_meta(document: dict[str, Any]) -> tuple[dict[str, Any], dict[str, Any] | None]:
    meta = document.pop("_render_meta", None)
    return document, meta if isinstance(meta, dict) else None


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--account", type=Path, required=True)
    parser.add_argument("--principals", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--print-env",
        action="store_true",
        help="print HL_* mapping hints derived from account.rate (overrides)",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    document = render(_load_yaml(args.account), _load_yaml(args.principals))
    document, meta = strip_meta(document)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(
        json.dumps(document, indent=2, sort_keys=False) + "\n", encoding="utf-8"
    )
    if args.print_env and meta:
        mapping = meta.get("env_mapping", {})
        for key, value in mapping.items():
            if value is not None:
                print(f"{key}={value}")
    print(f"wrote {args.out}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
