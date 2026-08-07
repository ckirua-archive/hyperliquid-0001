import argparse
from datetime import datetime, timezone
import json
import unittest

from scripts import testnet_smoke as smoke
from scripts import testnet_soak as soak


class Response:
    def __init__(self, payload):
        self.payload = payload


class Clock:
    def __init__(self):
        self.value = 100.0
        self.sleeps = []

    def monotonic(self):
        return self.value

    def sleep(self, seconds):
        self.sleeps.append(seconds)
        self.value += seconds


class FakeClient:
    instances = []

    def __init__(self, **kwargs):
        self.kwargs = kwargs
        self.calls = []
        self.orders = []
        self.sequence = 0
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
        return Response({"network": "testnet"})

    def place_order(self, order, *, request_id, client_order_id):
        self.sequence += 1
        order_id = 100 + self.sequence
        self.orders = [{"exchange_order_id": order_id, "client_order_id": client_order_id}]
        self.calls.append(("place", request_id, client_order_id, order_id))
        return Response({
            "ok": True,
            "outcome": "open",
            "exchange_order_id": order_id,
            "reconciliation_required": False,
        })

    def cancel_order(self, asset, order_id, *, request_id, client_order_id):
        self.calls.append(("cancel", request_id, client_order_id, order_id))
        self.orders = []
        return Response({"ok": True, "outcome": "canceled", "reconciliation_required": False})

    def open_orders(self):
        self.calls.append(("open_orders",))
        return Response({"open_orders": list(self.orders)})


class SoakContracts(unittest.TestCase):
    def setUp(self):
        FakeClient.instances.clear()
        self.clock = Clock()
        self.env = {
            "HL_NETWORK": "testnet",
            smoke.PROTECTED_ENV: smoke.PROTECTED_VALUE,
            smoke.ACCOUNT_ENV: "dedicated-soak-account",
            "HL_TESTNET_ENGINE_URL": "wss://engine.testnet.invalid/socket",
            "HL_TESTNET_ENGINE_TOKEN": "soak-secret-token",
            soak.RUNTIME_OPT_IN_ENV: soak.RUNTIME_OPT_IN_VALUE,
        }
        self.args = argparse.Namespace(
            network="testnet",
            live_confirmation=soak.LIVE_CONFIRMATION,
            asset="3",
            side="sell",
            price="10",
            size="0.25",
            max_size="0.5",
            max_notional="5",
            max_orders="3",
            max_duration_seconds="60",
            max_rate_per_minute="6",
            timeout="10",
            result="unused.json",
        )
        self.now = lambda: datetime(2026, 8, 6, tzinfo=timezone.utc)

    def execute(self, **overrides):
        args = argparse.Namespace(**{**vars(self.args), **overrides})
        return soak.run_soak(
            args,
            environ=self.env,
            client_factory=FakeClient,
            run_id_factory=lambda: "fedcba9876543210",
            monotonic=self.clock.monotonic,
            sleep=self.clock.sleep,
            now=self.now,
        )

    def test_default_refusal_requires_every_independent_guard(self):
        code, result = soak.run_soak(
            self.args,
            environ={},
            client_factory=FakeClient,
            monotonic=self.clock.monotonic,
            sleep=self.clock.sleep,
            now=self.now,
        )
        self.assertEqual(code, 1)
        self.assertEqual(FakeClient.instances, [])
        self.assertFalse(result["success"])

        for key, value, expected in (
            (smoke.PROTECTED_ENV, "no", "protected_environment_required"),
            (soak.RUNTIME_OPT_IN_ENV, smoke.RUNTIME_OPT_IN_VALUE, "independent_live_opt_in_required"),
            (smoke.ACCOUNT_ENV, "", "dedicated_account_required"),
        ):
            with self.subTest(key=key):
                original = self.env[key]
                self.env[key] = value
                code, result = self.execute()
                self.assertEqual((code, result["category"]), (1, expected))
                self.env[key] = original

    def test_mainnet_is_rejected_before_client_construction(self):
        self.env["HL_NETWORK"] = "mainnet"
        code, result = self.execute()
        self.assertEqual((code, result["category"]), (1, "network_rejected"))
        self.assertEqual(FakeClient.instances, [])
        with self.assertRaises(SystemExit):
            soak._parser().parse_args([
                "--network", "mainnet", "--live-confirmation", soak.LIVE_CONFIRMATION,
                "--asset", "3", "--side", "buy", "--price", "1", "--size", "1",
                "--max-size", "1", "--max-notional", "1", "--max-orders", "1",
                "--max-duration-seconds", "10", "--max-rate-per-minute", "1",
            ])

    def test_hard_count_duration_rate_and_order_bounds_have_no_side_effects(self):
        cases = (
            ({"max_orders": "21"}, "count_limit_rejected"),
            ({"max_duration_seconds": "901"}, "duration_limit_rejected"),
            ({"max_rate_per_minute": "6.01"}, "rate_limit_rejected"),
            ({"max_size": "1.01"}, "absolute_limit_rejected"),
            ({"max_notional": "101"}, "absolute_limit_rejected"),
            ({"size": "0.6"}, "order_limit_rejected"),
        )
        for changes, expected in cases:
            with self.subTest(changes=changes):
                code, result = self.execute(**changes)
                self.assertEqual((code, result["category"]), (1, expected))
        self.assertEqual(FakeClient.instances, [])

    def test_rate_limited_cycles_each_cancel_reconcile_and_check_invariants(self):
        code, result = self.execute()
        self.assertEqual(code, 0)
        self.assertTrue(result["success"])
        self.assertEqual(self.clock.sleeps, [10.0, 10.0])
        client = FakeClient.instances[0]
        operations = [call[0] for call in client.calls]
        self.assertEqual(operations.count("runtime_info"), 3)
        self.assertEqual(operations.count("place"), 3)
        self.assertEqual(operations.count("cancel"), 3)
        self.assertEqual(operations.count("open_orders"), 3)
        self.assertEqual(result["counts"], {"attempted": 3, "submitted": 3, "canceled": 3, "reconciled": 3})
        self.assertTrue(all(result["invariants"].values()))
        raw_ids = [call[1] for call in client.calls if call[0] in {"place", "cancel"}]
        self.assertEqual(len(raw_ids), len(set(raw_ids)))

    def test_duration_too_short_stops_without_exceeding_order_count(self):
        code, result = self.execute(max_orders="3", max_duration_seconds="5")
        self.assertEqual((code, result["category"]), (1, "duration_limit_reached"))
        self.assertEqual(result["counts"]["submitted"], 1)
        self.assertEqual(result["counts"]["canceled"], 1)
        self.assertEqual(sum(call[0] == "place" for call in FakeClient.instances[0].calls), 1)

    def test_indeterminate_failure_is_classified_cleaned_and_not_retried(self):
        class Indeterminate(FakeClient):
            def place_order(self, order, *, request_id, client_order_id):
                response = super().place_order(order, request_id=request_id, client_order_id=client_order_id)
                response.payload.update(outcome="indeterminate", reconciliation_required=True, ok=False)
                return response

        code, result = soak.run_soak(
            self.args,
            environ=self.env,
            client_factory=Indeterminate,
            run_id_factory=lambda: "fedcba9876543210",
            monotonic=self.clock.monotonic,
            sleep=self.clock.sleep,
            now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "indeterminate_outcome"))
        client = Indeterminate.instances[-1]
        self.assertEqual(sum(call[0] == "place" for call in client.calls), 1)
        self.assertEqual(result["counts"]["canceled"], 1)
        self.assertEqual(result["counts"]["reconciled"], 1)

    def test_typed_artifact_redacts_account_credentials_and_identifiers(self):
        code, result = self.execute()
        self.assertEqual(code, 0)
        encoded = json.dumps(result, sort_keys=True)
        self.assertEqual(result["kind"], "testnet_soak")
        self.assertEqual(result["schema_version"], 1)
        for secret in (
            self.env["HL_TESTNET_ENGINE_TOKEN"],
            self.env["HL_TESTNET_ENGINE_URL"],
            self.env[smoke.ACCOUNT_ENV],
            "fedcba9876543210",
        ):
            self.assertNotIn(secret, encoded)
        for cycle in result["cycles"]:
            self.assertTrue(all(value.startswith("sha256:") for value in cycle["correlation_ids"].values()))


if __name__ == "__main__":
    unittest.main()
