#include "health.hpp"

#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using central::HealthLifecycle;
using central::HealthSnapshot;
using central::HealthState;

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

}  // namespace

int main() {
  test_lifecycle_names_and_initial_predicates();
  test_snapshot_predicates_match_each_lifecycle();
  test_forward_lifecycle_and_rejected_regressions();
  test_counter_increments_and_saturating_decrements();
  test_deterministic_live_and_readiness_json();
  test_reset_restores_fresh_starting_state();
}
