#!/usr/bin/env python3
"""Local DV2 lab: start secret provider + central-engine, run bounded testnet smoke.

Loads credential *names* from /root/.env (HIP3_* mapped to HL_*). Forces
HL_NETWORK=testnet for this run (never mainnet). Does not print secret values.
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
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ENV_FILE = Path("/root/.env")
DEFAULT_LAB = Path("/tmp/hyperliquid-dv2-lab")
DEFAULT_ENGINE = ROOT / "engine" / "build-cxx26" / "central-engine"
DEFAULT_RESULT = ROOT / "artifacts" / "dv2" / "testnet-smoke-result.json"
SECRET_REF = "secret://lab/hip3-agent@v1"
PRINCIPAL = "mm-core"
CLIENT_TOKEN = "local-dv2-smoke-token"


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
    line = (
        f"local-dv2-cred {principal} {digest} {now - 60} {now + 86400} active true\n"
    )
    path.write_text(line, encoding="utf-8")
    os.chmod(path, 0o600)


def _write_account_policy(path: Path, account: str) -> None:
    path.write_text(
        f"""schema_version: 1
policy_id: local-dv2-lab
account: "{account}"
network: testnet
mode: full
startup_kill_switch: false
max_batch_orders: 8
max_account_state_age_ms: 5000
max_market_age_ms: 5000
reference_source: oracle
rate:
  limit: 20
  burst: 5
limits:
  global:
    max_open_orders: 32
    max_reserved_reference_notional: "5000"
    max_gross_reference_exposure: "5000"
  account:
    max_open_orders: 6
    max_reserved_reference_notional: "2500"
    max_gross_reference_exposure: "2500"
  principal_default:
    max_open_orders: 4
    max_reserved_reference_notional: "500"
    max_gross_reference_exposure: "500"
assets:
  "0":
    max_order_size: "0.01"
    max_order_notional: "100"
    max_abs_position: "0.05"
    max_abs_exposure: "500"
    max_buy_deviation_bps: 2000
    max_sell_deviation_bps: 2000
""",
        encoding="utf-8",
    )



def _suggest_testnet_order(asset: int) -> tuple[str, str]:
    """Non-marketable buy ~10%% below mid within 2000 bps; min size by szDecimals."""
    import urllib.request

    req = urllib.request.Request(
        "https://api.hyperliquid-testnet.xyz/info",
        data=json.dumps({"type": "metaAndAssetCtxs"}).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=20) as resp:
        meta, ctxs = json.loads(resp.read())
    if asset < 0 or asset >= len(ctxs):
        raise RuntimeError(f"asset index out of range: {asset}")
    mid = float(ctxs[asset].get("midPx") or ctxs[asset].get("markPx") or ctxs[asset].get("oraclePx"))
    sz_decimals = int(meta["universe"][asset].get("szDecimals") or 3)
    size = f"{10 ** (-sz_decimals):.{sz_decimals}f}"
    price = f"{mid * 0.90:.1f}"
    return price, size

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


def _wait_client(
    client_sock: Path, token: str, timeout: float
) -> Any:
    """/ready can publish before the AF_UNIX accept loop is pumping."""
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
        except Exception as exc:  # noqa: BLE001 - retry until deadline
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


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--env-file", type=Path, default=DEFAULT_ENV_FILE)
    parser.add_argument("--lab-dir", type=Path, default=DEFAULT_LAB)
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE)
    parser.add_argument("--result", type=Path, default=DEFAULT_RESULT)
    parser.add_argument("--live", action="store_true", help="enable live testnet orders")
    parser.add_argument("--asset", default="0")
    parser.add_argument("--side", choices=("buy", "sell"), default="buy")
    parser.add_argument("--price", default="1")
    parser.add_argument("--size", default="0.001")
    parser.add_argument("--startup-timeout", type=float, default=90.0)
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

    # Intentional: DV2 stays on testnet even when HIP3_NETWORK=mainnet.
    network_in_env = dotenv.get("HIP3_NETWORK", "")
    if network_in_env.lower() == "mainnet":
        print(
            "note: HIP3_NETWORK is mainnet; local DV2 forces testnet "
            "(DV3 deferred without mainnet confirm)",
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
    os.chmod(lab, 0o700)

    client_sock = lab / "client.sock"
    provider_sock = lab / "secret-provider.sock"
    durable_db = lab / "orders.sqlite3"
    epoch_ledger = lab / "epoch.ledger"
    risk_json = lab / "risk.json"
    registry = lab / "credentials.registry"
    account_yaml = lab / "account.yaml"
    principals_yaml = ROOT / "policy" / "principals.example.yaml"
    provider_ready = lab / "provider.ready"
    engine_log = lab / "central-engine.log"

    _write_account_policy(account_yaml, dotenv["HIP3_USER"])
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
    # Risk config must be root-owned with no group/other write (lab runs as root).
    os.chmod(risk_json, 0o600)
    os.chmod(registry, 0o600)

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
        # Never inherit inline agent keys into the engine process.
        engine_env.pop("HL_AGENT_KEY", None)
        engine_env.pop("HIP3_AGENT_KEY", None)
        engine_env.update(
            {
                "HL_USER": dotenv["HIP3_USER"],
                "HL_AGENT_ADDRESS": dotenv["HIP3_AGENT_ADDRESS"],
                "HL_SIGNER_SECRET_REF": SECRET_REF,
                "HL_SECRET_PROVIDER_ENDPOINT": f"unix:{provider_sock}",
                "HL_WORKLOAD_IDENTITY_AUDIENCE": "central-engine",
                "HL_NETWORK": "testnet",
                "HL_ENABLE_LIVE_ORDERS": "1" if args.live else "0",
                "HL_CONFIRM_MAINNET_LIVE_ORDERS": "0",
                "HL_PRIVATE_EGRESS_ENABLED": "1",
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

        if not args.live:
            client = _wait_client(client_sock, CLIENT_TOKEN, min(args.startup_timeout, 30.0))
            try:
                info = client.runtime_info().payload
            finally:
                client.close()
            document = {
                "schema_version": 1,
                "kind": "testnet_smoke",
                "network": "testnet",
                "success": True,
                "category": "dry_run_ready",
                "binary_sha256": checksum,
                "live": False,
                "engine_ready": True,
                "runtime_network": info.get("network"),
                "credential_names_present": mapped_present,
                "lab_dir": str(lab),
            }
            args.result.parent.mkdir(parents=True, exist_ok=True)
            args.result.write_text(
                json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8"
            )
            print(json.dumps(document, sort_keys=True))
            return 0

        # Ensure accept loop is live before smoke connects.
        probe = _wait_client(client_sock, CLIENT_TOKEN, min(args.startup_timeout, 30.0))
        probe.close()

        if args.live and args.price == "1" and args.size == "0.001":
            try:
                args.price, args.size = _suggest_testnet_order(int(args.asset))
                print(
                    f"note: auto smoke order asset={args.asset} price={args.price} size={args.size}",
                    file=sys.stderr,
                )
            except Exception as exc:
                print(f"note: mid lookup failed ({type(exc).__name__}); using CLI price/size", file=sys.stderr)

        smoke_env = os.environ.copy()
        smoke_env.update(
            {
                "HL_NETWORK": "testnet",
                "HL_TESTNET_PROTECTED_ENVIRONMENT": "approved",
                "HL_TESTNET_SMOKE_LIVE_OPT_IN": "ENABLE_BOUNDED_TESTNET_SMOKE",
                "HL_TESTNET_DEDICATED_ACCOUNT": dotenv.get("HIP3_WALLET_NAME")
                or "local-hip3",
                "HL_TESTNET_ENGINE_URL": "ws://localhost/v1/orders",
                "HL_TESTNET_ENGINE_TOKEN": CLIENT_TOKEN,
                "HL_ENGINE_UNIX_SOCKET": str(client_sock),
            }
        )
        # Mirror into process env so EngineClient unix_socket resolution works.
        os.environ.update(
            {
                "HL_ENGINE_UNIX_SOCKET": str(client_sock),
                "HL_NETWORK": "testnet",
            }
        )
        sys.path.insert(0, str(ROOT / "sdk" / "python"))
        sys.path.insert(0, str(ROOT / "scripts"))
        import testnet_smoke as smoke  # type: ignore
        from hyperliquid_engine import EngineClient

        def _client_factory(**kwargs: Any) -> Any:
            kwargs.setdefault("unix_socket", str(client_sock))
            kwargs.setdefault("upgrade_auth", True)
            return EngineClient(**kwargs)

        smoke_args = smoke._parser().parse_args(
            [
                "--network",
                "testnet",
                "--live-confirmation",
                smoke.LIVE_CONFIRMATION,
                "--asset",
                args.asset,
                "--side",
                args.side,
                "--price",
                args.price,
                "--size",
                args.size,
                "--max-size",
                "1",
                "--max-notional",
                "100",
                "--timeout",
                "20",
                "--result",
                str(args.result),
            ]
        )
        code, document = smoke.run_smoke(
            smoke_args, environ=smoke_env, client_factory=_client_factory
        )
        document = dict(document)
        document["binary_sha256"] = checksum
        document["live"] = True
        document["credential_names_present"] = mapped_present
        document["lab_dir"] = str(lab)
        document["engine_ready"] = True
        args.result.parent.mkdir(parents=True, exist_ok=True)
        if not smoke.write_result(str(args.result), document):
            print(json.dumps(document, sort_keys=True))
            return 1
        print(json.dumps(document, sort_keys=True))
        return code
    except Exception as exc:
        detail: dict[str, Any] = {
            "schema_version": 1,
            "kind": "testnet_smoke",
            "network": "testnet",
            "success": False,
            "category": "lab_startup_failed",
            "binary_sha256": checksum,
            "detail": str(exc.__class__.__name__),
            "credential_names_present": mapped_present,
            "lab_dir": str(lab),
            "engine_log": str(engine_log),
        }
        if engine_proc is not None and engine_proc.poll() is not None:
            detail["engine_exit"] = engine_proc.returncode
        args.result.parent.mkdir(parents=True, exist_ok=True)
        args.result.write_text(
            json.dumps(detail, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        print(json.dumps(detail, sort_keys=True), file=sys.stderr)
        # Tail redacted log lines (no secrets expected; still skip key-looking lines).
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


if __name__ == "__main__":
    raise SystemExit(main())
