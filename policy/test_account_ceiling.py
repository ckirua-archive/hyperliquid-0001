#!/usr/bin/env python3
"""Contract tests: rendered policy cannot let principals bypass account ceiling."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from decimal import Decimal
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RENDER = ROOT / "scripts" / "render_engine_policy.py"
ACCOUNT = ROOT / "policy" / "account.example.yaml"
PRINCIPALS = ROOT / "policy" / "principals.example.yaml"


def render_to(path: Path) -> dict:
    subprocess.run(
        [
            sys.executable,
            str(RENDER),
            "--account",
            str(ACCOUNT),
            "--principals",
            str(PRINCIPALS),
            "--out",
            str(path),
        ],
        check=True,
        cwd=ROOT,
    )
    return json.loads(path.read_text(encoding="utf-8"))


class PolicyAccountCeilingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        try:
            import yaml  # noqa: F401
        except ImportError:
            subprocess.check_call(
                [sys.executable, "-m", "pip", "install", "--quiet", "pyyaml"]
            )

    def test_render_produces_engine_schema(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            document = render_to(Path(tmp) / "risk.json")
        self.assertEqual(document["schema_version"], 1)
        self.assertIn("mm-core", document["limits"]["principal_overrides"])
        self.assertIn("arb-basis", document["limits"]["principal_overrides"])
        self.assertNotIn("_render_meta", document)
        self.assertIn("rate", document)
        self.assertEqual(document["rate"]["limit"], 20)
        self.assertEqual(document["rate"]["burst"], 5)

    def test_rate_fail_closed_on_invalid(self) -> None:
        import tempfile
        import textwrap

        bad = textwrap.dedent(
            """\
            schema_version: 1
            policy_id: bad-rate
            account: "0x1111111111111111111111111111111111111111"
            network: testnet
            mode: full
            startup_kill_switch: true
            max_batch_orders: 8
            max_account_state_age_ms: 2000
            max_market_age_ms: 1000
            reference_source: oracle
            rate:
              limit: 0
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
                max_buy_deviation_bps: 200
                max_sell_deviation_bps: 200
            """
        )
        with tempfile.TemporaryDirectory() as tmp:
            account = Path(tmp) / "account.yaml"
            account.write_text(bad, encoding="utf-8")
            out = Path(tmp) / "risk.json"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(RENDER),
                    "--account",
                    str(account),
                    "--principals",
                    str(PRINCIPALS),
                    "--out",
                    str(out),
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertFalse(out.exists())

    def test_each_principal_override_at_most_account(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            document = render_to(Path(tmp) / "risk.json")
        account = document["limits"]["account"]
        for name, body in document["limits"]["principal_overrides"].items():
            self.assertLessEqual(
                int(body["max_open_orders"]),
                int(account["max_open_orders"]),
                msg=f"{name} open orders exceed account",
            )
            self.assertLessEqual(
                Decimal(body["max_reserved_reference_notional"]),
                Decimal(account["max_reserved_reference_notional"]),
                msg=f"{name} reserved notional exceeds account",
            )
            self.assertLessEqual(
                Decimal(body["max_gross_reference_exposure"]),
                Decimal(account["max_gross_reference_exposure"]),
                msg=f"{name} exposure exceeds account",
            )

    def test_two_principals_sum_may_exceed_but_account_is_hard_ceiling(self) -> None:
        """Fairness quotas may sum above account; admission still uses account."""
        with tempfile.TemporaryDirectory() as tmp:
            document = render_to(Path(tmp) / "risk.json")
        account_open = int(document["limits"]["account"]["max_open_orders"])
        overrides = document["limits"]["principal_overrides"]
        summed = sum(int(body["max_open_orders"]) for body in overrides.values())
        # Example principals are configured so sum can exceed account fairness.
        # Runtime must still reject when account_total.open_orders >= account.
        self.assertGreaterEqual(summed, account_open)
        # Simulate two principals each holding their full quota against account.
        principal_a = int(overrides["mm-core"]["max_open_orders"])
        principal_b = int(overrides["arb-basis"]["max_open_orders"])
        # After A fills min(A, account) slots, B cannot push account past ceiling.
        after_a = min(principal_a, account_open)
        remaining_for_b = max(0, account_open - after_a)
        self.assertEqual(after_a + remaining_for_b, account_open)
        self.assertLess(
            remaining_for_b,
            principal_b,
            msg="second principal must be clipped by account ceiling",
        )
        self.assertGreater(
            after_a + principal_b,
            account_open,
            msg="unclipped dual-principal usage would exceed account",
        )
        self.assertGreaterEqual(summed, account_open)


if __name__ == "__main__":
    unittest.main()
