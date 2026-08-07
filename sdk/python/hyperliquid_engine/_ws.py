"""Synchronous picows transport for EngineClient.

picows is asyncio-native. This module runs a private event loop in a daemon
thread and exposes the send/recv/close surface EngineClient already uses.
"""

from __future__ import annotations

import asyncio
import queue
import socket as socketlib
import threading
from typing import Any, Mapping

from picows import WSCloseCode, WSFrame, WSListener, WSMsgType, WSTransport, ws_connect


class _UnixWsSocket(socketlib.socket):
    """AF_UNIX socket that ignores TCP sockopts picows applies on connect."""

    def setsockopt(self, level: int, optname: int, *args: Any, **kwargs: Any) -> Any:
        if level == socketlib.IPPROTO_TCP:
            return None
        return super().setsockopt(level, optname, *args, **kwargs)

    def getsockopt(self, level: int, optname: int, *args: Any, **kwargs: Any) -> Any:
        if level == socketlib.IPPROTO_TCP:
            return 1
        return super().getsockopt(level, optname, *args, **kwargs)


class _PicowsListener(WSListener):
    def __init__(self, owner: "PicowsSocket") -> None:
        self._owner = owner
        self._fragments: bytearray | None = None

    def on_ws_connected(self, transport: WSTransport) -> None:
        self._owner._on_connected(transport)

    def on_ws_frame(self, transport: WSTransport, frame: WSFrame) -> None:
        if frame.msg_type == WSMsgType.CLOSE:
            transport.send_close(frame.get_close_code(), frame.get_close_message())
            transport.disconnect()
            self._owner._incoming.put(None)
            return
        if frame.msg_type not in {WSMsgType.TEXT, WSMsgType.BINARY, WSMsgType.CONTINUATION}:
            return
        chunk = bytes(frame.get_payload_as_memoryview())
        if self._fragments is None:
            if frame.fin:
                self._owner._incoming.put(chunk.decode("utf-8"))
                return
            self._fragments = bytearray(chunk)
            return
        self._fragments.extend(chunk)
        if frame.fin:
            payload = bytes(self._fragments).decode("utf-8")
            self._fragments = None
            self._owner._incoming.put(payload)

    def on_ws_disconnected(self, transport: WSTransport) -> None:
        self._owner._on_disconnected()


class PicowsSocket:
    """Thread-safe sync WebSocket with the websocket-client-like send/recv API."""

    def __init__(
        self,
        url: str,
        *,
        timeout: float | None,
        headers: Mapping[str, str],
        unix_socket: str | None = None,
    ) -> None:
        if timeout is None or timeout <= 0:
            raise ValueError("timeout must be positive")
        self._timeout = float(timeout)
        self._url = url
        self._headers = dict(headers)
        self._unix_socket = unix_socket
        self._incoming: queue.Queue[str | None] = queue.Queue()
        self._loop = asyncio.new_event_loop()
        self._transport: WSTransport | None = None
        self._ready = threading.Event()
        self._connect_error: BaseException | None = None
        self._closed = False
        self._close_lock = threading.Lock()
        self._thread = threading.Thread(
            target=self._thread_main,
            name="hyperliquid-picows",
            daemon=True,
        )
        self._thread.start()
        try:
            if not self._ready.wait(self._timeout):
                raise TimeoutError(
                    f"picows connect timed out after {self._timeout}s"
                )
            if self._connect_error is not None:
                raise self._connect_error
            if self._transport is None or self._closed:
                raise OSError("picows connect failed")
        except BaseException:
            # Interrupt / timeout / handshake error must not leave a live thread
            # holding the unix socket (that looks like a forever-hung notebook).
            self.close()
            raise

    def _thread_main(self) -> None:
        asyncio.set_event_loop(self._loop)
        try:
            self._loop.run_until_complete(self._run())
        except BaseException as exc:  # noqa: BLE001 - surface to connect waiter
            self._connect_error = exc
            self._ready.set()
        finally:
            try:
                self._loop.stop()
            except Exception:
                pass
            self._loop.close()

    async def _run(self) -> None:
        kwargs: dict[str, Any] = {
            "extra_headers": self._headers,
            "websocket_handshake_timeout": self._timeout,
            "enable_auto_ping": False,
        }
        if self._unix_socket is not None:
            path = self._unix_socket

            def socket_factory(_parsed: object) -> socketlib.socket:
                linked = _UnixWsSocket(socketlib.AF_UNIX, socketlib.SOCK_STREAM)
                linked.settimeout(self._timeout)
                linked.connect(path)
                linked.settimeout(None)
                return linked

            kwargs["socket_factory"] = socket_factory

        transport, _listener = await ws_connect(
            lambda: _PicowsListener(self),
            self._url,
            **kwargs,
        )
        if self._closed:
            try:
                transport.disconnect()
            finally:
                self._ready.set()
            return
        # ws_connect returns after handshake; listener also marks ready.
        self._transport = transport
        self._ready.set()
        await transport.wait_disconnected()

    def _on_connected(self, transport: WSTransport) -> None:
        if self._closed:
            try:
                transport.disconnect()
            finally:
                self._ready.set()
            return
        self._transport = transport
        self._ready.set()

    def _on_disconnected(self) -> None:
        # Unblock any pending recv without treating disconnect as success.
        self._incoming.put(None)

    def send(self, payload: str) -> None:
        if self._closed or self._transport is None:
            raise OSError("not connected")
        if self._loop.is_closed():
            raise OSError("connection closed")
        data = payload.encode("utf-8")
        error: list[BaseException] = []
        done = threading.Event()

        def _send() -> None:
            try:
                assert self._transport is not None
                self._transport.send(WSMsgType.TEXT, data)
            except BaseException as exc:  # noqa: BLE001
                error.append(exc)
            finally:
                done.set()

        try:
            self._loop.call_soon_threadsafe(_send)
        except RuntimeError as exc:
            raise OSError("connection closed") from exc
        if not done.wait(self._timeout):
            raise TimeoutError(
                f"picows send timed out after {self._timeout}s"
            )
        if error:
            raise error[0]

    def recv(self) -> str:
        if self._closed and self._incoming.empty():
            raise OSError("not connected")
        try:
            item = self._incoming.get(timeout=self._timeout)
        except queue.Empty as exc:
            raise TimeoutError(
                f"picows recv timed out after {self._timeout}s"
            ) from exc
        if item is None:
            raise OSError("connection closed")
        return item

    def close(self) -> None:
        with self._close_lock:
            if self._closed:
                return
            self._closed = True
        # Always wake a blocked recv, even if disconnect below stalls.
        self._incoming.put(None)
        transport = self._transport
        if transport is not None and not self._loop.is_closed():
            done = threading.Event()

            def _close() -> None:
                try:
                    if not transport.is_close_frame_sent:
                        transport.send_close(WSCloseCode.OK)
                    transport.disconnect()
                except Exception:
                    pass
                finally:
                    done.set()

            try:
                self._loop.call_soon_threadsafe(_close)
                done.wait(min(self._timeout, 2.0))
            except RuntimeError:
                pass
        self._thread.join(timeout=min(self._timeout, 2.0))
