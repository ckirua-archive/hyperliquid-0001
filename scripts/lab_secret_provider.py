#!/usr/bin/env python3
"""Local AF_UNIX workload-identity secret provider for lab / DV2.

Speaks the central-engine newline-delimited JSON protocol used by
make_workload_identity_secret_provider. Loads signer material from an
environment variable (hex secp256k1 key) without logging secret values.

Never commit the env that feeds this process.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import signal
import socket
import sys
import threading
import time
from pathlib import Path


def _decode_key_material(raw: str) -> bytes:
    text = raw.strip()
    if text.startswith(("0x", "0X")):
        text = text[2:]
    if len(text) != 64 or any(c not in "0123456789abcdefABCDEF" for c in text):
        raise SystemExit("signer material env is not a 32-byte hex key")
    return bytes.fromhex(text)


def _handle(conn: socket.socket, *, material: bytes, version: str, audience: str) -> None:
    try:
        conn.settimeout(5.0)
        buf = b""
        while b"\n" not in buf:
            chunk = conn.recv(4096)
            if not chunk:
                return
            buf += chunk
            if len(buf) > 2048:
                return
        line = buf.split(b"\n", 1)[0]
        request = json.loads(line.decode("utf-8"))
        if not isinstance(request, dict):
            raise ValueError("bad request")
        if request.get("audience") != audience:
            response = {"ok": False, "error": "access_denied"}
        elif request.get("version") != version:
            response = {"ok": False, "error": "not_found"}
        elif request.get("operation") == "metadata":
            response = {
                "ok": True,
                "version": version,
                "expires_at_unix_ms": int(time.time() * 1000) + 86_400_000,
            }
        elif request.get("operation") == "fetch":
            response = {
                "ok": True,
                "version": version,
                "expires_at_unix_ms": int(time.time() * 1000) + 86_400_000,
                "material_base64": base64.b64encode(material).decode("ascii"),
            }
        else:
            response = {"ok": False, "error": "not_found"}
        payload = (json.dumps(response, separators=(",", ":")) + "\n").encode("utf-8")
        conn.sendall(payload)
    except Exception:
        try:
            conn.sendall(b'{"ok":false,"error":"provider_unavailable"}\n')
        except OSError:
            pass
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", required=True, help="absolute unix socket path")
    parser.add_argument("--audience", default="central-engine")
    parser.add_argument("--version", default="v1")
    parser.add_argument(
        "--material-env",
        default="HIP3_AGENT_KEY",
        help="env var name holding hex agent key (never logged)",
    )
    parser.add_argument("--ready-file", type=Path, default=None)
    args = parser.parse_args()

    raw = os.environ.get(args.material_env, "")
    if not raw:
        print(f"missing material env name={args.material_env}", file=sys.stderr)
        return 2
    material = _decode_key_material(raw)

    path = Path(args.socket)
    if not path.is_absolute() or ".." in path.parts or "." in path.parts:
        print("socket path must be absolute without . or ..", file=sys.stderr)
        return 2
    path.parent.mkdir(parents=True, exist_ok=True)
    os.chmod(path.parent, 0o700)
    if path.exists():
        path.unlink()

    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(str(path))
    os.chmod(path, 0o660)
    server.listen(16)

    stop = threading.Event()

    def _stop(*_args: object) -> None:
        stop.set()
        try:
            server.close()
        except OSError:
            pass

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    if args.ready_file is not None:
        args.ready_file.write_text("ready\n", encoding="utf-8")

    print(f"lab secret provider listening on {path}", flush=True)
    while not stop.is_set():
        try:
            conn, _ = server.accept()
        except OSError:
            break
        threading.Thread(
            target=_handle,
            args=(conn,),
            kwargs={
                "material": material,
                "version": args.version,
                "audience": args.audience,
            },
            daemon=True,
        ).start()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
