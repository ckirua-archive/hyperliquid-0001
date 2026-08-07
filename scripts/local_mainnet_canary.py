#!/usr/bin/env python3
"""Local mainnet canary: one non-marketable place+cancel under the HL $10 floor.

Loads credential *names* from /root/.env (HIP3_* → HL_*). Requires explicit
HL_ENABLE_LIVE_ORDERS + HL_CONFIRM_MAINNET_LIVE_ORDERS for mainnet live writes.
Hyperliquid rejects perps below ~$10 notional, so the canary uses that floor
(still tiny vs a ~200 USDC account). Never prints secret values. On
indeterminate place outcomes, reconciles open orders and never blind-resends.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.request
from decimal import ROUND_DOWN, Decimal
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ENV_FILE = Path("/root/.env")
DEFAULT_LAB = Path("/tmp/hyperliquid-mainnet-canary-lab")
DEFAULT_ENGINE = ROOT / "engine" / "build-cxx26" / "central-engine"
DEFAULT_RESULT = ROOT / "artifacts" / "dv3" / "mainnet-canary-result.json"
SECRET_REF = "secret://lab/hip3-agent@v1"
PRINCIPAL = "mm-core"
CLIENT_TOKEN = "local-mainnet-canary-token"
# Hyperliquid mainnet rejects orders below $10 notional; canary sits at that floor.
CANARY_MAX_NOTIONAL = Decimal("10")
CANARY_MIN_LIMIT_NOTIONAL = Decimal("10.05")
INFO_URL = "https://api.hyperliquid.xyz/info"


def _load_dotenv(path: Path) -> dict[str, str]:
    env: dict[str, str] = {}
    if not path.is_file():
        return env
    for line in path.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#") or "=" not in stripped:
            continue
        key, value = stripped.split("=", 1)
        key = key.strip()
        value = value.strip().strip("'").strip('"')
        if key:
            env[key] = value
    return env


def _present_names(env: dict[str, str], names: list[str]) -> list[str]:
    return [name for name in names if env.get(name)]


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _redacted(value: str) -> str:
    return f"sha256:{hashlib.sha256(value.encode('utf-8')).hexdigest()[:16]}"


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def _write_registry(path: Path, token: str, principal: str) -> None:
    digest = hashlib.sha256(token.encode("utf-8")).hexdigest()
    now = int(time.time())
    path.write_text(
        f"local-mainnet-canary {principal} {digest} {now - 60} {now + 86400} active true\n",
        encoding="utf-8",
    )
    os.chmod(path, 0o600)


def _write_account_policy(path: Path, account: str) -> None:
    # Ages at engine max (10s). Asset 0 = BTC. Ceilings allow HL $10 min notional.
    path.write_text(
        f"""schema_version: 1
policy_id: local-mainnet-canary
account: "{account}"
network: mainnet
mode: full
startup_kill_switch: true
max_batch_orders: 8
max_account_state_age_ms: 10000
max_market_age_ms: 10000
reference_source: oracle
rate:
  limit: 20
  burst: 5
limits:
  global:
    max_open_orders: 4
    max_reserved_reference_notional: "50"
    max_gross_reference_exposure: "50"
  account:
    max_open_orders: 2
    max_reserved_reference_notional: "20"
    max_gross_reference_exposure: "20"
  principal_default:
    max_open_orders: 2
    max_reserved_reference_notional: "12"
    max_gross_reference_exposure: "12"
assets:
  "0":
    max_order_size: "0.001"
    max_order_notional: "12"
    max_abs_position: "0.001"
    max_abs_exposure: "12"
    max_buy_deviation_bps: 2000
    max_sell_deviation_bps: 2000
""",
        encoding="utf-8",
    )


def _write_principals(path: Path) -> None:
    path.write_text(
        """principals:
  mm-core:
    max_open_orders: 2
    max_reserved_reference_notional: "12"
    max_gross_reference_exposure: "12"
    max_order_size: "0.001"
    max_order_notional: "12"
""",
        encoding="utf-8",
    )


def _wait_ready(health_port: int, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", health_port), timeout=0.3) as sock:
                sock.sendall(
                    b"GET /ready HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
                )
                data = sock.recv(1024).decode("utf-8", errors="replace")
            if data.startswith("HTTP/1.1 200"):
                return
        except OSError:
            pass
        time.sleep(0.2)
    raise TimeoutError(f"engine /ready not 200 on :{health_port}")


def _wait_client(client_sock: Path, token: str, timeout: float) -> Any:
    sys.path.insert(0, str(ROOT / "sdk" / "python"))
    from hyperliquid_engine import EngineClient

    deadline = time.monotonic() + timeout
    last_error: Exception | None = None
    while time.monotonic() < deadline:
        if not client_sock.exists():
            time.sleep(0.05)
            continue
        try:
            client = EngineClient(
                url="ws://localhost/v1/orders",
                token=token,
                unix_socket=str(client_sock),
                timeout=2.0,
            )
            client.connect()
            client.ping()
            return client
        except Exception as exc:  # noqa: BLE001
            last_error = exc
            time.sleep(0.1)
    raise TimeoutError(
        f"engine client socket not accepting ({type(last_error).__name__ if last_error else 'unknown'})"
    )


def _stop_process(proc: subprocess.Popen[bytes] | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def _canary_order(asset: int) -> tuple[str, str, str, Decimal]:
    """Return (side, price, size, reference) for a non-marketable ~$10 buy.

    Hyperliquid rejects limit notional below $10; size is rounded up from the
    limit price so price*size clears that floor while staying near the cap.
    """
    from decimal import ROUND_UP

    body = json.dumps({"type": "metaAndAssetCtxs"}).encode()
    req = urllib.request.Request(
        INFO_URL, data=body, headers={"Content-Type": "application/json"}
    )
    with urllib.request.urlopen(req, timeout=20) as response:
        meta = json.loads(response.read())
    universe = meta[0]["universe"]
    ctx = meta[1][asset]
    name = universe[asset]["name"]
    sz_decimals = int(universe[asset]["szDecimals"])
    ref = Decimal(str(ctx.get("midPx") or ctx.get("markPx") or ctx["oraclePx"]))
    quant = Decimal(10) ** -sz_decimals
    # 10% below mid — non-marketable, well inside HL's 95% band / policy 2000 bps.
    tick = Decimal("1") if ref >= 1000 else Decimal("0.01")
    price = (ref * Decimal("0.90")).quantize(tick, rounding=ROUND_DOWN)
    if price <= 0:
        raise RuntimeError(f"computed canary price non-positive for {name}")
    size = (CANARY_MIN_LIMIT_NOTIONAL / price).quantize(quant, rounding=ROUND_UP)
    if size <= 0 or price * size < CANARY_MAX_NOTIONAL:
        raise RuntimeError(
            f"canary size {size} @ {price} below HL $10 floor for {name}"
        )
    return "buy", format(price, "f"), format(size, "f"), ref


def _exchange_order_id(payload: dict[str, Any]) -> int | None:
    raw = payload.get("exchange_order_id")
    if isinstance(raw, int) and raw >= 0:
        return raw
    if isinstance(raw, str) and raw.isdecimal():
        return int(raw)
    return None


def _info_open_oids(user: str, coin: str) -> list[int]:
    body = json.dumps({"type": "openOrders", "user": user}).encode()
    req = urllib.request.Request(
        INFO_URL, data=body, headers={"Content-Type": "application/json"}
    )
    with urllib.request.urlopen(req, timeout=20) as response:
        orders = json.loads(response.read())
    if not isinstance(orders, list):
        return []
    oids: list[int] = []
    for item in orders:
        if not isinstance(item, dict) or item.get("coin") != coin:
            continue
        oid = item.get("oid")
        if isinstance(oid, int):
            oids.append(oid)
        elif isinstance(oid, str) and oid.isdecimal():
            oids.append(int(oid))
    return oids


def _asset_coin(asset: int) -> str:
    body = json.dumps({"type": "meta"}).encode()
    req = urllib.request.Request(
        INFO_URL, data=body, headers={"Content-Type": "application/json"}
    )
    with urllib.request.urlopen(req, timeout=20) as response:
        meta = json.loads(response.read())
    return str(meta["universe"][asset]["name"])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--env-file", type=Path, default=DEFAULT_ENV_FILE)
    parser.add_argument("--lab-dir", type=Path, default=DEFAULT_LAB)
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE)
    parser.add_argument("--result", type=Path, default=DEFAULT_RESULT)
    parser.add_argument("--asset", type=int, default=0)
    parser.add_argument("--startup-timeout", type=float, default=90.0)
    parser.add_argument(
        "--live",
        action="store_true",
        help="submit one bounded mainnet order (requires confirm flags)",
    )
    args = parser.parse_args()

    dotenv = _load_dotenv(args.env_file)
    mapped_present = _present_names(
        dotenv,
        [
            "HIP3_USER",
            "HIP3_AGENT_ADDRESS",
            "HIP3_AGENT_KEY",
            "HIP3_NETWORK",
            "HIP3_WALLET_NAME",
        ],
    )
    if not all(
        name in mapped_present
        for name in ("HIP3_USER", "HIP3_AGENT_ADDRESS", "HIP3_AGENT_KEY")
    ):
        print(
            json.dumps(
                {
                    "success": False,
                    "category": "credentials_missing",
                    "present_hip3_names": mapped_present,
                }
            ),
            file=sys.stderr,
        )
        return 2

    network_in_env = (dotenv.get("HIP3_NETWORK") or "").lower()
    if network_in_env and network_in_env != "mainnet":
        print(
            f"note: HIP3_NETWORK={network_in_env}; this canary forces mainnet",
            file=sys.stderr,
        )

    engine = args.engine.resolve()
    if not engine.is_file() or not os.access(engine, os.X_OK):
        print(f"engine binary missing/not executable: {engine}", file=sys.stderr)
        return 2
    checksum = _sha256_file(engine)

    lab = args.lab_dir.resolve()
    if lab.exists():
        shutil.rmtree(lab)
    lab.mkdir(parents=True, mode=0o700)

    client_sock = lab / "client.sock"
    provider_sock = lab / "secret-provider.sock"
    durable_db = lab / "orders.sqlite3"
    epoch_ledger = lab / "epoch.ledger"
    risk_json = lab / "risk.json"
    registry = lab / "credentials.registry"
    account_yaml = lab / "account.yaml"
    principals_yaml = lab / "principals.yaml"
    provider_ready = lab / "provider.ready"
    engine_log = lab / "central-engine.log"

    _write_account_policy(account_yaml, dotenv["HIP3_USER"])
    _write_principals(principals_yaml)
    _write_registry(registry, CLIENT_TOKEN, PRINCIPAL)
    render = subprocess.run(
        [
            sys.executable,
            str(ROOT / "scripts" / "render_engine_policy.py"),
            "--account",
            str(account_yaml),
            "--principals",
            str(principals_yaml),
            "--out",
            str(risk_json),
        ],
        cwd=str(ROOT),
        check=False,
        capture_output=True,
        text=True,
    )
    if render.returncode != 0:
        print(f"policy render failed: {render.stderr}", file=sys.stderr)
        return 1
    os.chmod(risk_json, 0o600)

    side, price, size, reference = _canary_order(args.asset)
    print(
        json.dumps(
            {
                "canary_plan": {
                    "network": "mainnet",
                    "asset": args.asset,
                    "side": side,
                    "price": price,
                    "size": size,
                    "reference": format(reference, "f"),
                    "max_notional": str(CANARY_MAX_NOTIONAL),
                    "live": bool(args.live),
                }
            },
            sort_keys=True,
        ),
        file=sys.stderr,
    )

    provider_env = os.environ.copy()
    provider_env["HIP3_AGENT_KEY"] = dotenv["HIP3_AGENT_KEY"]
    provider = subprocess.Popen(
        [
            sys.executable,
            str(ROOT / "scripts" / "lab_secret_provider.py"),
            "--socket",
            str(provider_sock),
            "--audience",
            "central-engine",
            "--version",
            "v1",
            "--material-env",
            "HIP3_AGENT_KEY",
            "--ready-file",
            str(provider_ready),
        ],
        cwd=str(ROOT),
        env=provider_env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    engine_proc: subprocess.Popen[bytes] | None = None
    document: dict[str, Any] = {
        "schema_version": 1,
        "kind": "mainnet_canary",
        "network": "mainnet",
        "success": False,
        "category": "lab_startup_failed",
        "binary_sha256": checksum,
        "live": bool(args.live),
        "credential_names_present": mapped_present,
        "dedicated_account": _redacted(dotenv.get("HIP3_WALLET_NAME") or "local-hip3"),
        "lab_dir": str(lab),
        "limits": {
            "max_notional": str(CANARY_MAX_NOTIONAL),
            "max_order_count": 1,
            "asset": args.asset,
            "side": side,
            "price": price,
            "size": size,
        },
    }
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not provider_ready.is_file():
            if provider.poll() is not None:
                raise RuntimeError("secret provider exited early")
            time.sleep(0.05)
        if not provider_ready.is_file():
            raise RuntimeError("secret provider did not become ready")

        health_port = _free_port()
        engine_env = os.environ.copy()
        engine_env.pop("HL_AGENT_KEY", None)
        engine_env.pop("HIP3_AGENT_KEY", None)
        engine_env.update(
            {
                "HL_USER": dotenv["HIP3_USER"],
                "HL_AGENT_ADDRESS": dotenv["HIP3_AGENT_ADDRESS"],
                "HL_SIGNER_SECRET_REF": SECRET_REF,
                "HL_SECRET_PROVIDER_ENDPOINT": f"unix:{provider_sock}",
                "HL_WORKLOAD_IDENTITY_AUDIENCE": "central-engine",
                "HL_NETWORK": "mainnet",
                "HL_ENABLE_LIVE_ORDERS": "1" if args.live else "0",
                "HL_CONFIRM_MAINNET_LIVE_ORDERS": "1" if args.live else "0",
                "HL_PRIVATE_EGRESS_ENABLED": "1",
                "HL_DISENGAGE_STARTUP_KILL": "1",
                "HL_DURABLE_DB_PATH": str(durable_db),
                "HL_EPOCH_LEDGER_PATH": str(epoch_ledger),
                "HL_RISK_CONFIG_FILE": str(risk_json),
                "HL_CLIENT_LISTEN": f"unix:{client_sock}",
                "HL_CLIENT_AUTH_MODE": "bearer",
                "HL_CLIENT_CREDENTIAL_REGISTRY": str(registry),
                "HL_HEALTH_PORT": str(health_port),
                "HL_REQUEST_TIMEOUT_MS": "20000",
                "HL_MAX_RECONNECT_ATTEMPTS": "10",
            }
        )

        log_handle = engine_log.open("wb")
        engine_proc = subprocess.Popen(
            [str(engine)],
            cwd=str(engine.parent),
            env=engine_env,
            stdout=log_handle,
            stderr=subprocess.STDOUT,
        )
        log_handle.close()
        _wait_ready(health_port, args.startup_timeout)

        sys.path.insert(0, str(ROOT / "sdk" / "python"))
        from hyperliquid_engine import EngineClient, Order

        client = _wait_client(client_sock, CLIENT_TOKEN, min(args.startup_timeout, 30.0))
        try:
            runtime = dict(client.runtime_info().payload)
            document["engine_ready"] = True
            document["runtime_network"] = runtime.get("network")
            if runtime.get("network") != "mainnet":
                document["category"] = "runtime_network_rejected"
                raise RuntimeError("runtime network is not mainnet")

            if not args.live:
                document["success"] = True
                document["category"] = "dry_run_ready"
                return 0

            # Reconnect with a longer timeout for place/cancel + risk refresh.
            client.close()
            from hyperliquid_engine import EngineClient as _EC

            client = _EC(
                url="ws://localhost/v1/orders",
                token=CLIENT_TOKEN,
                unix_socket=str(client_sock),
                timeout=30.0,
            )
            client.connect()
            client.ping()
            run_id = secrets.token_hex(8)
            request_id = f"hl-mainnet-canary-request-{run_id}-0001"
            client_order_id = f"hl-mainnet-canary-client-{run_id}-0001"
            cancel_request = f"hl-mainnet-canary-cancel-request-{run_id}-0001"
            # Durable cancel must reuse the place client_order_id (store lookup key).
            cancel_client = client_order_id
            document["correlation_ids"] = {
                "request": _redacted(request_id),
                "client_order": _redacted(client_order_id),
                "cancel_request": _redacted(cancel_request),
                "cancel_client_order": _redacted(cancel_client),
            }
            cleanup = {
                "cancel_attempted": False,
                "cancel_confirmed": False,
                "reconciled_absent": False,
                "submission_observed": False,
            }
            document["cleanup"] = cleanup
            document["category"] = "submission_failed"

            # Avoid require_ok so risk/auth failures stay inspectable.
            place_payload = Order(
                asset=args.asset,
                is_buy=side == "buy",
                price=price,
                size=size,
            ).as_payload()
            place_payload["request_id"] = request_id
            place_payload["client_order_id"] = client_order_id
            place = client._request(
                {"op": "private", "command": {"op": "place_order", **place_payload}}
            )
            place_body = dict(place.payload)
            cleanup["submission_observed"] = True
            document["place_outcome"] = place_body.get("outcome")
            document["place_error"] = place_body.get("error")
            order_id = _exchange_order_id(place_body)
            if place_body.get("ok") is not True or order_id is None:
                document["category"] = (
                    "exchange_rejected"
                    if place_body.get("outcome") == "rejected"
                    else "submission_failed"
                )
                # Indeterminate: never blind-resend. Reconcile via info and
                # cancel any resting canary coin orders discovered.
                coin = _asset_coin(args.asset)
                orphan_oids = _info_open_oids(dotenv["HIP3_USER"], coin)
                document["reconcile_open_oids"] = orphan_oids
                targets = [order_id] if order_id is not None else orphan_oids
                for idx, oid in enumerate(targets):
                    if oid is None:
                        continue
                    cleanup["cancel_attempted"] = True
                    client.cancel_order(
                        args.asset,
                        oid,
                        request_id=f"{cancel_request}-r{idx}",
                        client_order_id=f"{cancel_client}-r{idx}",
                    )
                if place_body.get("outcome") == "indeterminate":
                    document["category"] = "indeterminate_reconciled"
                raise RuntimeError("place did not return exchange_order_id")

            cleanup["cancel_attempted"] = True
            document["category"] = "cleanup_failed"
            # Avoid require_ok so cancel risk/auth failures stay inspectable.
            cancel_payload = {
                "op": "cancel_order",
                "asset": args.asset,
                "order_id": order_id,
                "request_id": cancel_request,
                "client_order_id": cancel_client,
            }
            cancel = client._request(
                {"op": "private", "command": cancel_payload}
            )
            cancel_body = dict(cancel.payload)
            document["cancel_outcome"] = cancel_body.get("outcome")
            document["cancel_error"] = cancel_body.get("error")
            if cancel_body.get("ok") is not True or cancel_body.get("outcome") in {
                "rejected",
                "indeterminate",
            }:
                # Still try info-level reconcile without resending place.
                coin = _asset_coin(args.asset)
                leftover = _info_open_oids(dotenv["HIP3_USER"], coin)
                document["reconcile_open_oids"] = leftover
                raise RuntimeError("cancel failed")
            cleanup["cancel_confirmed"] = True

            opens = client._request(
                {"op": "private", "command": {"op": "open_orders"}}
            ).require_ok()
            open_orders = list(dict(opens.payload).get("open_orders") or [])
            for item in open_orders:
                if not isinstance(item, dict):
                    continue
                if item.get("client_order_id") == client_order_id or str(
                    item.get("exchange_order_id") or item.get("oid")
                ) == str(order_id):
                    raise RuntimeError("order still open after cancel")
            cleanup["reconciled_absent"] = True
            document["category"] = "success"
            document["success"] = True
            document["counts"] = {"attempted": 1, "submitted": 1}
            return 0
        finally:
            client.close()
    except Exception as exc:
        document.setdefault("detail", type(exc).__name__)
        if engine_proc is not None and engine_proc.poll() is not None:
            document["engine_exit"] = engine_proc.returncode
        document["engine_log"] = str(engine_log)
        if engine_log.is_file():
            for line in engine_log.read_text(errors="replace").splitlines()[-40:]:
                lowered = line.lower()
                if any(
                    token in lowered
                    for token in ("key", "secret", "token", "password", "0x")
                ):
                    continue
                print(line, file=sys.stderr)
        return 1
    finally:
        args.result.parent.mkdir(parents=True, exist_ok=True)
        args.result.write_text(
            json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.chmod(args.result, 0o600)
        print(json.dumps(document, sort_keys=True))
        _stop_process(engine_proc)
        _stop_process(provider)


if __name__ == "__main__":
    raise SystemExit(main())
