#!/usr/bin/env python3
"""No-funds local rehearsal against central-engine (lab).

The production binary loads configuration exclusively from environment
variables (secret-provider ref, durable paths, risk JSON, Unix client listen).
Inline HL_AGENT_KEY is forbidden. This script:

1. Verifies the binary exists and records its SHA-256.
2. Attempts a process-level dry-run only when a complete lab env is present.
3. Otherwise emits a structured deferral result (not a fake pass) and exits 2.

Preferred full lab env (names only — supply via protected shell):

  HL_USER, HL_AGENT_ADDRESS, HL_SIGNER_SECRET_REF,
  HL_SECRET_PROVIDER_ENDPOINT, HL_DURABLE_DB_PATH, HL_EPOCH_LEDGER_PATH,
  HL_RISK_CONFIG_FILE, HL_CLIENT_LISTEN (ws-reachable for this script),
  HL_CLIENT_TOKEN or principal registry, HL_NETWORK=testnet,
  HL_ENABLE_LIVE_ORDERS=0
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
from typing import Any

import websocket

try:
    from hyperliquid_engine import EngineClient, Order
except ImportError:
    sys.path.insert(
        0, str(Path(__file__).resolve().parents[1] / "sdk" / "python")
    )
    from hyperliquid_engine import EngineClient, Order


TEST_ADDRESS = "0x14791697260e4c9a71f18484c9f997b308e59325"
LOCAL_CLIENT_TOKEN = "local-engine-rehearsal-token"
REQUEST_ID = "local-rehearsal-request-001"
CLIENT_ORDER_ID = "local-rehearsal-order-001"

REQUIRED_LAB_ENV = (
    "HL_USER",
    "HL_AGENT_ADDRESS",
    "HL_SIGNER_SECRET_REF",
    "HL_DURABLE_DB_PATH",
    "HL_EPOCH_LEDGER_PATH",
    "HL_RISK_CONFIG_FILE",
)


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _free_local_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def _local_connection(url: str, **options: Any) -> Any:
    options["http_proxy_host"] = None
    options["http_proxy_port"] = None
    return websocket.create_connection(url, **options)


def _wait_until_listening(
    process: subprocess.Popen[bytes], host: str, port: int, timeout: float
) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(
                f"central-engine exited before listening (status {process.returncode})"
            )
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"central-engine did not listen on {host}:{port}")


def _stop(process: subprocess.Popen[bytes]) -> None:
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise RuntimeError(message)


def _rehearse(url: str, token: str, timeout: float) -> None:
    order = Order(
        asset=0,
        is_buy=True,
        price="1",
        size="0.001",
        reduce_only=False,
        time_in_force="Gtc",
    )
    with EngineClient(
        url=url,
        token=token,
        timeout=timeout,
        websocket_factory=_local_connection,
    ) as client:
        ping = client.ping()
        _require(ping.payload.get("ok") is True, "engine ping was not accepted")

        first = client.place_order(
            order,
            request_id=REQUEST_ID,
            client_order_id=CLIENT_ORDER_ID,
        )
        first_payload = dict(first.payload)
        _require(first_payload.get("ok") is True, "dry-run order was not accepted")
        _require(
            first_payload.get("accepted") is True or first_payload.get("dry_run") is True,
            "order response was neither accepted nor marked dry_run",
        )
        _require(first_payload.get("dry_run") is True, "order was not a dry run")
        _require(first_payload.get("request_id") == REQUEST_ID, "lost request_id")
        _require(
            first_payload.get("client_order_id") == CLIENT_ORDER_ID,
            "lost client_order_id",
        )


def _parse_args() -> argparse.Namespace:
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--engine",
        type=Path,
        default=root / "engine" / "build-cxx26" / "central-engine",
        help="path to an already-built central-engine executable",
    )
    parser.add_argument(
        "--startup-timeout",
        type=float,
        default=10.0,
        help="seconds to wait for the local listener (default: 10)",
    )
    parser.add_argument(
        "--result",
        type=Path,
        default=None,
        help="optional path for structured rehearsal result JSON",
    )
    return parser.parse_args()


def main() -> int:
    args = _parse_args()
    if args.startup_timeout <= 0:
        raise ValueError("--startup-timeout must be positive")
    engine = args.engine.expanduser()
    if not engine.is_absolute():
        engine = (Path.cwd() / engine).resolve()
    if not engine.is_file():
        raise FileNotFoundError(f"central-engine executable not found: {engine}")
    if not os.access(engine, os.X_OK):
        raise PermissionError(f"central-engine is not executable: {engine}")

    checksum = _sha256(engine)
    missing = [name for name in REQUIRED_LAB_ENV if not os.environ.get(name)]
    if os.environ.get("HL_AGENT_KEY"):
        result = {
            "schema_version": 1,
            "kind": "local_engine_rehearsal",
            "success": False,
            "category": "forbidden_inline_secret",
            "binary_sha256": checksum,
            "detail": "HL_AGENT_KEY is forbidden; use HL_SIGNER_SECRET_REF",
        }
        _write_result(args.result, result)
        print(json.dumps(result, sort_keys=True), file=sys.stderr)
        return 1

    if missing:
        result = {
            "schema_version": 1,
            "kind": "local_engine_rehearsal",
            "success": False,
            "category": "lab_env_incomplete",
            "binary_sha256": checksum,
            "missing_env_names": missing,
            "detail": (
                "process-level rehearsal deferred until secret-provider + "
                "durable + risk lab fixtures are present; binary checksum recorded"
            ),
        }
        _write_result(args.result, result)
        print(json.dumps(result, sort_keys=True))
        print(
            "local central-engine rehearsal deferred (lab env incomplete); "
            f"checksum={checksum}",
            file=sys.stderr,
        )
        return 2

    # Full lab path: operator already exported required vars; do not inject keys.
    environment = os.environ.copy()
    environment.setdefault("HL_NETWORK", "testnet")
    environment["HL_ENABLE_LIVE_ORDERS"] = "0"
    environment["HL_CONFIRM_MAINNET_LIVE_ORDERS"] = "0"
    token = environment.get("HL_CLIENT_TOKEN") or environment.get(
        "HL_PRINCIPAL_TOKEN", ""
    )
    if not token:
        raise RuntimeError("HL_CLIENT_TOKEN or HL_PRINCIPAL_TOKEN required for WS auth")

    listen = environment.get("HL_CLIENT_LISTEN", "")
    if not listen.startswith("ws://127.0.0.1:") and not listen.startswith(
        "ws://localhost:"
    ):
        raise RuntimeError(
            "process rehearsal currently requires HL_CLIENT_LISTEN=ws://127.0.0.1:<port>"
        )

    process = subprocess.Popen(
        [str(engine)],
        cwd=str(engine.parent.parent),
        env=environment,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.STDOUT,
    )
    try:
        host_port = listen.split("://", 1)[1]
        host, _, port_s = host_port.rpartition(":")
        port = int(port_s.split("/", 1)[0])
        _wait_until_listening(process, host, port, args.startup_timeout)
        _rehearse(listen, token, min(args.startup_timeout, 10.0))
    finally:
        _stop(process)

    result = {
        "schema_version": 1,
        "kind": "local_engine_rehearsal",
        "success": True,
        "category": "dry_run_ok",
        "binary_sha256": checksum,
        "listen": listen,
    }
    _write_result(args.result, result)
    print(f"local central-engine rehearsal passed ({listen})")
    return 0


def _write_result(path: Path | None, document: dict[str, Any]) -> None:
    if path is None:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(f"local central-engine rehearsal failed: {error}", file=sys.stderr)
        raise SystemExit(1)
