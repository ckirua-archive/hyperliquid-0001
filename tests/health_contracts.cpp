#include "health.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using central::HealthResponse;
using central::HealthRoute;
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

std::shared_ptr<LifecycleSnapshot> mutable_snapshot(
    LifecycleState state = LifecycleState::serving,
    std::vector<ReadinessReason> reasons = {},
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

void assert_unready(const HealthResponse& response) {
  assert(response.status == 503);
  assert(contains(response.body, R"("ready":false)"));
}

void test_guard_valid_serving_has_one_closed_atomic_schema() {
  HealthState health(mutable_snapshot());
  const auto ready = health.response(HealthRoute::ready);
  const auto live = health.response(HealthRoute::live);
  const std::string expected =
      R"({"ready":true,"state":"serving","reason":null,"reasons":[],"generation":7,"active_clients":3,"pending_requests":5,"dependencies":{"configuration":"healthy","signer":"healthy","authentication":"healthy","secret":"healthy","account":"healthy","store":"healthy","audit":"healthy","writer_lock":"healthy","writer_lease":"healthy","fence":"healthy","private_egress":"healthy","upstream":"healthy","generation":"healthy","recovery":"healthy","reconciliation":"healthy","projection":"healthy","risk":"healthy","kill_switch":"healthy"},"generations":{"signer":"healthy","store":"healthy","lease":"healthy","feed":"healthy","recovery":"healthy","audit":"healthy","gateway":"healthy","projection":"healthy"}})";

  assert(ready.status == 200);
  assert(ready.body == expected);
  assert(live.status == 200);
  assert(contains(live.body, R"("live":true)"));
  assert(ready.body.size() <= HealthState::max_json_size);
  assert(live.body.size() <= HealthState::max_json_size);
  assert(!contains(ready.body, "987654321"));
  assert(!contains(ready.body, "123456789"));
  assert(!contains(ready.body, "fence_epoch"));
  assert(!contains(ready.body, "fence_counter"));
}

void test_every_serving_guard_is_required() {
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
    auto snapshot = mutable_snapshot();
    snapshot->guards.*guard = false;
    HealthState health(snapshot);
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, "internal_failure"));
  }
}

void test_every_authoritative_generation_is_required_and_reported() {
  {
    auto snapshot = mutable_snapshot();
    snapshot->guards.lifecycle_generation = 0U;
    HealthState health(snapshot);
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, R"("generation":0)"));
  }
  {
    auto snapshot = mutable_snapshot();
    snapshot->publication_sequence = 0U;
    HealthState health(snapshot);
    assert_unready(health.response(HealthRoute::ready));
  }
  {
    auto snapshot = mutable_snapshot();
    snapshot->guards.fence_token = {};
    HealthState health(snapshot);
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, R"("lease":"unhealthy")"));
  }
  {
    auto snapshot = mutable_snapshot();
    snapshot->guards.transport_generation = 0U;
    HealthState health(snapshot);
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, R"("gateway":"unhealthy")"));
  }
  {
    auto snapshot = mutable_snapshot();
    snapshot->guards.snapshot_generation = 0U;
    HealthState health(snapshot);
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, R"("feed":"unhealthy")"));
    assert(contains(ready.body, R"("recovery":"unhealthy")"));
    assert(contains(ready.body, R"("projection":"unhealthy")"));
  }

  const auto ready = HealthState(mutable_snapshot()).response(HealthRoute::ready);
  for (const std::string_view name :
       {"signer", "store", "lease", "feed", "recovery", "audit", "gateway",
        "projection"}) {
    assert(contains(ready.body,
                    std::string{"\""} + std::string{name} + "\":\"healthy\""));
  }
}

void test_every_lifecycle_state_and_reason_is_serialized() {
  struct StateCase {
    LifecycleState state;
    ReadinessReason reason;
    std::string_view name;
    bool live;
  };
  const std::array cases{
      StateCase{LifecycleState::validating_configuration,
                ReadinessReason::configuration_pending,
                "validating_configuration", true},
      StateCase{LifecycleState::validating_signer,
                ReadinessReason::signer_pending, "validating_signer", true},
      StateCase{LifecycleState::opening_store,
                ReadinessReason::durable_store_unavailable, "opening_store",
                true},
      StateCase{LifecycleState::connecting_upstream,
                ReadinessReason::upstream_unavailable, "connecting_upstream",
                true},
      StateCase{LifecycleState::recovering_requests,
                ReadinessReason::recovery_pending, "recovering_requests", true},
      StateCase{LifecycleState::reconciling_snapshot,
                ReadinessReason::initial_reconciliation_pending,
                "reconciling_snapshot", true},
      StateCase{LifecycleState::degraded, ReadinessReason::risk_unavailable,
                "degraded", true},
      StateCase{LifecycleState::draining, ReadinessReason::draining,
                "draining", true},
      StateCase{LifecycleState::stopped, ReadinessReason::stopped, "stopped",
                false},
  };

  for (const auto& test : cases) {
    HealthState health(mutable_snapshot(test.state, {test.reason}));
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body,
                    std::string{"\"state\":\""} +
                        std::string{test.name} + "\""));
    const auto live = health.response(HealthRoute::live);
    assert(live.status == (test.live ? 200 : 503));
    assert(contains(live.body, test.live ? R"("live":true)"
                                        : R"("live":false)"));
  }

  for (std::uint8_t value = 0U;
       value < static_cast<std::uint8_t>(ReadinessReason::count); ++value) {
    const auto reason = static_cast<ReadinessReason>(value);
    HealthState health(
        mutable_snapshot(LifecycleState::degraded, {reason}));
    const std::string name{central::to_string(reason)};
    const std::string exact =
        std::string{"\"reason\":\""} + name +
        "\",\"reasons\":[\"" + name + "\"]";
    const auto ready = health.response(HealthRoute::ready);
    assert_unready(ready);
    assert(contains(ready.body, exact));
    assert(ready.body.size() <= HealthState::max_json_size);
  }
}

void test_reason_ordering_bounding_and_redaction() {
  auto snapshot = mutable_snapshot(
      LifecycleState::degraded,
      {ReadinessReason::risk_unavailable,
       ReadinessReason::configuration_invalid,
       ReadinessReason::risk_unavailable});
  HealthState health(snapshot);
  const auto ordered = health.response(HealthRoute::ready);
  assert(contains(
      ordered.body,
      R"("reason":"configuration_invalid","reasons":["configuration_invalid","risk_unavailable"])"));

  auto oversized = mutable_snapshot(
      LifecycleState::degraded,
      std::vector<ReadinessReason>(10'000U,
                                   ReadinessReason::risk_unavailable),
      2U);
  assert(health.publish_lifecycle_snapshot(oversized));
  const auto bounded = health.response(HealthRoute::ready);
  assert(bounded.body.size() <= HealthState::max_json_size);
  assert(contains(bounded.body, "internal_failure"));
  assert(!contains(bounded.body, "987654321"));
  assert(!contains(bounded.body, "123456789"));
}

void test_stale_publications_cannot_reopen_or_hide_dependency_loss() {
  HealthState health(mutable_snapshot(LifecycleState::serving, {}, 10U, 7U));
  const auto serving = health.response(HealthRoute::ready);
  assert(serving.status == 200);

  assert(!health.publish_lifecycle_snapshot(
      mutable_snapshot(LifecycleState::degraded,
                       {ReadinessReason::upstream_unavailable}, 99U, 6U)));
  assert(health.response(HealthRoute::ready).body == serving.body);

  auto old_publication = mutable_snapshot(
      LifecycleState::degraded, {ReadinessReason::upstream_unavailable}, 9U,
      7U);
  assert(!health.publish_lifecycle_snapshot(old_publication));

  auto old_transport = mutable_snapshot(
      LifecycleState::degraded, {ReadinessReason::upstream_unavailable}, 11U,
      7U);
  old_transport->guards.transport_generation = 10U;
  assert(!health.publish_lifecycle_snapshot(old_transport));

  auto old_feed = mutable_snapshot(
      LifecycleState::degraded, {ReadinessReason::reconciliation_stale}, 11U,
      7U);
  old_feed->guards.snapshot_generation = 12U;
  assert(!health.publish_lifecycle_snapshot(old_feed));

  auto old_lease = mutable_snapshot(
      LifecycleState::degraded, {ReadinessReason::writer_lease_lost}, 11U,
      7U);
  old_lease->guards.fence_token.fence_counter = 123456788U;
  assert(!health.publish_lifecycle_snapshot(old_lease));

  auto lost = mutable_snapshot(
      LifecycleState::degraded,
      {ReadinessReason::durable_store_unavailable}, 11U, 7U);
  lost->guards.store_healthy = false;
  assert(health.publish_lifecycle_snapshot(lost));
  const auto degraded = health.response(HealthRoute::ready);
  assert_unready(degraded);
  assert(contains(degraded.body, R"("store":"unhealthy")"));

  auto restarted = mutable_snapshot(LifecycleState::serving, {}, 1U, 8U);
  restarted->guards.fence_token = {.fence_epoch = 1U, .fence_counter = 1U};
  restarted->guards.transport_generation = 1U;
  restarted->guards.snapshot_generation = 1U;
  assert(health.publish_lifecycle_snapshot(restarted));
  assert(health.response(HealthRoute::ready).status == 200);
}

void test_status_and_body_remain_bound_to_the_captured_snapshot() {
  HealthState health(mutable_snapshot(LifecycleState::serving, {}, 1U, 7U));
  const auto captured = health.response(HealthRoute::ready);
  assert(captured.status == 200);
  assert(contains(captured.body, R"("ready":true)"));

  auto degraded = mutable_snapshot(
      LifecycleState::degraded, {ReadinessReason::upstream_unavailable}, 2U,
      7U);
  degraded->guards.upstream_info_healthy = false;
  degraded->guards.upstream_submission_healthy = false;
  assert(health.publish_lifecycle_snapshot(degraded));

  assert(captured.status == 200);
  assert(contains(captured.body, R"("ready":true)"));
  const auto current = health.response(HealthRoute::ready);
  assert_unready(current);
  assert(contains(current.body, "upstream_unavailable"));
}

}  // namespace

int main() {
  test_guard_valid_serving_has_one_closed_atomic_schema();
  test_every_serving_guard_is_required();
  test_every_authoritative_generation_is_required_and_reported();
  test_every_lifecycle_state_and_reason_is_serialized();
  test_reason_ordering_bounding_and_redaction();
  test_stale_publications_cannot_reopen_or_hide_dependency_loss();
  test_status_and_body_remain_bound_to_the_captured_snapshot();
}
