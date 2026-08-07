#include "startup_lifecycle.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using central::DependencyEvent;
using central::EventDisposition;
using central::FenceToken;
using central::LifecycleState;
using central::LifecycleTiming;
using central::ReadinessReason;
using central::RetryTarget;

class FakeClock final : public central::LifecycleClock {
 public:
  [[nodiscard]] std::chrono::steady_clock::time_point now() const
      noexcept override {
    return now_;
  }

  void advance(std::chrono::milliseconds amount) { now_ += amount; }
  void set(std::chrono::steady_clock::time_point now) noexcept { now_ = now; }

 private:
  std::chrono::steady_clock::time_point now_{};
};

class FakeScheduler final : public central::RetryScheduler {
 public:
  explicit FakeScheduler(FakeClock& clock) : clock_(clock) {}

  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point when,
      std::function<void()> callback) override {
    ++schedule_calls_;
    if (schedule_calls_ == throw_on_schedule_number_) {
      throw std::runtime_error("injected scheduler failure");
    }
    tasks_.push_back(Task{.id = next_id_++,
                          .when = when,
                          .callback = std::move(callback)});
    return tasks_.back().id;
  }
  void throw_on_nth_next_schedule(std::size_t position) noexcept {
    assert(position > 0U);
    throw_on_schedule_number_ = schedule_calls_ + position;
  }

  [[nodiscard]] std::size_t live_task_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(tasks_.begin(), tasks_.end(),
                      [](const Task& task) { return !task.canceled; }));
  }

  void cancel(central::ScheduledTaskId id) noexcept override {
    const auto found = std::find_if(tasks_.begin(), tasks_.end(),
                                    [id](const Task& task) {
                                      return task.id == id;
                                    });
    if (found != tasks_.end()) found->canceled = true;
  }

  void advance(std::chrono::milliseconds amount) {
    clock_.advance(amount);
    for (;;) {
      auto found = tasks_.end();
      for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
        if (!it->canceled && it->when <= clock_.now() &&
            (found == tasks_.end() || it->when < found->when ||
             (it->when == found->when && it->id < found->id))) {
          found = it;
        }
      }
      if (found == tasks_.end()) break;
      auto callback = std::move(found->callback);
      found->canceled = true;
      callback();
    }
  }

  [[nodiscard]] std::vector<std::chrono::milliseconds> live_delays() const {
    std::vector<std::chrono::milliseconds> result;
    for (const auto& task : tasks_) {
      if (!task.canceled) {
        result.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(
            task.when - clock_.now()));
      }
    }
    std::sort(result.begin(), result.end());
    return result;
  }

 private:
  struct Task {
    central::ScheduledTaskId id{};
    std::chrono::steady_clock::time_point when{};
    std::function<void()> callback;
    bool canceled{};
  };

  FakeClock& clock_;
  central::ScheduledTaskId next_id_{1U};
  std::vector<Task> tasks_;
  std::size_t schedule_calls_{};
  std::size_t throw_on_schedule_number_{};
};

class FakeJitter final : public central::JitterSource {
 public:
  explicit FakeJitter(std::vector<double> samples = {})
      : samples_(std::move(samples)) {}

  [[nodiscard]] double next() override {
    if (next_ == samples_.size()) return 0.0;
    return samples_[next_++];
  }

 private:
  std::vector<double> samples_;
  std::size_t next_{};
};

struct Fixture {
  explicit Fixture(std::vector<double> jitter_samples = {},
                   LifecycleTiming timing = {})
      : scheduler(clock),
        jitter(std::move(jitter_samples)),
        coordinator(
            "account-A", 7U, clock, scheduler, jitter, timing,
            [this](RetryTarget target, std::uint64_t lifecycle_generation,
                   std::uint64_t dependency_generation) {
              retries.push_back(
                  {target, lifecycle_generation, dependency_generation});
            }) {
    coordinator.start();
  }

  struct RetryCall {
    RetryTarget target;
    std::uint64_t lifecycle_generation;
    std::uint64_t dependency_generation;
  };

  [[nodiscard]] DependencyEvent event(DependencyEvent::Kind kind,
                                      std::uint64_t dependency_generation = 0U)
      const {
    const auto snapshot = coordinator.snapshot();
    DependencyEvent result{.kind = kind,
                           .lifecycle_generation =
                               snapshot.guards.lifecycle_generation,
                           .dependency_generation = dependency_generation};
    if (snapshot.guards.fence_token != FenceToken{}) {
      result.fence_token = snapshot.guards.fence_token;
    }
    if (snapshot.guards.transport_generation != 0U) {
      result.transport_generation = snapshot.guards.transport_generation;
    }
    if (snapshot.guards.snapshot_generation != 0U) {
      result.snapshot_generation = snapshot.guards.snapshot_generation;
    }
    return result;
  }

  void apply(DependencyEvent event) {
    assert(coordinator.on_event(event) == EventDisposition::applied);
  }

  FakeClock clock;
  FakeScheduler scheduler;
  FakeJitter jitter;
  std::vector<RetryCall> retries;
  central::StartupCoordinator coordinator;
};

constexpr FenceToken fence_7_2{.fence_epoch = 7U, .fence_counter = 2U};

void reach_opening_store(Fixture& fixture) {
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::validating_configuration);
  fixture.apply(fixture.event(DependencyEvent::Kind::configuration_validated));
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::validating_signer);
  fixture.apply(fixture.event(DependencyEvent::Kind::signer_validated));
  assert(fixture.coordinator.snapshot().state == LifecycleState::opening_store);
}

void reach_serving(Fixture& fixture) {
  reach_opening_store(fixture);
  fixture.apply(
      fixture.event(DependencyEvent::Kind::authentication_validated));
  fixture.apply(fixture.event(DependencyEvent::Kind::secret_validated));
  fixture.apply(fixture.event(DependencyEvent::Kind::store_opened));
  fixture.apply(fixture.event(DependencyEvent::Kind::audit_validated));
  fixture.apply(fixture.event(DependencyEvent::Kind::writer_lock_acquired));

  auto lease = fixture.event(DependencyEvent::Kind::writer_lease_acquired, 1U);
  lease.fence_token = fence_7_2;
  fixture.apply(lease);
  fixture.apply(fixture.event(DependencyEvent::Kind::private_egress_enabled));
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::connecting_upstream);

  auto upstream = fixture.event(DependencyEvent::Kind::upstream_connected, 1U);
  upstream.transport_generation = 1U;
  fixture.apply(upstream);
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::recovering_requests);

  fixture.apply(
      fixture.event(DependencyEvent::Kind::recovery_scan_completed, 1U));
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::reconciling_snapshot);
  fixture.apply(fixture.event(DependencyEvent::Kind::projection_current, 1U));
  fixture.apply(fixture.event(DependencyEvent::Kind::risk_validated, 1U));
  fixture.apply(
      fixture.event(DependencyEvent::Kind::kill_switch_disengaged, 1U));

  auto snapshot = fixture.event(DependencyEvent::Kind::snapshot_committed, 1U);
  snapshot.snapshot_generation = 1U;
  fixture.apply(snapshot);
  const auto serving = fixture.coordinator.snapshot();
  assert(serving.state == LifecycleState::serving);
  assert(serving.ready);
  assert(serving.live);
  assert(serving.reasons.empty());
}

void assert_internal_failure(Fixture& fixture) {
  const auto failed = fixture.coordinator.snapshot();
  assert(failed.state == LifecycleState::stopped);
  assert(!failed.ready);
  assert(!failed.live);
  assert(failed.reasons == std::vector{ReadinessReason::internal_failure});
  const auto denied = fixture.coordinator.write_gate().try_acquire();
  assert(!denied.has_value());
  assert(denied.error() == ReadinessReason::internal_failure);
  assert(fixture.scheduler.live_task_count() == 0U);
}

void test_closed_reason_taxonomy_and_priority() {
  std::set<std::string> names;
  for (std::uint8_t value = 0;
       value < static_cast<std::uint8_t>(ReadinessReason::count); ++value) {
    const auto name = central::to_string(static_cast<ReadinessReason>(value));
    assert(!name.empty());
    assert(name.size() <= 64U);
    assert(names.emplace(name).second);
  }

  Fixture fixture;
  auto initial = fixture.coordinator.snapshot();
  assert(!initial.ready && initial.live);
  assert(initial.reasons ==
         std::vector{ReadinessReason::configuration_pending});

  reach_opening_store(fixture);
  auto store_failure = fixture.event(DependencyEvent::Kind::store_failed);
  store_failure.reason = ReadinessReason::writer_lease_unavailable;
  fixture.apply(store_failure);
  const auto failed = fixture.coordinator.snapshot();
  assert(failed.state == LifecycleState::degraded);
  assert(failed.reasons ==
         std::vector{ReadinessReason::writer_lease_unavailable});
}

void test_graph_rejects_illegal_and_stale_events_deterministically() {
  Fixture fixture;
  assert(fixture.coordinator.on_event(
             fixture.event(DependencyEvent::Kind::signer_validated)) ==
         EventDisposition::illegal_transition);
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::validating_configuration);

  auto stale = fixture.event(DependencyEvent::Kind::configuration_validated);
  stale.lifecycle_generation = 6U;
  assert(fixture.coordinator.on_event(stale) ==
         EventDisposition::ignored_stale);
  assert(fixture.coordinator.snapshot().state ==
         LifecycleState::validating_configuration);

  fixture.apply(fixture.event(DependencyEvent::Kind::configuration_failed));
  const auto stopped = fixture.coordinator.snapshot();
  assert(stopped.state == LifecycleState::stopped);
  assert(!stopped.ready && !stopped.live);
  assert(stopped.reasons ==
         std::vector{ReadinessReason::configuration_invalid});
  assert(fixture.coordinator.on_event(
             fixture.event(DependencyEvent::Kind::configuration_validated)) ==
         EventDisposition::ignored_terminal);
}

void test_serving_requires_all_guards_and_snapshot_is_immutable() {
  Fixture fixture;
  reach_serving(fixture);
  const auto immutable = fixture.coordinator.immutable_snapshot();
  const auto permit = fixture.coordinator.write_gate().try_acquire();
  assert(permit.has_value());
  assert(permit->account == "account-A");
  assert(permit->lifecycle_generation == 7U);
  assert(permit->fence_token == fence_7_2);
  assert(permit->transport_generation == 1U);
  assert(permit->snapshot_generation == 1U);
  assert(fixture.coordinator.write_gate().validate(*permit));

  auto inflight = fixture.event(DependencyEvent::Kind::inflight_changed);
  inflight.active_clients = 9U;
  inflight.pending_requests = 3U;
  fixture.apply(inflight);
  assert(immutable->active_clients == 0U);
  assert(immutable->pending_requests == 0U);
  assert(fixture.coordinator.snapshot().active_clients == 9U);
  assert(fixture.coordinator.snapshot().pending_requests == 3U);
}

void test_dependency_loss_revokes_before_recovery_and_fences_stale_values() {
  Fixture fixture;
  reach_serving(fixture);
  const auto old_permit = fixture.coordinator.write_gate().try_acquire();
  assert(old_permit.has_value());

  auto lost = fixture.event(DependencyEvent::Kind::writer_lease_lost, 1U);
  lost.fence_token = fence_7_2;
  fixture.apply(lost);
  assert(fixture.coordinator.snapshot().state == LifecycleState::degraded);
  assert(!fixture.coordinator.snapshot().ready);
  assert(!fixture.coordinator.write_gate().is_open());
  assert(!fixture.coordinator.write_gate().validate(*old_permit));

  auto stale_reacquire =
      fixture.event(DependencyEvent::Kind::writer_lease_acquired, 2U);
  stale_reacquire.fence_token =
      FenceToken{.fence_epoch = 7U, .fence_counter = 1U};
  assert(fixture.coordinator.on_event(stale_reacquire) ==
         EventDisposition::ignored_stale);
  assert(fixture.coordinator.snapshot().guards.fence_token == fence_7_2);

  const FenceToken fence_7_3{.fence_epoch = 7U, .fence_counter = 3U};
  auto reacquire = fixture.event(DependencyEvent::Kind::writer_lease_acquired,
                                 2U);
  reacquire.fence_token = fence_7_3;
  fixture.apply(reacquire);
  fixture.apply(fixture.event(DependencyEvent::Kind::private_egress_enabled));

  auto stale_transport =
      fixture.event(DependencyEvent::Kind::upstream_connected, 2U);
  stale_transport.fence_token = fence_7_2;
  stale_transport.transport_generation = 2U;
  assert(fixture.coordinator.on_event(stale_transport) ==
         EventDisposition::ignored_stale);

  auto upstream = fixture.event(DependencyEvent::Kind::upstream_connected, 2U);
  upstream.transport_generation = 2U;
  fixture.apply(upstream);
  fixture.apply(
      fixture.event(DependencyEvent::Kind::recovery_scan_completed, 2U));

  auto stale_snapshot =
      fixture.event(DependencyEvent::Kind::snapshot_committed, 1U);
  stale_snapshot.transport_generation = 2U;
  stale_snapshot.snapshot_generation = 1U;
  assert(fixture.coordinator.on_event(stale_snapshot) ==
         EventDisposition::ignored_stale);

  auto snapshot = fixture.event(DependencyEvent::Kind::snapshot_committed, 2U);
  snapshot.transport_generation = 2U;
  snapshot.snapshot_generation = 2U;
  fixture.apply(snapshot);
  const auto recovered = fixture.coordinator.snapshot();
  assert(recovered.state == LifecycleState::serving);
  assert(recovered.guards.fence_token == fence_7_3);
  assert(recovered.guards.transport_generation == 2U);
  assert(recovered.guards.snapshot_generation == 2U);
  assert(!fixture.coordinator.write_gate().validate(*old_permit));
}

void test_retry_jitter_single_flight_and_stability_reset() {
  Fixture fixture({-1.0, -1.0});
  reach_opening_store(fixture);
  fixture.apply(fixture.event(DependencyEvent::Kind::store_failed));
  auto status = fixture.coordinator.retry_status(RetryTarget::store_or_lease);
  assert(status.attempt == 1U && status.timer_scheduled &&
         !status.attempt_in_flight);
  const auto first_delays = fixture.scheduler.live_delays();
  assert(std::find(first_delays.begin(), first_delays.end(), 200ms) !=
         first_delays.end());

  fixture.apply(fixture.event(DependencyEvent::Kind::store_failed));
  assert(fixture.coordinator.retry_status(RetryTarget::store_or_lease).attempt ==
         1U);
  fixture.scheduler.advance(199ms);
  assert(fixture.retries.empty());
  fixture.scheduler.advance(1ms);
  assert(fixture.retries.size() == 1U);
  assert(fixture.retries.front().target == RetryTarget::store_or_lease);
  assert(fixture.coordinator.retry_status(RetryTarget::store_or_lease)
             .attempt_in_flight);

  fixture.apply(fixture.event(DependencyEvent::Kind::store_failed));
  assert(fixture.coordinator.retry_status(RetryTarget::store_or_lease).attempt ==
         2U);
  const auto second_delays = fixture.scheduler.live_delays();
  assert(std::find(second_delays.begin(), second_delays.end(), 400ms) !=
         second_delays.end());

  fixture.apply(fixture.event(DependencyEvent::Kind::store_opened));
  fixture.scheduler.advance(30s);
  assert(fixture.coordinator.retry_status(RetryTarget::store_or_lease).attempt ==
         0U);
}

void test_timing_limits_bound_all_clock_arithmetic_without_sleeping() {
  const auto rejects = [](const LifecycleTiming& timing) {
    FakeClock clock;
    FakeScheduler scheduler(clock);
    FakeJitter jitter;
    try {
      central::StartupCoordinator coordinator("account-A", 7U, clock,
                                              scheduler, jitter, timing);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };

  {
    LifecycleTiming timing;
    timing.store_or_lease.initial =
        LifecycleTiming::max_retry_delay + 1ms;
    timing.store_or_lease.maximum = timing.store_or_lease.initial;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.store_or_lease.maximum =
        LifecycleTiming::max_retry_delay + 1ms;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.upstream.maximum = LifecycleTiming::max_retry_delay + 1ms;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.recovery_or_snapshot.maximum =
        LifecycleTiming::max_retry_delay + 1ms;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.stability_reset = LifecycleTiming::max_stability_reset + 1ms;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.snapshot_refresh = LifecycleTiming::max_snapshot_refresh + 1ms;
    timing.snapshot_freshness = LifecycleTiming::max_snapshot_freshness;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.snapshot_freshness =
        LifecycleTiming::max_snapshot_freshness + 1ms;
    assert(rejects(timing));
  }
  {
    LifecycleTiming timing;
    timing.drain_grace = LifecycleTiming::max_drain_grace + 1ms;
    assert(rejects(timing));
  }

  LifecycleTiming maximum_timing;
  const central::RetryPolicy maximum_retry{
      LifecycleTiming::max_retry_delay,
      LifecycleTiming::max_retry_delay,
      2U,
      0.20};
  maximum_timing.store_or_lease = maximum_retry;
  maximum_timing.upstream = maximum_retry;
  maximum_timing.recovery_or_snapshot = maximum_retry;
  maximum_timing.stability_reset = LifecycleTiming::max_stability_reset;
  maximum_timing.snapshot_refresh = LifecycleTiming::max_snapshot_refresh;
  maximum_timing.snapshot_freshness = LifecycleTiming::max_snapshot_freshness;
  maximum_timing.drain_grace = LifecycleTiming::max_drain_grace;

  Fixture retry_fixture({1.0}, maximum_timing);
  reach_opening_store(retry_fixture);
  retry_fixture.apply(
      retry_fixture.event(DependencyEvent::Kind::store_failed));
  assert(retry_fixture.scheduler.live_delays() ==
         std::vector{LifecycleTiming::max_retry_delay});

  Fixture timer_fixture({}, maximum_timing);
  reach_serving(timer_fixture);
  const auto live_delays = timer_fixture.scheduler.live_delays();
  assert(std::find(live_delays.begin(), live_delays.end(),
                   LifecycleTiming::max_snapshot_refresh) !=
         live_delays.end());
  assert(std::find(live_delays.begin(), live_delays.end(),
                   LifecycleTiming::max_snapshot_freshness) !=
         live_delays.end());
  timer_fixture.apply(
      timer_fixture.event(DependencyEvent::Kind::drain_requested));
  assert(timer_fixture.coordinator.snapshot().state ==
         LifecycleState::draining);
  assert(timer_fixture.scheduler.live_delays() ==
         std::vector{LifecycleTiming::max_drain_grace});

  Fixture overflow_fixture({1.0}, maximum_timing);
  reach_opening_store(overflow_fixture);
  overflow_fixture.clock.set(std::chrono::steady_clock::time_point::max() -
                             1ms);
  bool escaped = false;
  EventDisposition disposition = EventDisposition::illegal_transition;
  try {
    disposition = overflow_fixture.coordinator.on_event(
        overflow_fixture.event(DependencyEvent::Kind::store_failed));
  } catch (...) {
    escaped = true;
  }
  assert(!escaped);
  assert(disposition == EventDisposition::applied);
  assert_internal_failure(overflow_fixture);
}

void test_scheduler_failures_never_escape_and_fail_closed() {
  {
    Fixture fixture;
    reach_opening_store(fixture);
    fixture.scheduler.throw_on_nth_next_schedule(1U);
    assert(fixture.coordinator.on_event(
               fixture.event(DependencyEvent::Kind::store_failed)) ==
           EventDisposition::applied);
    assert_internal_failure(fixture);
  }
  {
    Fixture fixture;
    reach_opening_store(fixture);
    fixture.scheduler.throw_on_nth_next_schedule(1U);
    assert(fixture.coordinator.on_event(
               fixture.event(DependencyEvent::Kind::store_opened)) ==
           EventDisposition::applied);
    assert_internal_failure(fixture);
  }
  {
    Fixture fixture;
    reach_serving(fixture);
    const auto permit = fixture.coordinator.write_gate().try_acquire();
    assert(permit.has_value());
    fixture.scheduler.throw_on_nth_next_schedule(1U);
    bool escaped = false;
    try {
      fixture.coordinator.begin_drain(fixture.clock.now() + 1s);
    } catch (...) {
      escaped = true;
    }
    assert(!escaped);
    assert(!fixture.coordinator.write_gate().validate(*permit));
    assert_internal_failure(fixture);
  }
}

void test_freshness_scheduler_failures_revoke_before_failure_publication() {
  for (const std::size_t failing_schedule : {2U, 3U}) {
    Fixture fixture;
    reach_serving(fixture);
    const auto permit = fixture.coordinator.write_gate().try_acquire();
    assert(permit.has_value());
    const auto publication_before_failure =
        fixture.coordinator.snapshot().publication_sequence;
    fixture.scheduler.throw_on_nth_next_schedule(failing_schedule);

    auto refreshed =
        fixture.event(DependencyEvent::Kind::snapshot_committed, 2U);
    refreshed.snapshot_generation = 2U;
    bool escaped = false;
    EventDisposition disposition = EventDisposition::illegal_transition;
    try {
      disposition = fixture.coordinator.on_event(refreshed);
    } catch (...) {
      escaped = true;
    }

    assert(!escaped);
    assert(disposition == EventDisposition::applied);
    assert(!fixture.coordinator.write_gate().validate(*permit));
    assert(fixture.coordinator.snapshot().publication_sequence >
           publication_before_failure);
    assert_internal_failure(fixture);
  }
}

void test_refresh_failure_uses_freshness_deadline_without_sleeps() {
  Fixture fixture;
  reach_serving(fixture);
  const auto permit = fixture.coordinator.write_gate().try_acquire();
  assert(permit.has_value());

  fixture.scheduler.advance(15s);
  assert(std::any_of(fixture.retries.begin(), fixture.retries.end(),
                     [](const Fixture::RetryCall& call) {
                       return call.target == RetryTarget::snapshot_refresh;
                     }));
  auto refresh_failed = fixture.event(DependencyEvent::Kind::snapshot_failed,
                                      1U);
  fixture.apply(refresh_failed);
  assert(fixture.coordinator.snapshot().ready);
  assert(fixture.coordinator.write_gate().validate(*permit));

  fixture.scheduler.advance(15s);
  const auto expired = fixture.coordinator.snapshot();
  assert(expired.state == LifecycleState::degraded);
  assert(!expired.ready);
  assert(expired.reasons ==
         std::vector{ReadinessReason::reconciliation_stale});
  assert(!fixture.coordinator.write_gate().validate(*permit));
}

void test_stale_snapshot_expiry_does_not_wedge_write_gate() {
  Fixture fixture;
  reach_serving(fixture);
  const auto permit = fixture.coordinator.write_gate().try_acquire();
  assert(permit.has_value());
  assert(fixture.coordinator.write_gate().is_open());

  auto refreshed = fixture.event(DependencyEvent::Kind::snapshot_committed, 2U);
  refreshed.snapshot_generation = 2U;
  fixture.apply(refreshed);
  assert(fixture.coordinator.snapshot().ready);
  assert(fixture.coordinator.write_gate().is_open());

  // Expiry for the superseded snapshot generation must be ignored without
  // permanently closing admission while readiness still reports serving.
  auto stale_expiry = fixture.event(DependencyEvent::Kind::snapshot_expired, 1U);
  stale_expiry.snapshot_generation = 1U;
  stale_expiry.transport_generation = 1U;
  stale_expiry.reason = ReadinessReason::reconciliation_stale;
  assert(fixture.coordinator.on_event(stale_expiry) ==
         EventDisposition::ignored_stale);
  assert(fixture.coordinator.snapshot().ready);
  assert(fixture.coordinator.snapshot().state == LifecycleState::serving);
  assert(fixture.coordinator.write_gate().is_open());
  const auto fresh_permit = fixture.coordinator.write_gate().try_acquire();
  assert(fresh_permit.has_value());
  assert(fixture.coordinator.write_gate().validate(*fresh_permit));
}

void test_drain_order_deadline_and_terminal_states() {
  Fixture fixture;
  reach_serving(fixture);
  const auto permit = fixture.coordinator.write_gate().try_acquire();
  assert(permit.has_value());
  const auto deadline = fixture.clock.now() + 25s;
  fixture.coordinator.begin_drain(deadline);
  auto draining = fixture.coordinator.snapshot();
  assert(draining.state == LifecycleState::draining);
  assert(!draining.ready && draining.live);
  assert(draining.reasons == std::vector{ReadinessReason::draining});
  assert(draining.drain_deadline == deadline);
  assert(!fixture.coordinator.write_gate().validate(*permit));

  assert(fixture.coordinator.on_event(
             fixture.event(DependencyEvent::Kind::drain_store_flushed)) ==
         EventDisposition::illegal_transition);
  fixture.apply(
      fixture.event(DependencyEvent::Kind::drain_work_classified));
  fixture.apply(fixture.event(DependencyEvent::Kind::drain_store_flushed));
  fixture.apply(fixture.event(DependencyEvent::Kind::drain_upstream_closed));
  fixture.apply(fixture.event(DependencyEvent::Kind::drain_writer_released));
  const auto stopped = fixture.coordinator.snapshot();
  assert(stopped.state == LifecycleState::stopped);
  assert(!stopped.ready && !stopped.live);
  assert(fixture.coordinator.on_event(
             fixture.event(DependencyEvent::Kind::snapshot_committed)) ==
         EventDisposition::ignored_terminal);

  Fixture deadline_fixture;
  reach_serving(deadline_fixture);
  deadline_fixture.coordinator.begin_drain(deadline_fixture.clock.now() + 5s);
  deadline_fixture.scheduler.advance(5s);
  const auto deadline_stopped = deadline_fixture.coordinator.snapshot();
  assert(deadline_stopped.state == LifecycleState::stopped);
  assert(deadline_stopped.drain_deadline_expired);
  assert(!deadline_stopped.ready && !deadline_stopped.live);
}

void test_drain_is_terminal_from_every_active_phase() {
  for (const auto stop_after : {
           LifecycleState::validating_configuration,
           LifecycleState::validating_signer,
           LifecycleState::opening_store,
       }) {
    Fixture fixture;
    if (stop_after != LifecycleState::validating_configuration) {
      fixture.apply(
          fixture.event(DependencyEvent::Kind::configuration_validated));
    }
    if (stop_after == LifecycleState::opening_store) {
      fixture.apply(fixture.event(DependencyEvent::Kind::signer_validated));
    }
    assert(fixture.coordinator.snapshot().state == stop_after);
    fixture.coordinator.begin_drain(fixture.clock.now() + 1s);
    assert(fixture.coordinator.snapshot().state == LifecycleState::draining);
    auto late = fixture.event(DependencyEvent::Kind::configuration_validated);
    assert(fixture.coordinator.on_event(late) ==
           EventDisposition::ignored_terminal);
    fixture.scheduler.advance(1s);
    assert(fixture.coordinator.snapshot().state == LifecycleState::stopped);
  }
}

}  // namespace

int main() {
  test_closed_reason_taxonomy_and_priority();
  test_graph_rejects_illegal_and_stale_events_deterministically();
  test_serving_requires_all_guards_and_snapshot_is_immutable();
  test_dependency_loss_revokes_before_recovery_and_fences_stale_values();
  test_retry_jitter_single_flight_and_stability_reset();
  test_timing_limits_bound_all_clock_arithmetic_without_sleeping();
  test_scheduler_failures_never_escape_and_fail_closed();
  test_freshness_scheduler_failures_revoke_before_failure_publication();
  test_refresh_failure_uses_freshness_deadline_without_sleeps();
  test_stale_snapshot_expiry_does_not_wedge_write_gate();
  test_drain_order_deadline_and_terminal_states();
  test_drain_is_terminal_from_every_active_phase();
}
