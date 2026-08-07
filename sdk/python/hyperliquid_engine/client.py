from __future__ import annotations

from dataclasses import dataclass
from decimal import Decimal, InvalidOperation
import json
import os
import secrets
from typing import Any, Callable, Mapping, Protocol
from urllib.parse import urlsplit


class _Socket(Protocol):
    def send(self, payload: str) -> Any: ...
    def recv(self) -> str: ...
    def close(self) -> Any: ...


class EngineClientError(RuntimeError):
    """Raised when the engine rejects a request or the wire response is invalid."""


@dataclass(frozen=True, slots=True)
class Order:
    asset: int
    is_buy: bool
    price: str
    size: str
    reduce_only: bool = False
    time_in_force: str = "Gtc"

    def as_payload(self) -> dict[str, Any]:
        if not isinstance(self.asset, int) or isinstance(self.asset, bool) or self.asset < 0:
            raise ValueError("asset must be a non-negative integer")
        if not isinstance(self.is_buy, bool):
            raise ValueError("is_buy must be a boolean")
        if not isinstance(self.reduce_only, bool):
            raise ValueError("reduce_only must be a boolean")
        if not isinstance(self.price, str) or not self.price.strip():
            raise ValueError("price must be a non-empty decimal string")
        if not isinstance(self.size, str) or not self.size.strip():
            raise ValueError("size must be a non-empty decimal string")
        if self.time_in_force not in {"Gtc", "Ioc", "Alo"}:
            raise ValueError("time_in_force must be Gtc, Ioc, or Alo")
        return {
            "asset": self.asset,
            "is_buy": self.is_buy,
            "price": self.price,
            "size": self.size,
            "reduce_only": self.reduce_only,
            "time_in_force": self.time_in_force,
        }


@dataclass(frozen=True, slots=True)
class EngineResponse:
    payload: Mapping[str, Any]

    @property
    def ok(self) -> bool:
        return self.payload.get("ok") is True

    def require_ok(self) -> "EngineResponse":
        if not self.ok:
            error = self.payload.get("error", "engine rejected request")
            failure = self.payload.get("failure")
            if isinstance(failure, dict):
                category = failure.get("category")
                reason = failure.get("reason")
                detail = failure.get("risk_code") or failure.get("code")
                parts = [str(error)]
                if category or reason:
                    parts.append(
                        f"{category or '?'}/{reason or '?'}"
                        + (f"/{detail}" if detail else "")
                    )
                raise EngineClientError(" ".join(parts))
            raise EngineClientError(str(error))
        return self


class EngineClient:
    """Synchronous WebSocket client for the C++ engine.

    Production listeners authenticate on the WebSocket upgrade via
    ``Authorization: Bearer`` and serve ``/v1/orders`` on a Unix domain socket.
    Set ``unix_socket`` (or ``HL_ENGINE_UNIX_SOCKET``) for local AF_UNIX connects.
    """

    def __init__(
        self,
        url: str = "ws://127.0.0.1/v1/orders",
        token: str = "",
        *,
        timeout: float = 10.0,
        websocket_factory: Callable[..., _Socket] | None = None,
        max_order_size: Decimal | str | int | float | None = None,
        max_order_notional: Decimal | str | int | float | None = None,
        unix_socket: str | None = None,
        upgrade_auth: bool = True,
    ) -> None:
        parsed_url = urlsplit(url)
        if (
            parsed_url.scheme not in {"ws", "wss"}
            or not parsed_url.netloc
            or parsed_url.hostname is None
        ):
            raise ValueError("url must be a valid ws:// or wss:// URL")
        try:
            parsed_url.port
        except ValueError:
            raise ValueError("url must include a valid port") from None
        if parsed_url.scheme == "ws" and parsed_url.hostname not in {
            "127.0.0.1",
            "localhost",
            "::1",
        }:
            raise ValueError("non-loopback engine URLs must use wss://")
        if not isinstance(token, str) or not token:
            raise ValueError("token must be a non-empty string")
        if timeout <= 0:
            raise ValueError("timeout must be positive")
        resolved_unix = unix_socket if unix_socket is not None else os.environ.get(
            "HL_ENGINE_UNIX_SOCKET", ""
        )
        if resolved_unix == "":
            resolved_unix = None
        if resolved_unix is not None and (
            not isinstance(resolved_unix, str) or not resolved_unix.startswith("/")
        ):
            raise ValueError("unix_socket must be an absolute filesystem path")
        # Unix listeners omit a TCP port; allow ws://localhost/v1/orders.
        if resolved_unix is None and parsed_url.port is None and parsed_url.hostname not in {
            "127.0.0.1",
            "localhost",
            "::1",
        }:
            raise ValueError("url must include a valid port")
        path = parsed_url.path or "/v1/orders"
        if not path.startswith("/"):
            path = "/" + path
        if parsed_url.port is not None:
            netloc = f"{parsed_url.hostname}:{parsed_url.port}"
        else:
            netloc = parsed_url.hostname or "localhost"
        self.url = f"{parsed_url.scheme}://{netloc}{path}"
        self.token = token
        self.timeout = timeout
        self.unix_socket = resolved_unix
        self.upgrade_auth = upgrade_auth
        self._factory = websocket_factory
        self.max_order_size = (
            self._parse_positive_decimal(max_order_size, "max_order_size")
            if max_order_size is not None
            else None
        )
        self.max_order_notional = (
            self._parse_positive_decimal(max_order_notional, "max_order_notional")
            if max_order_notional is not None
            else None
        )
        self._socket: _Socket | None = None

    @staticmethod
    def _parse_positive_decimal(value: object, name: str) -> Decimal:
        if isinstance(value, bool):
            raise ValueError(f"{name} must be a finite positive decimal")
        try:
            parsed = Decimal(str(value))
        except (InvalidOperation, TypeError, ValueError):
            raise ValueError(f"{name} must be a finite positive decimal") from None
        if not parsed.is_finite() or parsed <= 0:
            raise ValueError(f"{name} must be a finite positive decimal")
        return parsed

    @property
    def connected(self) -> bool:
        return self._socket is not None

    def _default_factory(self, url: str, timeout: float | None = None) -> _Socket:
        try:
            from ._ws import PicowsSocket
        except ImportError as exc:  # pragma: no cover - dependency packaging guard
            raise EngineClientError(
                "picows is required; install the package dependencies"
            ) from exc
        return PicowsSocket(
            url,
            timeout=timeout if timeout is not None else self.timeout,
            headers={"Authorization": f"Bearer {self.token}"},
            unix_socket=self.unix_socket,
        )

    def connect(self, *, force: bool = False) -> "EngineClient":
        if force:
            self.close()
        elif self._socket is not None:
            return self
        factory = self._factory
        if factory is None:
            factory = self._default_factory
        try:
            self._socket = factory(self.url, timeout=self.timeout)
        except TimeoutError as exc:
            self._socket = None
            raise EngineClientError(
                f"engine connect timed out after {self.timeout}s"
            ) from exc
        except OSError as exc:
            self._socket = None
            raise EngineClientError(f"engine connect failed: {exc}") from exc
        try:
            if not self.upgrade_auth:
                self._request({"op": "auth", "token": self.token}).require_ok()
        except Exception:
            self.close()
            raise
        return self

    def reconnect(self) -> "EngineClient":
        """Close any stale socket and open a fresh connection."""
        return self.connect(force=True)

    def close(self) -> None:
        socket, self._socket = self._socket, None
        if socket is not None:
            try:
                socket.close()
            except Exception:
                pass

    def __enter__(self) -> "EngineClient":
        return self.connect()

    def __exit__(self, *_: object) -> None:
        self.close()

    def ping(self) -> EngineResponse:
        return self._request({"op": "ping"}).require_ok()

    def runtime_info(self) -> EngineResponse:
        return self._request(
            {"op": "private", "command": {"op": "runtime_info"}}
        ).require_ok()

    def subscribe_order_events(self) -> EngineResponse:
        """Request order/fill push frames (scaffold; may return unsupported)."""
        from .events import subscribe_order_events_payload

        return self._request(subscribe_order_events_payload())

    def place_order(
        self,
        order: Order,
        *,
        request_id: str | None = None,
        client_order_id: str | None = None,
    ) -> EngineResponse:
        payload = order.as_payload()
        price = self._parse_positive_decimal(payload["price"], "price")
        size = self._parse_positive_decimal(payload["size"], "size")
        if self.max_order_size is not None and size > self.max_order_size:
            raise ValueError("order size exceeds max_order_size")
        if (
            self.max_order_notional is not None
            and price * size > self.max_order_notional
        ):
            raise ValueError("order notional exceeds max_order_notional")
        return self._write(
            {"op": "place_order", **payload}, request_id, client_order_id
        )

    def cancel_order(
        self,
        asset: int,
        order_id: int,
        *,
        request_id: str | None = None,
        client_order_id: str | None = None,
    ) -> EngineResponse:
        if not isinstance(asset, int) or isinstance(asset, bool) or asset < 0:
            raise ValueError("asset must be a non-negative integer")
        if not isinstance(order_id, int) or isinstance(order_id, bool) or order_id < 0:
            raise ValueError("order_id must be a non-negative integer")
        return self._write(
            {"op": "cancel_order", "asset": asset, "order_id": order_id},
            request_id,
            client_order_id,
        )

    def _write(
        self,
        command: dict[str, Any],
        request_id: str | None,
        client_order_id: str | None,
    ) -> EngineResponse:
        command["request_id"] = self._identity(request_id, "request_id")
        command["client_order_id"] = self._identity(client_order_id, "client_order_id")
        return self._request({"op": "private", "command": command}).require_ok()

    @staticmethod
    def _identity(value: str | None, name: str) -> str:
        if value is None:
            return f"py-{name}-{secrets.token_hex(8)}"
        if not isinstance(value, str) or not value or len(value) > 128:
            raise ValueError(f"{name} must be a non-empty string of at most 128 characters")
        return value

    def _request(self, message: dict[str, Any]) -> EngineResponse:
        if self._socket is None:
            raise EngineClientError("client is not connected")
        try:
            self._socket.send(json.dumps(message, separators=(",", ":")))
            raw = self._socket.recv()
            payload = json.loads(raw)
        except TimeoutError as exc:
            # Drop the half-open socket so the next call must reconnect.
            self.close()
            raise EngineClientError(
                f"engine request timed out after {self.timeout}s "
                f"(op={message.get('op')!r}); call reconnect() and retry"
            ) from exc
        except (OSError, TypeError, ValueError) as exc:
            self.close()
            raise EngineClientError(
                f"invalid engine transport response (op={message.get('op')!r})"
            ) from exc
        if not isinstance(payload, dict):
            raise EngineClientError("engine response must be a JSON object")
        return EngineResponse(payload)
