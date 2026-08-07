from datetime import datetime, timezone
import json
import unittest

from scripts import operations_chaos as chaos


class ChaosContracts(unittest.TestCase):
    def setUp(self):
        self.now = lambda: datetime(2026, 8, 6, tzinfo=timezone.utc)

    def test_all_required_failure_scenarios_are_exercised_and_classified(self):
        code, result = chaos.run_chaos(
            chaos.SCENARIOS,
            max_duration_seconds=30,
            monotonic=lambda: 10.0,
            now=self.now,
        )
        self.assertEqual(code, 0)
        self.assertTrue(result["success"])
        self.assertEqual(result["counts"], {
            "requested": len(chaos.SCENARIOS),
            "completed": len(chaos.SCENARIOS),
            "passed": len(chaos.SCENARIOS),
        })
        observed = {item["scenario"]: item for item in result["scenarios"]}
        self.assertEqual(set(observed), set(chaos.SCENARIOS))
        for scenario in chaos.SCENARIOS:
            with self.subTest(scenario=scenario):
                item = observed[scenario]
                self.assertEqual(item["classification"], chaos.CLASSIFICATIONS[scenario])
                self.assertTrue(item["passed"])
                self.assertTrue(all(item["observations"].values()))

    def test_each_fault_blocks_mutation_and_preserves_baseline_durable_outcome(self):
        for scenario in chaos.SCENARIOS:
            with self.subTest(scenario=scenario):
                model = chaos.ChaosModel()
                fence = model.lease_generation
                model.inject(scenario)
                self.assertFalse(model.mutate("must-not-commit", fence))
                self.assertEqual(model.durable_outcomes["baseline"], "filled")
                self.assertNotIn("must-not-commit", model.durable_outcomes)
                model.recover(scenario)
                self.assertTrue(model.ready)
                self.assertEqual(model.durable_outcomes["baseline"], "filled")

    def test_stale_full_fence_is_rejected_even_while_other_health_is_ready(self):
        model = chaos.ChaosModel()
        stale = model.lease_generation
        model.inject("stale_fence")
        self.assertTrue(model.ready)
        self.assertFalse(model.mutate("stale", stale))
        self.assertTrue(model.mutate("current", model.lease_generation))
        self.assertNotIn("stale", model.durable_outcomes)
        self.assertEqual(model.durable_outcomes["current"], "accepted")

    def test_indeterminate_and_backlog_reconcile_before_readiness_returns(self):
        for scenario, expected_reconciliations in (("indeterminate_outcome", 1), ("recovery_backlog", 3)):
            with self.subTest(scenario=scenario):
                model = chaos.ChaosModel()
                model.inject(scenario)
                self.assertFalse(model.ready)
                self.assertGreater(model.recovery_backlog, 0)
                model.recover(scenario)
                self.assertTrue(model.ready)
                self.assertEqual(model.recovery_backlog, 0)
                self.assertEqual(model.reconciliations, expected_reconciliations)
                if scenario == "indeterminate_outcome":
                    self.assertEqual(model.durable_outcomes["chaos-indeterminate"], "canceled")

    def test_broken_fail_open_model_is_detected_as_invariant_failure(self):
        class FailOpen(chaos.ChaosModel):
            def mutate(self, request_id, fence=None):
                self.durable_outcomes[request_id] = "accepted"
                return True

        code, result = chaos.run_chaos(
            ["secret_loss"],
            max_duration_seconds=10,
            model_factory=FailOpen,
            monotonic=lambda: 1.0,
            now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "invariant_failed"))
        self.assertFalse(result["scenarios"][0]["passed"])
        self.assertFalse(result["scenarios"][0]["observations"]["mutation_blocked_during_fault"])

    def test_selection_duplicates_unknowns_and_duration_bounds_refuse(self):
        for scenarios, duration in (
            ([], 10),
            (["secret_loss", "secret_loss"], 10),
            (["not_a_scenario"], 10),
            (["secret_loss"], 0),
            (["secret_loss"], chaos.MAX_DURATION_SECONDS + 1),
        ):
            with self.subTest(scenarios=scenarios, duration=duration):
                code, result = chaos.run_chaos(
                    scenarios,
                    max_duration_seconds=duration,
                    monotonic=lambda: 1.0,
                    now=self.now,
                )
                self.assertEqual((code, result["category"]), (1, "validation_failed"))
                self.assertEqual(result["scenarios"], [])

    def test_wall_clock_limit_stops_additional_scenarios(self):
        values = iter((0.0, 0.0, 61.0))
        code, result = chaos.run_chaos(
            ["secret_loss", "secret_rotation"],
            max_duration_seconds=60,
            monotonic=lambda: next(values),
            now=self.now,
        )
        self.assertEqual((code, result["category"]), (1, "duration_limit_reached"))
        self.assertEqual(result["counts"]["completed"], 1)

    def test_artifact_is_typed_deterministic_and_has_no_secret_fields(self):
        first = chaos.run_chaos(
            ["secret_rotation", "sqlite_corrupt", "signal_restart"],
            max_duration_seconds=10,
            monotonic=lambda: 1.0,
            now=self.now,
        )[1]
        second = chaos.run_chaos(
            ["secret_rotation", "sqlite_corrupt", "signal_restart"],
            max_duration_seconds=10,
            monotonic=lambda: 1.0,
            now=self.now,
        )[1]
        self.assertEqual(first, second)
        self.assertEqual(first["schema_version"], 1)
        self.assertEqual(first["kind"], "operations_chaos")
        self.assertEqual(first["mode"], "offline_deterministic_model")
        encoded = json.dumps(first, sort_keys=True).lower()
        for forbidden in ("token", "password", "private_key", "secret_value", "endpoint"):
            self.assertNotIn(forbidden, encoded)


if __name__ == "__main__":
    unittest.main()
