#!/usr/bin/env python3
"""Long-lived local mainnet lab: secret provider + central-engine for notebooks.

Same HIP3→HL mapping, mainnet live flags, secret provider, kill disengage,
durable store, and risk policy as ``local_mainnet_canary.py``, but stays up and
writes non-secret connection info to ``/tmp/hl-engine-lab.json``.

Never prints secret values. Client bearer token is written only to a mode-0600
file under the lab dir; the JSON records the env *name* and that file path.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import signal
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ENV_FILE = Path("/root/.env")
DEFAULT_LAB = Path("/tmp/hyperliquid-mainnet-lab")
DEFAULT_ENGINE = ROOT / "engine" / "build-cxx26" / "central-engine"
DEFAULT_CONN = Path("/tmp/hl-engine-lab.json")
SECRET_REF = "secret://lab/hip3-agent@v1"
PRINCIPAL = "mm-core"
CLIENT_TOKEN = "local-mainnet-lab-token"
CLIENT_TOKEN_ENV = "HL_LAB_CLIENT_TOKEN"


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


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


def _write_registry(path: Path, token: str, principal: str) -> None:
    digest = hashlib.sha256(token.encode("utf-8")).hexdigest()
    now = int(time.time())
    path.write_text(
        f"local-mainnet-lab {principal} {digest} {now - 60} {now + 86400} active true\n",
        encoding="utf-8",
    )
    os.chmod(path, 0o600)


def _write_account_policy(path: Path, account: str) -> None:
    path.write_text(
        f"""schema_version: 1
policy_id: local-mainnet-lab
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
  # BTC (asset 0): sized for the ~$10 notebook/canary limit buy (~10% below mid).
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


def _stop_process(proc: subprocess.Popen[bytes] | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def _read_conn(path: Path) -> dict[str, Any]:
    if not path.is_file():
        raise SystemExit(f"lab connection file missing: {path}")
    return json.loads(path.read_text(encoding="utf-8"))


def cmd_stop(conn_path: Path) -> int:
    try:
        doc = _read_conn(conn_path)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 1
    pids = []
    for key in ("engine_pid", "provider_pid", "lab_pid"):
        raw = doc.get(key)
        if isinstance(raw, int) and raw > 1:
            pids.append(raw)
    for pid in pids:
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        alive = False
        for pid in pids:
            try:
                os.kill(pid, 0)
                alive = True
            except ProcessLookupError:
                pass
        if not alive:
            break
        time.sleep(0.2)
    for pid in pids:
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    if conn_path.is_file():
        conn_path.unlink()
    print(json.dumps({"stopped": True, "pids": pids}, sort_keys=True))
    return 0


def cmd_status(conn_path: Path) -> int:
    if not conn_path.is_file():
        print(json.dumps({"running": False, "connection_file": str(conn_path)}))
        return 1
    doc = _read_conn(conn_path)
    engine_pid = doc.get("engine_pid")
    running = False
    if isinstance(engine_pid, int):
        try:
            os.kill(engine_pid, 0)
            running = True
        except ProcessLookupError:
            running = False
    safe = {
        k: doc[k]
        for k in (
            "schema_version",
            "kind",
            "network",
            "live",
            "ws_url",
            "unix_socket",
            "health_port",
            "health_url",
            "client_token_env",
            "client_token_file",
            "lab_dir",
            "engine_pid",
            "provider_pid",
            "binary_sha256",
            "asset_default",
        )
        if k in doc
    }
    safe["running"] = running
    print(json.dumps(safe, sort_keys=True))
    return 0 if running else 1


def cmd_start(args: argparse.Namespace) -> int:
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
            f"note: HIP3_NETWORK={network_in_env}; this lab forces mainnet",
            file=sys.stderr,
        )

    engine = args.engine.resolve()
    if not engine.is_file() or not os.access(engine, os.X_OK):
        print(f"engine binary missing/not executable: {engine}", file=sys.stderr)
        return 2
    checksum = _sha256_file(engine)

    if args.connection_file.is_file():
        existing = json.loads(args.connection_file.read_text(encoding="utf-8"))
        ep = existing.get("engine_pid")
        if isinstance(ep, int):
            try:
                os.kill(ep, 0)
                print(
                    json.dumps(
                        {
                            "success": False,
                            "category": "already_running",
                            "engine_pid": ep,
                            "connection_file": str(args.connection_file),
                            "hint": "python3 scripts/local_mainnet_lab.py stop",
                        }
                    ),
                    file=sys.stderr,
                )
                return 3
            except ProcessLookupError:
                pass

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
    token_file = lab / "client.token"
    pid_file = lab / "lab.pid"

    _write_account_policy(account_yaml, dotenv["HIP3_USER"])
    _write_principals(principals_yaml)
    _write_registry(registry, CLIENT_TOKEN, PRINCIPAL)
    token_file.write_text(CLIENT_TOKEN + "\n", encoding="utf-8")
    os.chmod(token_file, 0o600)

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

    live = bool(args.live)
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
    stopping = False

    def _handle_signal(_signum: int, _frame: Any) -> None:
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, _handle_signal)
    signal.signal(signal.SIGINT, _handle_signal)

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
                "HL_ENABLE_LIVE_ORDERS": "1" if live else "0",
                "HL_CONFIRM_MAINNET_LIVE_ORDERS": "1" if live else "0",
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

        # Smoke: client can ping without embedding secrets in the connection file.
        sys.path.insert(0, str(ROOT / "sdk" / "python"))
        from hyperliquid_engine import EngineClient

        client = EngineClient(
            url="ws://localhost/v1/orders",
            token=CLIENT_TOKEN,
            unix_socket=str(client_sock),
            timeout=5.0,
        )
        client.connect()
        try:
            client.ping()
            runtime = dict(client.runtime_info().payload)
        finally:
            client.close()
        if runtime.get("network") != "mainnet":
            raise RuntimeError("runtime network is not mainnet")

        conn = {
            "schema_version": 1,
            "kind": "mainnet_lab",
            "network": "mainnet",
            "live": live,
            "ws_url": "ws://localhost/v1/orders",
            "unix_socket": str(client_sock),
            "health_port": health_port,
            "health_url": f"http://127.0.0.1:{health_port}/ready",
            "client_token_env": CLIENT_TOKEN_ENV,
            "client_token_file": str(token_file),
            "lab_dir": str(lab),
            "engine_log": str(engine_log),
            "engine_pid": engine_proc.pid,
            "provider_pid": provider.pid,
            "lab_pid": os.getpid(),
            "binary_sha256": checksum,
            "asset_default": 0,
            "credential_names_present": mapped_present,
            "sdk_python_path": str(ROOT / "sdk" / "python"),
            "notes": [
                "Load bearer token from client_token_env or client_token_file only.",
                "Do not commit client.token, .env, or this connection file if it gains secrets.",
                "Stop with: python3 scripts/local_mainnet_lab.py stop",
            ],
        }
        args.connection_file.write_text(
            json.dumps(conn, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.chmod(args.connection_file, 0o600)
        pid_file.write_text(str(os.getpid()) + "\n", encoding="utf-8")

        # Public stdout: connection summary without token value.
        print(
            json.dumps(
                {
                    "success": True,
                    "category": "lab_ready",
                    "connection_file": str(args.connection_file),
                    "ws_url": conn["ws_url"],
                    "unix_socket": conn["unix_socket"],
                    "health_port": health_port,
                    "client_token_env": CLIENT_TOKEN_ENV,
                    "client_token_file": str(token_file),
                    "live": live,
                    "engine_pid": engine_proc.pid,
                    "provider_pid": provider.pid,
                },
                sort_keys=True,
            )
        )
        sys.stdout.flush()

        while not stopping:
            if engine_proc.poll() is not None:
                raise RuntimeError(
                    f"engine exited early code={engine_proc.returncode}"
                )
            if provider.poll() is not None:
                raise RuntimeError(
                    f"secret provider exited early code={provider.returncode}"
                )
            time.sleep(0.5)
        return 0
    except Exception as exc:
        print(
            json.dumps(
                {
                    "success": False,
                    "category": "lab_startup_failed",
                    "detail": type(exc).__name__,
                    "engine_log": str(engine_log),
                },
                sort_keys=True,
            ),
            file=sys.stderr,
        )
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
        _stop_process(engine_proc)
        _stop_process(provider)
        if args.connection_file.is_file():
            try:
                args.connection_file.unlink()
            except OSError:
                pass


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "command",
        nargs="?",
        default="start",
        choices=("start", "stop", "status"),
        help="start (default), stop, or status",
    )
    parser.add_argument("--env-file", type=Path, default=DEFAULT_ENV_FILE)
    parser.add_argument("--lab-dir", type=Path, default=DEFAULT_LAB)
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE)
    parser.add_argument("--connection-file", type=Path, default=DEFAULT_CONN)
    parser.add_argument("--startup-timeout", type=float, default=90.0)
    parser.add_argument(
        "--live",
        action="store_true",
        help="enable mainnet live order writes (required for place/cancel notebook)",
    )
    parser.add_argument(
        "--no-live",
        action="store_true",
        help="start engine without live order writes (readiness only)",
    )
    args = parser.parse_args()

    if args.command == "stop":
        return cmd_stop(args.connection_file)
    if args.command == "status":
        return cmd_status(args.connection_file)

    if args.no_live:
        args.live = False
    elif not args.live:
        # Default start is live so notebooks can place/cancel; require explicit
        # --live to make the dual-confirm intent visible in command lines.
        print(
            "refusing to start without --live or --no-live "
            "(use --live for place/cancel notebooks)",
            file=sys.stderr,
        )
        return 2
    return cmd_start(args)


if __name__ == "__main__":
    raise SystemExit(main())
