#!/usr/bin/env python3
"""Run a deterministic, no-funds rehearsal against a local central-engine binary."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
from typing import Any

import websocket
from hyperliquid_engine import EngineClient, Order


TEST_PRIVATE_KEY = "0x0123456789012345678901234567890123456789012345678901234567890123"
TEST_ADDRESS = "0x14791697260e4c9a71f18484c9f997b308e59325"
LOCAL_CLIENT_TOKEN = "local-engine-rehearsal-token"
REQUEST_ID = "local-rehearsal-request-001"
CLIENT_ORDER_ID = "local-rehearsal-order-001"


def _free_local_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def _local_connection(url: str, **options: Any) -> Any:
    """Keep websocket-client on the loopback path even when proxy vars exist."""
    options["http_proxy_host"] = None
    options["http_proxy_port"] = None
    return websocket.create_connection(url, **options)


def _wait_until_listening(
    process: subprocess.Popen[bytes], port: int, timeout: float
) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(
                f"central-engine exited before listening (status {process.returncode})"
            )
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"central-engine did not listen on 127.0.0.1:{port}")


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


def _assert_identity(payload: dict[str, Any], label: str) -> None:
    _require(payload.get("request_id") == REQUEST_ID, f"{label} lost request_id")
    _require(
        payload.get("client_order_id") == CLIENT_ORDER_ID,
        f"{label} lost client_order_id",
    )


def _rehearse(port: int, timeout: float) -> None:
    url = f"ws://127.0.0.1:{port}"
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
        token=LOCAL_CLIENT_TOKEN,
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
        _assert_identity(first_payload, "dry-run response")

        duplicate = client.place_order(
            order,
            request_id=REQUEST_ID,
            client_order_id=CLIENT_ORDER_ID,
        )
        duplicate_payload = dict(duplicate.payload)
        _require(duplicate_payload == {
            "ok": True,
            "accepted": True,
            "request_id": REQUEST_ID,
            "client_order_id": CLIENT_ORDER_ID,
        }, "duplicate order did not return the deterministic cached response")


def _parse_args() -> argparse.Namespace:
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--engine",
        type=Path,
        default=root / "build-cxx26" / "central-engine",
        help="path to an already-built central-engine executable",
    )
    parser.add_argument(
        "--startup-timeout",
        type=float,
        default=10.0,
        help="seconds to wait for the local listener (default: 10)",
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

    port = _free_local_port()
    environment = os.environ.copy()
    environment.update(
        {
            "HL_USER": TEST_ADDRESS,
            "HL_AGENT_ADDRESS": TEST_ADDRESS,
            "HL_AGENT_KEY": TEST_PRIVATE_KEY,
            "HL_NETWORK": "testnet",
            "HL_ENABLE_LIVE_ORDERS": "0",
            "HL_CONFIRM_MAINNET_LIVE_ORDERS": "0",
            "HL_CLIENT_TOKEN": LOCAL_CLIENT_TOKEN,
        }
    )
    process = subprocess.Popen(
        [str(engine), str(port)],
        cwd=str(engine.parent.parent),
        env=environment,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.STDOUT,
    )
    try:
        _wait_until_listening(process, port, args.startup_timeout)
        _rehearse(port, min(args.startup_timeout, 10.0))
    finally:
        _stop(process)
    print(f"local central-engine rehearsal passed on port {port}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(f"local central-engine rehearsal failed: {error}", file=sys.stderr)
        raise SystemExit(1)
