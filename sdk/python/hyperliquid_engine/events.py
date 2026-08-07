"""Order/fill push event helpers (scaffold).

The engine may emit unsolicited ``event=order`` frames when
``HL_PUSH_ORDER_EVENTS=1``. Until that path is fully wired, these helpers
parse frames when present and provide a subscribe stub that records intent.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Iterator, Mapping


ORDER_EVENT_KINDS = frozenset(
    {
        "accepted",
        "open",
        "partially_filled",
        "filled",
        "canceled",
        "rejected",
        "indeterminate",
    }
)


@dataclass(frozen=True, slots=True)
class OrderEvent:
    kind: str
    request_id: str | None
    client_order_id: str | None
    exchange_order_id: str | None
    state: str | None
    principal_id: str | None
    raw: Mapping[str, Any]

    @classmethod
    def from_payload(cls, payload: Mapping[str, Any]) -> "OrderEvent | None":
        if payload.get("event") != "order":
            return None
        kind = str(payload.get("kind") or payload.get("state") or "")
        if kind and kind not in ORDER_EVENT_KINDS:
            # Still surface unknown kinds; callers decide fail-closed policy.
            pass
        return cls(
            kind=kind or "unknown",
            request_id=_optional_str(payload.get("request_id")),
            client_order_id=_optional_str(payload.get("client_order_id")),
            exchange_order_id=_optional_str(payload.get("exchange_order_id")),
            state=_optional_str(payload.get("state")),
            principal_id=_optional_str(payload.get("principal_id")),
            raw=payload,
        )


def _optional_str(value: object) -> str | None:
    if value is None:
        return None
    text = str(value)
    return text if text else None


def iter_order_events(messages: Iterator[Mapping[str, Any]]) -> Iterator[OrderEvent]:
    """Yield parsed order push events; skip unrelated frames."""
    for message in messages:
        event = OrderEvent.from_payload(message)
        if event is not None:
            yield event


def subscribe_order_events_payload() -> dict[str, str]:
    """Client subscribe frame reserved by the protocol scaffold."""
    return {"op": "subscribe", "channel": "order_events"}
