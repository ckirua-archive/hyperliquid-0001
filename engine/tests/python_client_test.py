import json
import unittest
from decimal import Decimal

from hyperliquid_engine import EngineClient, EngineClientError, Order


class FakeSocket:
    def __init__(self):
        self.sent = []
        self.closed = False

    def send(self, payload):
        self.sent.append(json.loads(payload))

    def recv(self):
        request = self.sent[-1]
        if request["op"] == "auth":
            return '{"ok":true,"event":"authenticated"}'
        if request["op"] == "ping":
            return '{"ok":true,"event":"pong"}'
        return json.dumps({
            "ok": True,
            "accepted": True,
            "request_id": request["command"]["request_id"],
            "client_order_id": request["command"]["client_order_id"],
        })

    def close(self):
        self.closed = True


class ClientContractTests(unittest.TestCase):
    def setUp(self):
        self.socket = FakeSocket()
        self.client = EngineClient(
            token="secret", websocket_factory=lambda url, timeout: self.socket
        )

    def test_connect_authenticates_and_places_order(self):
        self.client.connect()
        response = self.client.place_order(
            Order(3, True, "100.5", "2"),
            request_id="request-1",
            client_order_id="client-1",
        )
        self.assertTrue(response.ok)
        self.assertEqual(self.socket.sent[0], {"op": "auth", "token": "secret"})
        command = self.socket.sent[1]["command"]
        self.assertEqual(command["op"], "place_order")
        self.assertEqual(command["asset"], 3)
        self.assertEqual(command["price"], "100.5")
        self.assertEqual(command["request_id"], "request-1")

    def test_place_order_rejects_malformed_and_non_positive_decimals(self):
        self.client.connect()
        for price, size in (
            ("not-a-decimal", "1"),
            ("NaN", "1"),
            ("0", "1"),
            ("100", "-1"),
        ):
            with self.subTest(price=price, size=size):
                with self.assertRaises(ValueError):
                    self.client.place_order(Order(3, True, price, size))
        self.assertEqual(len(self.socket.sent), 1)

    def test_constructor_requires_positive_finite_risk_limits(self):
        for name in ("max_order_size", "max_order_notional"):
            with self.subTest(name=name):
                with self.assertRaises(ValueError):
                    EngineClient(token="secret", **{name: "0"})
                with self.assertRaises(ValueError):
                    EngineClient(token="secret", **{name: "Infinity"})

    def test_place_order_rejects_size_above_limit(self):
        client = EngineClient(
            token="secret",
            max_order_size=Decimal("2.5"),
            websocket_factory=lambda url, timeout: self.socket,
        )
        client.connect()
        with self.assertRaises(ValueError):
            client.place_order(Order(3, True, "100", "2.51"))
        self.assertEqual(len(self.socket.sent), 1)

    def test_place_order_rejects_notional_above_limit(self):
        client = EngineClient(
            token="secret",
            max_order_notional=Decimal("250"),
            websocket_factory=lambda url, timeout: self.socket,
        )
        client.connect()
        with self.assertRaises(ValueError):
            client.place_order(Order(3, True, "100.01", "2.5"))
        self.assertEqual(len(self.socket.sent), 1)

    def test_place_order_accepts_order_within_limits(self):
        client = EngineClient(
            token="secret",
            max_order_size=Decimal("2.5"),
            max_order_notional=Decimal("250"),
            websocket_factory=lambda url, timeout: self.socket,
        )
        client.connect()
        response = client.place_order(
            Order(3, True, "100.00", "2.5"),
            request_id="bounded-request",
            client_order_id="bounded-client",
        )
        self.assertTrue(response.ok)
        command = self.socket.sent[1]["command"]
        self.assertEqual(command["price"], "100.00")
        self.assertEqual(command["size"], "2.5")
        self.assertEqual(command["request_id"], "bounded-request")

    def test_cancel_and_ping(self):
        self.client.connect()
        self.assertTrue(self.client.ping().ok)
        self.assertTrue(self.client.cancel_order(3, 42).ok)
        command = self.socket.sent[-1]["command"]
        self.assertEqual(command["op"], "cancel_order")
        self.assertEqual(command["order_id"], 42)
        self.assertTrue(command["request_id"].startswith("py-request_id-"))

    def test_validation_and_connection_errors(self):
        with self.assertRaises(ValueError):
            Order(1, True, "", "2").as_payload()
        with self.assertRaises(ValueError):
            Order(1, True, "1", "2", time_in_force="Day").as_payload()
        with self.assertRaises(EngineClientError):
            EngineClient(token="secret").ping()

    def test_close_is_idempotent(self):
        self.client.connect()
        self.client.close()
        self.client.close()
        self.assertTrue(self.socket.closed)


if __name__ == "__main__":
    unittest.main()
