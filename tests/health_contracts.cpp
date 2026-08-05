#include "health.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using central::HealthLifecycle;
using central::HealthSnapshot;
using central::HealthState;
using central::LifecycleGuards;
using central::LifecycleSnapshot;
using central::LifecycleState;
using central::ReadinessReason;

LifecycleGuards serving_guards(std::uint64_t generation = 7U) {
  return LifecycleGuards{
      .configuration_valid = true,
      .signer_valid = true,
      .authentication_valid = true,
      .secret_valid = true,
      .store_healthy = true,
      .audit_healthy = true,
      .writer_lock_held = true,
      .writer_lease_held = true,
      .fence_current = true,
      .private_egress_enabled = true,
      .upstream_info_healthy = true,
      .upstream_submission_healthy = true,
      .recovery_scan_complete = true,
      .recovery_work_owned = true,
      .no_unresolved_accepted_or_indeterminate = true,
      .initial_checkpoint_committed = true,
      .reconciliation_fresh = true,
      .projection_within_lag = true,
      .risk_valid = true,
      .kill_switch_disengaged = true,
      .lifecycle_generation = generation,
      .fence_token =
          central::FenceToken{.fence_epoch = 987654321U,
                              .fence_counter = 123456789U},
      .transport_generation = 11U,
      .snapshot_generation = 13U,
  };
}

std::shared_ptr<const LifecycleSnapshot> lifecycle_snapshot(
    LifecycleState state, std::vector<ReadinessReason> reasons,
    std::uint64_t publication_sequence = 1U,
    std::uint64_t lifecycle_generation = 7U) {
  auto snapshot = std::make_shared<LifecycleSnapshot>();
  snapshot->state = state;
  snapshot->ready = state == LifecycleState::serving && reasons.empty();
  snapshot->live = state != LifecycleState::stopped;
  snapshot->reasons = std::move(reasons);
  snapshot->guards = serving_guards(lifecycle_generation);
  snapshot->active_clients = 3U;
  snapshot->pending_requests = 5U;
  snapshot->publication_sequence = publication_sequence;
  return snapshot;
}

bool contains(std::string_view text, std::string_view expected) {
  return text.find(expected) != std::string_view::npos;
}

void assert_snapshot(const HealthSnapshot& snapshot, HealthLifecycle state,
                     std::uint64_t active_clients,
                     std::uint64_t pending_requests) {
  assert(snapshot.state == state);
  assert(snapshot.active_clients == active_clients);
  assert(snapshot.pending_requests == pending_requests);
}

void test_lifecycle_names_and_initial_predicates() {
  assert(central::to_string(HealthLifecycle::starting) == "starting");
  assert(central::to_string(HealthLifecycle::ready) == "ready");
  assert(central::to_string(HealthLifecycle::draining) == "draining");
  assert(central::to_string(HealthLifecycle::stopped) == "stopped");

  HealthState health;
  assert(health.state() == HealthLifecycle::starting);
  assert(health.lifecycle() == HealthLifecycle::starting);
  assert(!health.is_ready());
  assert(!health.ready());
  assert(health.is_live());
  assert(health.live());
  assert_snapshot(health.snapshot(), HealthLifecycle::starting, 0U, 0U);
}

void test_snapshot_predicates_match_each_lifecycle() {
  const HealthSnapshot starting{HealthLifecycle::starting, 1U, 2U};
  const HealthSnapshot ready{HealthLifecycle::ready, 3U, 4U};
  const HealthSnapshot draining{HealthLifecycle::draining, 5U, 6U};
  const HealthSnapshot stopped{HealthLifecycle::stopped, 7U, 8U};

  assert(!starting.ready());
  assert(!starting.is_ready());
  assert(starting.live());
  assert(starting.is_live());

  assert(ready.ready());
  assert(ready.is_ready());
  assert(ready.live());
  assert(ready.is_live());

  assert(!draining.ready());
  assert(!draining.is_ready());
  assert(draining.live());
  assert(draining.is_live());

  assert(!stopped.ready());
  assert(!stopped.is_ready());
  assert(!stopped.live());
  assert(!stopped.is_live());
}

void test_forward_lifecycle_and_rejected_regressions() {
  HealthState health;

  assert(health.transition(HealthLifecycle::starting));
  assert(health.mark_ready());
  assert(health.transition(HealthLifecycle::ready));
  assert(health.state() == HealthLifecycle::ready);
  assert(health.is_ready());
  assert(health.is_live());

  assert(!health.transition(HealthLifecycle::starting));
  assert(health.state() == HealthLifecycle::ready);

  assert(health.start_draining());
  assert(health.mark_draining());
  assert(health.state() == HealthLifecycle::draining);
  assert(!health.is_ready());
  assert(health.is_live());
  assert(!health.transition(HealthLifecycle::ready));
  assert(health.state() == HealthLifecycle::draining);

  assert(health.mark_stopped());
  assert(health.stop());
  assert(health.state() == HealthLifecycle::stopped);
  assert(!health.is_ready());
  assert(!health.is_live());
  assert(!health.transition(HealthLifecycle::draining));
  assert(!health.transition(HealthLifecycle::ready));
  assert(!health.transition(HealthLifecycle::starting));
  assert(health.state() == HealthLifecycle::stopped);
}

void test_counter_increments_and_saturating_decrements() {
  HealthState health;
  constexpr std::uint64_t max = std::numeric_limits<std::uint64_t>::max();

  // Completing or disconnecting an absent item is harmless.
  health.client_disconnected();
  health.request_completed();
  assert(health.active_clients() == 0U);
  assert(health.pending_requests() == 0U);

  health.client_connected(2U);
  health.increment_active_clients(3U);
  health.client_connected();
  assert(health.active_clients() == 6U);
  health.client_disconnected(2U);
  health.decrement_active_clients(1U);
  assert(health.active_clients() == 3U);
  health.client_disconnected(100U);
  assert(health.active_clients() == 0U);

  health.request_started(4U);
  health.increment_pending_requests(3U);
  health.request_started();
  assert(health.pending_requests() == 8U);
  health.request_completed(2U);
  health.decrement_pending_requests(1U);
  assert(health.pending_requests() == 5U);
  health.request_completed(100U);
  assert(health.pending_requests() == 0U);

  // Zero-count updates do not change either counter.
  health.client_connected(0U);
  health.request_started(0U);
  assert(health.active_clients() == 0U);
  assert(health.pending_requests() == 0U);

  // Increments saturate rather than wrapping, including with a nonzero value.
  health.client_connected(max);
  health.client_connected(1U);
  assert(health.active_clients() == max);
  health.client_disconnected(max - 1U);
  assert(health.active_clients() == 1U);
  health.client_connected(max);
  assert(health.active_clients() == max);

  health.request_started(max);
  health.request_started(1U);
  assert(health.pending_requests() == max);
  health.request_completed(max - 1U);
  assert(health.pending_requests() == 1U);
  health.request_started(max);
  assert(health.pending_requests() == max);

  health.client_disconnected(max);
  health.request_completed(max);
  assert(health.active_clients() == 0U);
  assert(health.pending_requests() == 0U);
}

void test_deterministic_live_and_readiness_json() {
  HealthState health;
  const std::string starting_live =
      R"({"live":true,"state":"starting","active_clients":0,"pending_requests":0})";
  const std::string starting_ready =
      R"({"ready":false,"state":"starting","active_clients":0,"pending_requests":0})";
  assert(health.live_json() == starting_live);
  assert(health.health_json() == starting_live);
  assert(health.readiness_json() == starting_ready);
  assert(health.live_json() == health.live_json());
  assert(health.readiness_json() == health.readiness_json());

  health.mark_ready();
  health.client_connected(7U);
  health.request_started(11U);
  const std::string ready_live =
      R"({"live":true,"state":"ready","active_clients":7,"pending_requests":11})";
  const std::string ready_ready =
      R"({"ready":true,"state":"ready","active_clients":7,"pending_requests":11})";
  assert(health.live_json() == ready_live);
  assert(health.health_json() == ready_live);
  assert(health.readiness_json() == ready_ready);

  health.start_draining();
  const std::string draining_live =
      R"({"live":true,"state":"draining","active_clients":7,"pending_requests":11})";
  const std::string draining_ready =
      R"({"ready":false,"state":"draining","active_clients":7,"pending_requests":11})";
  assert(health.live_json() == draining_live);
  assert(health.readiness_json() == draining_ready);

  health.mark_stopped();
  const std::string stopped_live =
      R"({"live":false,"state":"stopped","active_clients":7,"pending_requests":11})";
  const std::string stopped_ready =
      R"({"ready":false,"state":"stopped","active_clients":7,"pending_requests":11})";
  assert(health.live_json() == stopped_live);
  assert(health.readiness_json() == stopped_ready);
}

void test_reset_restores_fresh_starting_state() {
  HealthState health;
  health.mark_ready();
  health.client_connected(9U);
  health.request_started(13U);
  health.mark_stopped();

  health.reset();
  assert_snapshot(health.snapshot(), HealthLifecycle::starting, 0U, 0U);
  assert(!health.is_ready());
  assert(health.is_live());
  assert(health.live_json() ==
         R"({"live":true,"state":"starting","active_clients":0,"pending_requests":0})");
  assert(health.readiness_json() ==
         R"({"ready":false,"state":"starting","active_clients":0,"pending_requests":0})");

  // Reset is the explicit exception allowing a backward lifecycle transition.
  assert(health.mark_ready());
  health.reset();
  assert(health.state() == HealthLifecycle::starting);
  assert(health.transition_to(HealthLifecycle::ready));
  assert(health.set_state(HealthLifecycle::ready));
}

void test_guard_valid_serving_uses_exact_closed_schema() {
  HealthState health(
      lifecycle_snapshot(LifecycleState::serving, {}, 1U, 7U));
  const std::string expected =
      R"({"ready":true,"state":"serving","reason":null,"reasons":[],"generation":7,"active_clients":3,"pending_requests":5,"dependencies":{"configuration":"healthy","signer":"healthy","authentication":"healthy","secret":"healthy","account":"healthy","store":"healthy","audit":"healthy","writer_lock":"healthy","writer_lease":"healthy","fence":"healthy","private_egress":"healthy","upstream":"healthy","generation":"healthy","recovery":"healthy","reconciliation":"healthy","projection":"healthy","risk":"healthy","kill_switch":"healthy"}})";

  assert(health.lifecycle_managed());
  assert(health.is_ready());
  assert(health.is_live());
  assert(health.state() == HealthLifecycle::ready);
  assert(health.readiness_json() == expected);
  assert(health.readiness_json().size() <= HealthState::max_json_size);
  assert(health.live_json().size() <= HealthState::max_json_size);
  assert(!contains(health.readiness_json(), "987654321"));
  assert(!contains(health.readiness_json(), "123456789"));
  assert(!contains(health.readiness_json(), "fence_epoch"));
  assert(!contains(health.readiness_json(), "fence_counter"));
}

void test_every_lifecycle_state_and_reason_is_serialized() {
  struct StateCase {
    LifecycleState state;
    ReadinessReason reason;
    std::string_view name;
    bool ready;
    bool live;
  };
  const std::array cases{
      StateCase{LifecycleState::validating_configuration,
                ReadinessReason::configuration_pending,
                "validating_configuration", false, true},
      StateCase{LifecycleState::validating_signer,
                ReadinessReason::signer_pending, "validating_signer", false,
                true},
      StateCase{LifecycleState::opening_store,
                ReadinessReason::durable_store_unavailable, "opening_store",
                false, true},
      StateCase{LifecycleState::connecting_upstream,
                ReadinessReason::upstream_unavailable, "connecting_upstream",
                false, true},
      StateCase{LifecycleState::recovering_requests,
                ReadinessReason::recovery_pending, "recovering_requests",
                false, true},
      StateCase{LifecycleState::reconciling_snapshot,
                ReadinessReason::initial_reconciliation_pending,
                "reconciling_snapshot", false, true},
      StateCase{LifecycleState::serving, ReadinessReason::count, "serving",
                true, true},
      StateCase{LifecycleState::degraded, ReadinessReason::risk_unavailable,
                "degraded", false, true},
      StateCase{LifecycleState::draining, ReadinessReason::draining,
                "draining", false, true},
      StateCase{LifecycleState::stopped, ReadinessReason::stopped, "stopped",
                false, false},
  };

  for (const auto& test : cases) {
    const std::vector<ReadinessReason> reasons =
        test.reason == ReadinessReason::count
            ? std::vector<ReadinessReason>{}
            : std::vector<ReadinessReason>{test.reason};
    HealthState health(lifecycle_snapshot(test.state, reasons));
    const auto ready_json = health.readiness_json();
    assert(contains(ready_json,
                    std::string{"\"state\":\""} +
                        std::string{test.name} + "\""));
    assert(health.is_ready() == test.ready);
    assert(health.is_live() == test.live);
    assert(ready_json.size() <= HealthState::max_json_size);
  }

  for (std::uint8_t value = 0U;
       value < static_cast<std::uint8_t>(ReadinessReason::count); ++value) {
    const auto reason = static_cast<ReadinessReason>(value);
    HealthState health(
        lifecycle_snapshot(LifecycleState::degraded, {reason}));
    const std::string name{central::to_string(reason)};
    const std::string exact =
        std::string{"\"reason\":\""} + name +
        "\",\"reasons\":[\"" + name + "\"]";
    const auto ready_json = health.readiness_json();
    assert(contains(ready_json, exact));
    assert(!health.is_ready());
    assert(ready_json.size() <= HealthState::max_json_size);
  }
}

void test_every_current_guard_is_required_for_readiness() {
  using Guard = bool LifecycleGuards::*;
  const std::array<Guard, 20U> guards{
      &LifecycleGuards::configuration_valid,
      &LifecycleGuards::signer_valid,
      &LifecycleGuards::authentication_valid,
      &LifecycleGuards::secret_valid,
      &LifecycleGuards::store_healthy,
      &LifecycleGuards::audit_healthy,
      &LifecycleGuards::writer_lock_held,
      &LifecycleGuards::writer_lease_held,
      &LifecycleGuards::fence_current,
      &LifecycleGuards::private_egress_enabled,
      &LifecycleGuards::upstream_info_healthy,
      &LifecycleGuards::upstream_submission_healthy,
      &LifecycleGuards::recovery_scan_complete,
      &LifecycleGuards::recovery_work_owned,
      &LifecycleGuards::no_unresolved_accepted_or_indeterminate,
      &LifecycleGuards::initial_checkpoint_committed,
      &LifecycleGuards::reconciliation_fresh,
      &LifecycleGuards::projection_within_lag,
      &LifecycleGuards::risk_valid,
      &LifecycleGuards::kill_switch_disengaged,
  };

  for (const auto guard : guards) {
    auto snapshot = std::make_shared<LifecycleSnapshot>(
        *lifecycle_snapshot(LifecycleState::serving, {}));
    snapshot->guards.*guard = false;
    HealthState health(snapshot);
    assert(!health.is_ready());
    assert(contains(health.readiness_json(), "internal_failure"));
  }

  {
    auto snapshot = std::make_shared<LifecycleSnapshot>(
        *lifecycle_snapshot(LifecycleState::serving, {}));
    snapshot->guards.fence_token = {};
    HealthState health(snapshot);
    assert(!health.is_ready());
  }
  for (const auto member :
       {&LifecycleGuards::lifecycle_generation,
        &LifecycleGuards::transport_generation,
        &LifecycleGuards::snapshot_generation}) {
    auto snapshot = std::make_shared<LifecycleSnapshot>(
        *lifecycle_snapshot(LifecycleState::serving, {}));
    snapshot->guards.*member = 0U;
    if (member == &LifecycleGuards::lifecycle_generation) {
      assert(!HealthState(snapshot).lifecycle_managed());
    } else {
      HealthState health(snapshot);
      assert(!health.is_ready());
    }
  }

  auto coordinator_closed = std::make_shared<LifecycleSnapshot>(
      *lifecycle_snapshot(LifecycleState::serving, {}));
  coordinator_closed->ready = false;
  HealthState health(coordinator_closed);
  assert(!health.is_ready());
  assert(contains(health.readiness_json(), "internal_failure"));
}

void test_dependency_statuses_are_closed_and_redacted() {
  auto snapshot = std::make_shared<LifecycleSnapshot>(
      *lifecycle_snapshot(
          LifecycleState::degraded,
          {ReadinessReason::signer_identity_mismatch,
           ReadinessReason::fence_stale, ReadinessReason::recovery_failed,
           ReadinessReason::reconciliation_stale}));
  snapshot->guards.signer_valid = false;
  snapshot->guards.fence_current = false;
  snapshot->guards.transport_generation = 0U;
  snapshot->guards.recovery_scan_complete = false;
  snapshot->guards.recovery_work_owned = false;
  snapshot->guards.initial_checkpoint_committed = false;
  snapshot->guards.reconciliation_fresh = false;
  HealthState health(snapshot);
  const auto json = health.readiness_json();

  assert(contains(json, R"("account":"unhealthy")"));
  assert(contains(json, R"("fence":"unhealthy")"));
  assert(contains(json, R"("generation":"unhealthy")"));
  assert(contains(json, R"("recovery":"unhealthy")"));
  assert(contains(json, R"("reconciliation":"unhealthy")"));
  assert(!contains(json, "987654321"));
  assert(!contains(json, "123456789"));
  assert(json.size() <= HealthState::max_json_size);

  auto unordered = std::make_shared<LifecycleSnapshot>(*snapshot);
  unordered->publication_sequence = 2U;
  unordered->reasons = {ReadinessReason::risk_unavailable,
                        ReadinessReason::configuration_invalid,
                        ReadinessReason::risk_unavailable};
  assert(health.publish_lifecycle_snapshot(unordered));
  assert(contains(
      health.readiness_json(),
      R"("reason":"configuration_invalid","reasons":["configuration_invalid","risk_unavailable"])"));

  auto oversized = std::make_shared<LifecycleSnapshot>(*unordered);
  oversized->publication_sequence = 3U;
  oversized->reasons.assign(10'000U, ReadinessReason::risk_unavailable);
  assert(health.publish_lifecycle_snapshot(oversized));
  const auto bounded = health.readiness_json();
  assert(bounded.size() <= HealthState::max_json_size);
  assert(contains(bounded, "internal_failure"));
}

void test_stale_publications_cannot_reopen_or_hide_dependency_loss() {
  HealthState health(
      lifecycle_snapshot(LifecycleState::serving, {}, 10U, 7U));
  const auto serving_json = health.readiness_json();
  assert(health.is_ready());

  assert(!health.publish_lifecycle_snapshot(
      lifecycle_snapshot(LifecycleState::degraded,
                         {ReadinessReason::upstream_unavailable}, 99U, 6U)));
  assert(health.readiness_json() == serving_json);

  auto old_publication = std::make_shared<LifecycleSnapshot>(
      *lifecycle_snapshot(LifecycleState::degraded,
                          {ReadinessReason::upstream_unavailable}, 9U, 7U));
  assert(!health.publish_lifecycle_snapshot(old_publication));

  auto old_transport = std::make_shared<LifecycleSnapshot>(*old_publication);
  old_transport->publication_sequence = 11U;
  old_transport->guards.transport_generation = 10U;
  assert(!health.publish_lifecycle_snapshot(old_transport));

  auto old_snapshot = std::make_shared<LifecycleSnapshot>(*old_publication);
  old_snapshot->publication_sequence = 11U;
  old_snapshot->guards.snapshot_generation = 12U;
  assert(!health.publish_lifecycle_snapshot(old_snapshot));

  auto old_fence = std::make_shared<LifecycleSnapshot>(*old_publication);
  old_fence->publication_sequence = 11U;
  old_fence->guards.fence_token.fence_counter = 123456788U;
  assert(!health.publish_lifecycle_snapshot(old_fence));

  auto lost = std::make_shared<LifecycleSnapshot>(
      *lifecycle_snapshot(LifecycleState::degraded,
                          {ReadinessReason::durable_store_unavailable}, 11U,
                          7U));
  lost->guards.store_healthy = false;
  assert(health.publish_lifecycle_snapshot(lost));
  assert(!health.is_ready());
  assert(contains(health.readiness_json(), R"("store":"unhealthy")"));
  assert(contains(health.readiness_json(), "durable_store_unavailable"));
  assert(!health.transition(HealthLifecycle::ready));

  auto restarted = std::make_shared<LifecycleSnapshot>(
      *lifecycle_snapshot(LifecycleState::serving, {}, 1U, 8U));
  restarted->guards.fence_token = {.fence_epoch = 1U, .fence_counter = 1U};
  restarted->guards.transport_generation = 1U;
  restarted->guards.snapshot_generation = 1U;
  assert(health.publish_lifecycle_snapshot(restarted));
  assert(health.is_ready());

  health.reset();
  assert(!health.lifecycle_managed());
  assert(health.state() == HealthLifecycle::starting);
  assert(health.mark_ready());
}

}  // namespace

int main() {
  test_lifecycle_names_and_initial_predicates();
  test_snapshot_predicates_match_each_lifecycle();
  test_forward_lifecycle_and_rejected_regressions();
  test_counter_increments_and_saturating_decrements();
  test_deterministic_live_and_readiness_json();
  test_reset_restores_fresh_starting_state();
  test_guard_valid_serving_uses_exact_closed_schema();
  test_every_lifecycle_state_and_reason_is_serialized();
  test_every_current_guard_is_required_for_readiness();
  test_dependency_statuses_are_closed_and_redacted();
  test_stale_publications_cannot_reopen_or_hide_dependency_loss();
}
