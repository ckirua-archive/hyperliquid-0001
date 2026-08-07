import argparse
from datetime import datetime, timezone
import json
import unittest

from scripts import testnet_smoke as smoke


class Response:
    def __init__(self, payload):
        self.payload = payload

    def require_ok(self):
        return self


class FakeClient:
    instances = []

    def __init__(self, **kwargs):
        self.kwargs = kwargs
        self.calls = []
        self.orders = []
        self.place_payload = {
            "ok": True,
            "outcome": "open",
            "exchange_order_id": 42,
            "reconciliation_required": False,
        }
        self.cancel_payload = {"ok": True, "outcome": "canceled", "reconciliation_required": False}
        self.runtime_payload = {"network": "testnet"}
        type(self).instances.append(self)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.calls.append(("close",))

    def ping(self):
        self.calls.append(("ping",))
        return Response({"ok": True})

    def runtime_info(self):
        self.calls.append(("runtime_info",))
        return Response(self.runtime_payload)

    def place_order(self, order, *, request_id, client_order_id):
        self.calls.append(("place", order, request_id, client_order_id))
        self.orders = [{"exchange_order_id": 42, "client_order_id": client_order_id}]
        return Response(self.place_payload)

    def cancel_order(self, asset, order_id, *, request_id, client_order_id):
        self.calls.append(("cancel", asset, order_id, request_id, client_order_id))
        self.orders = []
        return Response(self.cancel_payload)

    def open_orders(self):
        self.calls.append(("open_orders",))
        return Response({"ok": True, "open_orders": list(self.orders)})


class SmokeContracts(unittest.TestCase):
    def setUp(self):
        FakeClient.instances.clear()
        self.env = {
            "HL_NETWORK": "testnet",
            smoke.PROTECTED_ENV: smoke.PROTECTED_VALUE,
            smoke.ACCOUNT_ENV: "dedicated-test-account",
            "HL_TESTNET_ENGINE_URL": "wss://engine.testnet.invalid/socket",
            "HL_TESTNET_ENGINE_TOKEN": "top-secret-token",
            smoke.RUNTIME_OPT_IN_ENV: smoke.RUNTIME_OPT_IN_VALUE,
        }
        self.args = argparse.Namespace(
            network="testnet",
            live_confirmation=smoke.LIVE_CONFIRMATION,
            asset="3",
            side="buy",
            price="10",
            size="0.5",
            max_size="0.5",
            max_notional="5",
            timeout="10",
            result="unused.json",
        )
        self.now = lambda: datetime(2026, 8, 6, tzinfo=timezone.utc)

    def execute(self, **overrides):
        args = argparse.Namespace(**{**vars(self.args), **overrides})
        return smoke.run_smoke(
            args,
            environ=self.env,
            client_factory=FakeClient,
            run_id_factory=lambda: "0123456789abcdef",
            now=self.now,
        )

    def test_refuses_by_default_before_constructing_client(self):
        code, result = smoke.run_smoke(self.args, environ={}, client_factory=FakeClient, now=self.now)
        self.assertEqual(code, 1)
        self.assertIn(result["category"], {"network_rejected", "protected_environment_required"})
        self.assertEqual(FakeClient.instances, [])
        self.assertEqual(result["network"], "testnet")

    def test_mainnet_has_no_parser_or_environment_path(self):
        with self.assertRaises(SystemExit):
            smoke._parser().parse_args([
                "--network", "mainnet", "--live-confirmation", smoke.LIVE_CONFIRMATION,
                "--asset", "3", "--side", "buy", "--price", "1", "--size", "1",
                "--max-size", "1", "--max-notional", "1",
            ])
        self.env["HL_NETWORK"] = "mainnet"
        code, result = self.execute()
        self.assertEqual((code, result["category"]), (1, "network_rejected"))
        self.assertEqual(FakeClient.instances, [])

    def test_requires_protection_confirmation_opt_in_and_dedicated_account_independently(self):
        cases = (
            (smoke.PROTECTED_ENV, "no", "protected_environment_required"),
            (smoke.RUNTIME_OPT_IN_ENV, smoke.LIVE_CONFIRMATION, "independent_live_opt_in_required"),
            (smoke.ACCOUNT_ENV, "", "dedicated_account_required"),
        )
        for key, value, category in cases:
            with self.subTest(key=key):
                original = self.env[key]
                self.env[key] = value
                code, result = self.execute()
                self.assertEqual((code, result["category"]), (1, category))
                self.env[key] = original
        code, result = self.execute(live_confirmation=smoke.RUNTIME_OPT_IN_VALUE)
        self.assertEqual((code, result["category"]), (1, "manual_confirmation_required"))
        self.assertEqual(FakeClient.instances, [])

    def test_absolute_and_per_order_bounds_refuse_without_side_effects(self):
        cases = (
            ({"max_size": "1.0001"}, "absolute_limit_rejected"),
            ({"max_notional": "100.01"}, "absolute_limit_rejected"),
            ({"size": "0.6"}, "order_limit_rejected"),
            ({"price": "11"}, "order_limit_rejected"),
            ({"timeout": "30.01"}, "duration_limit_rejected"),
        )
        for changes, category in cases:
            with self.subTest(changes=changes):
                code, result = self.execute(**changes)
                self.assertEqual((code, result["category"]), (1, category))
        self.assertEqual(FakeClient.instances, [])

    def test_success_uses_canonical_ids_then_cancels_and_reconciles(self):
        code, result = self.execute()
        self.assertEqual(code, 0)
        self.assertTrue(result["success"])
        client = FakeClient.instances[0]
        operations = [call[0] for call in client.calls]
        self.assertEqual(operations, ["ping", "runtime_info", "place", "cancel", "open_orders", "close"])
        place = client.calls[2]
        cancel = client.calls[3]
        for identity in (place[2], place[3], cancel[3], cancel[4]):
            self.assertRegex(identity, smoke._ID_RE)
        self.assertEqual(len({place[2], place[3], cancel[3], cancel[4]}), 4)
        self.assertEqual(result["cleanup"], {
            "cancel_attempted": True,
            "cancel_confirmed": True,
            "reconciled_absent": True,
            "submission_observed": True,
        })

    def test_indeterminate_is_not_retried_and_is_cleaned_up(self):
        class Indeterminate(FakeClient):
            def __init__(self, **kwargs):
                super().__init__(**kwargs)
                self.place_payload = {
                    "ok": False,
                    "outcome": "indeterminate",
                    "exchange_order_id": 91,
                    "reconciliation_required": True,
                }

        code, result = smoke.run_smoke(
            self.args,
            environ=self.env,
            client_factory=Indeterminate,
            run_id_factory=lambda: "0123456789abcdef",
            now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "indeterminate_outcome"))
        client = Indeterminate.instances[-1]
        self.assertEqual(sum(call[0] == "place" for call in client.calls), 1)
        self.assertTrue(result["cleanup"]["cancel_confirmed"])
        self.assertTrue(result["cleanup"]["reconciled_absent"])

    def test_transport_timeout_discovers_cancels_and_reconciles_by_canonical_client_id(self):
        class PlaceTimeout(FakeClient):
            def place_order(self, order, *, request_id, client_order_id):
                self.calls.append(("place", order, request_id, client_order_id))
                self.orders = [{"cloid": client_order_id, "oid": "73"}]
                raise TimeoutError("indeterminate transport")

        code, result = smoke.run_smoke(
            self.args, environ=self.env, client_factory=PlaceTimeout,
            run_id_factory=lambda: "0123456789abcdef", now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "submission_failed"))
        client = PlaceTimeout.instances[-1]
        self.assertEqual([call[0] for call in client.calls].count("place"), 1)
        self.assertEqual([call[0] for call in client.calls].count("cancel"), 1)
        self.assertEqual([call[0] for call in client.calls].count("open_orders"), 2)
        self.assertTrue(result["cleanup"]["cancel_confirmed"])
        self.assertTrue(result["cleanup"]["reconciled_absent"])

    def test_cancel_failure_still_reconciles_and_is_classified(self):
        class CancelTimeout(FakeClient):
            def cancel_order(self, asset, order_id, *, request_id, client_order_id):
                self.calls.append(("cancel", asset, order_id, request_id, client_order_id))
                self.orders = []
                raise TimeoutError("transport detail must not enter evidence")

        code, result = smoke.run_smoke(
            self.args, environ=self.env, client_factory=CancelTimeout,
            run_id_factory=lambda: "0123456789abcdef", now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "cleanup_failed"))
        client = CancelTimeout.instances[-1]
        self.assertIn("open_orders", [call[0] for call in client.calls])
        self.assertTrue(result["cleanup"]["reconciled_absent"])
        self.assertNotIn("transport detail", json.dumps(result))

    def test_runtime_network_mismatch_blocks_submission(self):
        class WrongNetwork(FakeClient):
            def __init__(self, **kwargs):
                super().__init__(**kwargs)
                self.runtime_payload["network"] = "mainnet"

        code, result = smoke.run_smoke(
            self.args, environ=self.env, client_factory=WrongNetwork,
            run_id_factory=lambda: "0123456789abcdef", now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "runtime_network_rejected"))
        self.assertNotIn("place", [call[0] for call in WrongNetwork.instances[-1].calls])

    def test_artifact_schema_is_typed_and_contains_no_credentials_or_raw_ids(self):
        code, result = self.execute()
        self.assertEqual(code, 0)
        encoded = json.dumps(result, sort_keys=True)
        self.assertEqual(result["schema_version"], 1)
        self.assertEqual(result["kind"], "testnet_smoke")
        self.assertNotIn(self.env["HL_TESTNET_ENGINE_TOKEN"], encoded)
        self.assertNotIn(self.env["HL_TESTNET_ENGINE_URL"], encoded)
        self.assertNotIn(self.env[smoke.ACCOUNT_ENV], encoded)
        self.assertNotIn("0123456789abcdef", encoded)
        self.assertTrue(all(value.startswith("sha256:") for value in result["correlation_ids"].values()))


if __name__ == "__main__":
    unittest.main()
