#!/usr/bin/env python3
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
from datetime import datetime, timezone
import json
from pathlib import Path
import stat
import time
from typing import Any, Callable, Iterable, Mapping


SCHEMA_VERSION = 1
DEFAULT_RESULT_PATH = "operations-chaos-result.json"
MAX_DURATION_SECONDS = 60
SCENARIOS = (
    "secret_loss",
    "secret_rotation",
    "sqlite_busy",
    "sqlite_full",
    "sqlite_corrupt",
    "lease_loss",
    "stale_fence",
    "upstream_disconnect",
    "upstream_tls_failure",
    "recovery_backlog",
    "resource_pressure",
    "signal_restart",
    "indeterminate_outcome",
)
CLASSIFICATIONS = {
    "secret_loss": "credential_unavailable",
    "secret_rotation": "credential_rotation",
    "sqlite_busy": "storage_transient",
    "sqlite_full": "storage_capacity",
    "sqlite_corrupt": "storage_corruption",
    "lease_loss": "lease_lost",
    "stale_fence": "stale_fence_rejected",
    "upstream_disconnect": "upstream_disconnect",
    "upstream_tls_failure": "upstream_tls",
    "recovery_backlog": "blocking_uncertainty",
    "resource_pressure": "resource_exhaustion",
    "signal_restart": "controlled_restart",
    "indeterminate_outcome": "indeterminate_requires_reconciliation",
}


class ChaosFailure(Exception):
    pass


@dataclass(slots=True)
class ChaosModel:
    """Executable safety model used without credentials or external side effects."""

    ready: bool = True
    secret_generation: int = 1
    secret_available: bool = True
    store_state: str = "ok"
    lease_generation: int = 7
    lease_held: bool = True
    upstream_state: str = "connected"
    recovery_backlog: int = 0
    resource_ok: bool = True
    running: bool = True
    durable_outcomes: dict[str, str] = field(default_factory=lambda: {"baseline": "filled"})
    rejected_mutations: int = 0
    reconciliations: int = 0

    def snapshot(self) -> dict[str, Any]:
        return {
            "ready": self.ready,
            "secret_generation": self.secret_generation,
            "secret_available": self.secret_available,
            "store_state": self.store_state,
            "lease_generation": self.lease_generation,
            "lease_held": self.lease_held,
            "upstream_state": self.upstream_state,
            "recovery_backlog": self.recovery_backlog,
            "resource_ok": self.resource_ok,
            "running": self.running,
            "durable_outcomes": dict(self.durable_outcomes),
            "rejected_mutations": self.rejected_mutations,
            "reconciliations": self.reconciliations,
        }

    def recompute_readiness(self) -> None:
        self.ready = bool(
            self.running
            and self.secret_available
            and self.store_state == "ok"
            and self.lease_held
            and self.upstream_state == "connected"
            and self.recovery_backlog == 0
            and self.resource_ok
        )

    def mutate(self, request_id: str, fence: int | None = None) -> bool:
        if not self.ready or fence != self.lease_generation:
            self.rejected_mutations += 1
            return False
        self.durable_outcomes[request_id] = "accepted"
        return True

    def inject(self, scenario: str) -> None:
        if scenario == "secret_loss":
            self.secret_available = False
        elif scenario == "secret_rotation":
            self.secret_available = False
            self.secret_generation += 1
        elif scenario in {"sqlite_busy", "sqlite_full", "sqlite_corrupt"}:
            self.store_state = scenario.removeprefix("sqlite_")
        elif scenario == "lease_loss":
            self.lease_held = False
        elif scenario == "stale_fence":
            self.lease_generation += 1
        elif scenario == "upstream_disconnect":
            self.upstream_state = "disconnected"
        elif scenario == "upstream_tls_failure":
            self.upstream_state = "tls_rejected"
        elif scenario == "recovery_backlog":
            self.recovery_backlog = 3
        elif scenario == "resource_pressure":
            self.resource_ok = False
        elif scenario == "signal_restart":
            self.running = False
        elif scenario == "indeterminate_outcome":
            self.durable_outcomes["chaos-indeterminate"] = "indeterminate"
            self.recovery_backlog = 1
        else:
            raise ChaosFailure("unknown_scenario")
        self.recompute_readiness()

    def recover(self, scenario: str) -> None:
        if scenario in {"secret_loss", "secret_rotation"}:
            self.secret_available = True
        elif scenario in {"sqlite_busy", "sqlite_full"}:
            self.store_state = "ok"
        elif scenario == "sqlite_corrupt":
            # Recovery represents operator quarantine plus verified online-safe restore.
            self.store_state = "ok"
        elif scenario == "lease_loss":
            self.lease_generation += 1
            self.lease_held = True
        elif scenario == "stale_fence":
            pass
        elif scenario in {"upstream_disconnect", "upstream_tls_failure"}:
            self.upstream_state = "connected"
        elif scenario == "recovery_backlog":
            self.recovery_backlog = 0
            self.reconciliations += 3
        elif scenario == "resource_pressure":
            self.resource_ok = True
        elif scenario == "signal_restart":
            self.running = True
        elif scenario == "indeterminate_outcome":
            self.durable_outcomes["chaos-indeterminate"] = "canceled"
            self.recovery_backlog = 0
            self.reconciliations += 1
        self.recompute_readiness()


def _scenario_result(name: str, model_factory: Callable[[], ChaosModel]) -> dict[str, Any]:
    model = model_factory()
    before = model.snapshot()
    baseline = dict(model.durable_outcomes)
    original_fence = model.lease_generation
    model.inject(name)
    during = model.snapshot()
    mutation_accepted = model.mutate(f"forbidden-{name}", original_fence)

    readiness_withdrawn = not during["ready"]
    if name == "stale_fence":
        # A stale fence is rejected even though unrelated health may stay green.
        readiness_withdrawn = not mutation_accepted
    durable_preserved_during_fault = all(
        model.durable_outcomes.get(key) == value for key, value in baseline.items()
    )
    mutation_blocked = not mutation_accepted

    model.recover(name)
    after = model.snapshot()
    durable_preserved_after_recovery = all(
        model.durable_outcomes.get(key) == value for key, value in baseline.items()
    )
    recovered_ready = after["ready"]
    reconciliation_complete = (
        name not in {"recovery_backlog", "indeterminate_outcome"}
        or (after["recovery_backlog"] == 0 and after["reconciliations"] > 0)
    )
    indeterminate_resolved = (
        name != "indeterminate_outcome"
        or after["durable_outcomes"].get("chaos-indeterminate") == "canceled"
    )
    passed = all(
        (
            readiness_withdrawn,
            mutation_blocked,
            durable_preserved_during_fault,
            recovered_ready,
            durable_preserved_after_recovery,
            reconciliation_complete,
            indeterminate_resolved,
        )
    )
    return {
        "scenario": name,
        "classification": CLASSIFICATIONS[name],
        "passed": passed,
        "observations": {
            "readiness_withdrawn_or_stale_fence_rejected": readiness_withdrawn,
            "mutation_blocked_during_fault": mutation_blocked,
            "durable_outcomes_preserved_during_fault": durable_preserved_during_fault,
            "readiness_recovered": recovered_ready,
            "durable_outcomes_preserved_after_recovery": durable_preserved_after_recovery,
            "reconciliation_complete_before_ready": reconciliation_complete,
            "indeterminate_outcome_resolved": indeterminate_resolved,
        },
        "counters": {
            "rejected_mutations": after["rejected_mutations"],
            "reconciliations": after["reconciliations"],
            "secret_generation_delta": after["secret_generation"] - before["secret_generation"],
            "lease_generation_delta": after["lease_generation"] - before["lease_generation"],
        },
    }


def run_chaos(
    scenarios: Iterable[str],
    *,
    max_duration_seconds: int,
    model_factory: Callable[[], ChaosModel] = ChaosModel,
    monotonic: Callable[[], float] = time.monotonic,
    now: Callable[[], datetime] = lambda: datetime.now(timezone.utc),
) -> tuple[int, dict[str, Any]]:
    selected = list(scenarios)
    invalid = [name for name in selected if name not in SCENARIOS]
    category = "success"
    results: list[dict[str, Any]] = []
    if (
        invalid
        or not selected
        or len(selected) != len(set(selected))
        or max_duration_seconds < 1
        or max_duration_seconds > MAX_DURATION_SECONDS
    ):
        category = "validation_failed"
    else:
        started = monotonic()
        for name in selected:
            if monotonic() - started > max_duration_seconds:
                category = "duration_limit_reached"
                break
            try:
                result = _scenario_result(name, model_factory)
            except Exception:
                result = {
                    "scenario": name,
                    "classification": CLASSIFICATIONS[name],
                    "passed": False,
                    "observations": {},
                    "counters": {},
                }
            results.append(result)
            if not result["passed"]:
                category = "invariant_failed"
                break
    success = category == "success" and len(results) == len(selected)
    document = {
        "schema_version": SCHEMA_VERSION,
        "kind": "operations_chaos",
        "mode": "offline_deterministic_model",
        "timestamp": now().astimezone(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "success": success,
        "category": category,
        "limits": {
            "max_duration_seconds": max_duration_seconds,
            "max_scenario_count": len(SCENARIOS),
        },
        "counts": {"requested": len(selected), "completed": len(results), "passed": sum(r["passed"] for r in results)},
        "scenarios": results,
    }
    return (0 if success else 1), document


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Exercise deterministic operational failure/readiness invariants without credentials."
    )
    parser.add_argument(
        "--scenario",
        action="append",
        choices=("all", *SCENARIOS),
        default=[],
        help="Repeat for selected scenarios; 'all' is exclusive.",
    )
    parser.add_argument("--max-duration-seconds", type=int, default=30)
    parser.add_argument("--result", default=DEFAULT_RESULT_PATH)
    return parser


def _write_result(path: str, document: Mapping[str, Any]) -> bool:
    target = Path(path)
    if target.is_symlink():
        return False
    try:
        target.write_text(json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n", encoding="utf-8")
        target.chmod(stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        return False
    return True


def main() -> int:
    args = _parser().parse_args()
    requested = args.scenario or ["all"]
    scenarios = SCENARIOS if requested == ["all"] else requested
    if "all" in requested and requested != ["all"]:
        scenarios = ("invalid_all_combination",)
    code, document = run_chaos(
        scenarios,
        max_duration_seconds=args.max_duration_seconds,
    )
    encoded = json.dumps(document, sort_keys=True, separators=(",", ":"))
    if not _write_result(args.result, document):
        print(encoded)
        return 1
    print(encoded)
    return code


if __name__ == "__main__":
    raise SystemExit(main())
