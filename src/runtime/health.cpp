#include "health.hpp"

#include <array>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <utility>

namespace central {

std::string_view to_string(HealthLifecycle state) noexcept {
  switch (state) {
    case HealthLifecycle::starting:
      return "starting";
    case HealthLifecycle::ready:
      return "ready";
    case HealthLifecycle::draining:
      return "draining";
    case HealthLifecycle::stopped:
      return "stopped";
  }
  return "starting";
}

namespace {

bool nonzero(FenceToken token) noexcept {
  return token.fence_epoch != 0U || token.fence_counter != 0U;
}

bool fence_precedes(FenceToken candidate, FenceToken current) noexcept {
  return candidate.fence_epoch < current.fence_epoch ||
         (candidate.fence_epoch == current.fence_epoch &&
          candidate.fence_counter < current.fence_counter);
}

bool all_serving_guards(const LifecycleGuards& guards) noexcept {
  return guards.configuration_valid && guards.signer_valid &&
         guards.authentication_valid && guards.secret_valid &&
         guards.store_healthy && guards.audit_healthy &&
         guards.writer_lock_held && guards.writer_lease_held &&
         guards.fence_current && nonzero(guards.fence_token) &&
         guards.private_egress_enabled && guards.upstream_info_healthy &&
         guards.upstream_submission_healthy &&
         guards.recovery_scan_complete && guards.recovery_work_owned &&
         guards.no_unresolved_accepted_or_indeterminate &&
         guards.initial_checkpoint_committed &&
         guards.reconciliation_fresh && guards.projection_within_lag &&
         guards.risk_valid && guards.kill_switch_disengaged &&
         guards.lifecycle_generation != 0U &&
         guards.transport_generation != 0U &&
         guards.snapshot_generation != 0U;
}

HealthLifecycle compatibility_state(LifecycleState state) noexcept {
  switch (state) {
    case LifecycleState::serving:
      return HealthLifecycle::ready;
    case LifecycleState::draining:
      return HealthLifecycle::draining;
    case LifecycleState::stopped:
      return HealthLifecycle::stopped;
    default:
      return HealthLifecycle::starting;
  }
}

constexpr std::size_t readiness_reason_count =
    static_cast<std::size_t>(ReadinessReason::count);

struct NormalizedReasons {
  std::array<ReadinessReason, readiness_reason_count> values{};
  std::size_t size{};

  [[nodiscard]] bool empty() const noexcept { return size == 0U; }
  [[nodiscard]] ReadinessReason front() const noexcept { return values[0]; }
  [[nodiscard]] ReadinessReason operator[](std::size_t index) const noexcept {
    return values[index];
  }
  [[nodiscard]] bool contains(ReadinessReason reason) const noexcept {
    for (std::size_t index = 0U; index < size; ++index) {
      if (values[index] == reason) return true;
    }
    return false;
  }
  void push_back(ReadinessReason reason) noexcept {
    if (size < values.size()) values[size++] = reason;
  }
};


NormalizedReasons normalized_reasons(
    const LifecycleSnapshot& snapshot) noexcept {
  NormalizedReasons result;
  std::array<bool, readiness_reason_count> active{};
  bool invalid_reason = snapshot.reasons.size() > readiness_reason_count;
  const auto scanned =
      snapshot.reasons.size() < readiness_reason_count
          ? snapshot.reasons.size()
          : readiness_reason_count;
  for (std::size_t index = 0U; index < scanned; ++index) {
    const auto value = static_cast<std::uint8_t>(snapshot.reasons[index]);
    if (value >= static_cast<std::uint8_t>(ReadinessReason::count)) {
      invalid_reason = true;
    } else {
      active[value] = true;
    }
  }
  for (std::size_t value = 0U; value < readiness_reason_count; ++value) {
    if (active[value]) {
      result.push_back(static_cast<ReadinessReason>(value));
    }
  }

  const bool computed_ready =
      snapshot.state == LifecycleState::serving &&
      all_serving_guards(snapshot.guards) && result.empty();
  const bool inconsistent = snapshot.ready != computed_ready ||
                            (result.empty() &&
                             snapshot.state != LifecycleState::serving);
  if ((invalid_reason || inconsistent) &&
      !result.contains(ReadinessReason::internal_failure)) {
    result.push_back(ReadinessReason::internal_failure);
  }
  return result;
}

bool lifecycle_ready(const LifecycleSnapshot& snapshot,
                     const NormalizedReasons& reasons) noexcept {
  return snapshot.ready && snapshot.state == LifecycleState::serving &&
         all_serving_guards(snapshot.guards) && reasons.empty();
}

bool lifecycle_live(const LifecycleSnapshot& snapshot,
                    const NormalizedReasons& reasons) noexcept {
  return snapshot.live && snapshot.state != LifecycleState::stopped &&
         !reasons.contains(ReadinessReason::internal_failure);
}

bool any_reason(const NormalizedReasons& reasons,
                std::initializer_list<ReadinessReason> candidates) noexcept {
  for (const auto candidate : candidates) {
    if (reasons.contains(candidate)) return true;
  }
  return false;
}

DependencyCondition dependency_condition(
    bool healthy, const NormalizedReasons& reasons,
    std::initializer_list<ReadinessReason> failures) noexcept {
  if (any_reason(reasons, failures) ||
      reasons.contains(ReadinessReason::internal_failure)) {
    return DependencyCondition::unhealthy;
  }
  if (healthy) return DependencyCondition::healthy;
  return DependencyCondition::unknown;
}

std::string_view condition_name(DependencyCondition condition) noexcept {
  switch (condition) {
    case DependencyCondition::unknown:
      return "unknown";
    case DependencyCondition::healthy:
      return "healthy";
    case DependencyCondition::unhealthy:
      return "unhealthy";
  }
  return "unhealthy";
}

}  // namespace

HealthState::HealthState(ImmutableLifecycleSnapshot snapshot) noexcept {
  static_cast<void>(publish_lifecycle_snapshot(std::move(snapshot)));
}

bool HealthState::transition(Lifecycle target) noexcept {
  if (lifecycle_managed()) return false;
  auto current = state_.load(std::memory_order_acquire);
  for (;;) {
    if (current == target) return true;
    if (static_cast<std::uint8_t>(target) <
        static_cast<std::uint8_t>(current)) {
      return false;
    }
    if (state_.compare_exchange_weak(current, target,
                                      std::memory_order_acq_rel,
                                      std::memory_order_acquire)) {
      return true;
    }
  }
}

HealthState::Lifecycle HealthState::state() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    return compatibility_state(current->state);
  }
  return state_.load(std::memory_order_acquire);
}

bool HealthState::is_ready() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    const auto reasons = normalized_reasons(*current);
    return lifecycle_ready(*current, reasons);
  }
  return state() == Lifecycle::ready;
}

bool HealthState::is_live() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    const auto reasons = normalized_reasons(*current);
    return lifecycle_live(*current, reasons);
  }
  return state() != Lifecycle::stopped;
}

void HealthState::increment(std::atomic<std::uint64_t>& value,
                            std::uint64_t count) noexcept {
  if (count == 0) return;
  auto current = value.load(std::memory_order_relaxed);
  for (;;) {
    const auto maximum = (std::numeric_limits<std::uint64_t>::max)();
    const auto next = count > maximum - current ? maximum : current + count;
    if (value.compare_exchange_weak(current, next, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

void HealthState::decrement(std::atomic<std::uint64_t>& value,
                            std::uint64_t count) noexcept {
  if (count == 0) return;
  auto current = value.load(std::memory_order_relaxed);
  for (;;) {
    const auto next = current < count ? 0 : current - count;
    if (value.compare_exchange_weak(current, next, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

void HealthState::client_connected(std::uint64_t count) noexcept {
  increment(active_clients_, count);
}

void HealthState::client_disconnected(std::uint64_t count) noexcept {
  decrement(active_clients_, count);
}

void HealthState::request_started(std::uint64_t count) noexcept {
  increment(pending_requests_, count);
}

void HealthState::request_completed(std::uint64_t count) noexcept {
  decrement(pending_requests_, count);
}

std::uint64_t HealthState::active_clients() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    return current->active_clients;
  }
  return active_clients_.load(std::memory_order_relaxed);
}

std::uint64_t HealthState::pending_requests() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    return current->pending_requests;
  }
  return pending_requests_.load(std::memory_order_relaxed);
}

HealthState::Snapshot HealthState::snapshot() const noexcept {
  if (const auto current = lifecycle_snapshot()) {
    return Snapshot{compatibility_state(current->state),
                    current->active_clients, current->pending_requests};
  }
  return Snapshot{state_.load(std::memory_order_acquire),
                  active_clients_.load(std::memory_order_relaxed),
                  pending_requests_.load(std::memory_order_relaxed)};
}

bool HealthState::publish_lifecycle_snapshot(
    ImmutableLifecycleSnapshot candidate) noexcept {
  if (!candidate || candidate->guards.lifecycle_generation == 0U ||
      candidate->publication_sequence == 0U) {
    return false;
  }

  auto current = lifecycle_snapshot_.load(std::memory_order_acquire);
  for (;;) {
    if (current.get() == candidate.get()) return true;
    if (current) {
      const auto current_generation = current->guards.lifecycle_generation;
      const auto candidate_generation = candidate->guards.lifecycle_generation;
      if (candidate_generation < current_generation) return false;
      if (candidate_generation == current_generation) {
        if (candidate->publication_sequence <= current->publication_sequence ||
            candidate->guards.transport_generation <
                current->guards.transport_generation ||
            candidate->guards.snapshot_generation <
                current->guards.snapshot_generation ||
            (nonzero(current->guards.fence_token) &&
             fence_precedes(candidate->guards.fence_token,
                            current->guards.fence_token))) {
          return false;
        }
      }
    }
    if (lifecycle_snapshot_.compare_exchange_weak(
            current, candidate, std::memory_order_release,
            std::memory_order_acquire)) {
      return true;
    }
  }
}

HealthState::ImmutableLifecycleSnapshot HealthState::lifecycle_snapshot()
    const noexcept {
  return lifecycle_snapshot_.load(std::memory_order_acquire);
}

bool HealthState::lifecycle_managed() const noexcept {
  return static_cast<bool>(lifecycle_snapshot());
}

void HealthState::reset() noexcept {
  active_clients_.store(0, std::memory_order_relaxed);
  pending_requests_.store(0, std::memory_order_relaxed);
  state_.store(Lifecycle::starting, std::memory_order_release);
  lifecycle_snapshot_.store(ImmutableLifecycleSnapshot{},
                            std::memory_order_release);
}

namespace {

void append_snapshot(std::string& output, const HealthSnapshot& snapshot,
                     std::string_view predicate_name, bool predicate) {
  output += R"({")";
  output += predicate_name;
  output += R"(":)";
  output += predicate ? "true" : "false";
  output += R"(,"state":")";
  output += to_string(snapshot.state);
  output += R"(","active_clients":)";
  output += std::to_string(snapshot.active_clients);
  output += R"(,"pending_requests":)";
  output += std::to_string(snapshot.pending_requests);
  output.push_back('}');
}

void append_dependency(std::string& output, bool& first,
                       std::string_view name,
                       DependencyCondition condition) {
  if (!first) output.push_back(',');
  first = false;
  output.push_back('"');
  output += name;
  output += R"(":")";
  output += condition_name(condition);
  output.push_back('"');
}

void append_lifecycle_snapshot(
    std::string& output, const LifecycleSnapshot& snapshot,
    const NormalizedReasons& reasons,
    std::string_view predicate_name, bool predicate) {
  output += R"({")";
  output += predicate_name;
  output += R"(":)";
  output += predicate ? "true" : "false";
  output += R"(,"state":")";
  output += to_string(snapshot.state);
  output += R"(","reason":)";
  if (reasons.empty()) {
    output += "null";
  } else {
    output.push_back('"');
    output += to_string(reasons.front());
    output.push_back('"');
  }
  output += R"(,"reasons":[)";
  for (std::size_t index = 0U; index < reasons.size; ++index) {
    if (index != 0U) output.push_back(',');
    output.push_back('"');
    output += to_string(reasons[index]);
    output.push_back('"');
  }
  output += R"(],"generation":)";
  output += std::to_string(snapshot.guards.lifecycle_generation);
  output += R"(,"active_clients":)";
  output += std::to_string(snapshot.active_clients);
  output += R"(,"pending_requests":)";
  output += std::to_string(snapshot.pending_requests);
  output += R"(,"dependencies":{)";

  const auto& guards = snapshot.guards;
  bool first = true;
  append_dependency(
      output, first, "configuration",
      dependency_condition(
          guards.configuration_valid, reasons,
          {ReadinessReason::configuration_invalid}));
  append_dependency(
      output, first, "signer",
      dependency_condition(
          guards.signer_valid, reasons,
          {ReadinessReason::signer_unavailable,
           ReadinessReason::signer_identity_mismatch}));
  append_dependency(
      output, first, "authentication",
      dependency_condition(
          guards.authentication_valid, reasons,
          {ReadinessReason::authentication_unavailable}));
  append_dependency(
      output, first, "secret",
      dependency_condition(guards.secret_valid, reasons,
                           {ReadinessReason::secret_unavailable}));
  append_dependency(
      output, first, "account",
      dependency_condition(
          guards.configuration_valid && guards.signer_valid, reasons,
          {ReadinessReason::configuration_invalid,
           ReadinessReason::signer_unavailable,
           ReadinessReason::signer_identity_mismatch}));
  append_dependency(
      output, first, "store",
      dependency_condition(
          guards.store_healthy, reasons,
          {ReadinessReason::durable_store_unavailable}));
  append_dependency(
      output, first, "audit",
      dependency_condition(guards.audit_healthy, reasons,
                           {ReadinessReason::audit_unavailable}));
  append_dependency(
      output, first, "writer_lock",
      dependency_condition(
          guards.writer_lock_held, reasons,
          {ReadinessReason::writer_lock_unavailable}));
  append_dependency(
      output, first, "writer_lease",
      dependency_condition(
          guards.writer_lease_held, reasons,
          {ReadinessReason::writer_lease_unavailable,
           ReadinessReason::writer_lease_lost}));
  append_dependency(
      output, first, "fence",
      dependency_condition(
          guards.fence_current && nonzero(guards.fence_token), reasons,
          {ReadinessReason::writer_lease_lost,
           ReadinessReason::fence_stale}));
  append_dependency(
      output, first, "private_egress",
      dependency_condition(
          guards.private_egress_enabled, reasons,
          {ReadinessReason::private_egress_unavailable}));
  append_dependency(
      output, first, "upstream",
      dependency_condition(
          guards.upstream_info_healthy &&
              guards.upstream_submission_healthy,
          reasons, {ReadinessReason::upstream_unavailable}));
  append_dependency(
      output, first, "generation",
      dependency_condition(
          guards.lifecycle_generation != 0U &&
              guards.transport_generation != 0U &&
              guards.snapshot_generation != 0U,
          reasons, {ReadinessReason::fence_stale}));
  append_dependency(
      output, first, "recovery",
      dependency_condition(
          guards.recovery_scan_complete && guards.recovery_work_owned &&
              guards.no_unresolved_accepted_or_indeterminate,
          reasons,
          {ReadinessReason::recovery_failed,
           ReadinessReason::recovery_work_unowned,
           ReadinessReason::recovery_work_unresolved}));
  append_dependency(
      output, first, "reconciliation",
      dependency_condition(
          guards.initial_checkpoint_committed &&
              guards.reconciliation_fresh,
          reasons,
          {ReadinessReason::initial_reconciliation_failed,
           ReadinessReason::reconciliation_stale,
           ReadinessReason::recovery_checkpoint_failed}));
  append_dependency(
      output, first, "projection",
      dependency_condition(guards.projection_within_lag, reasons,
                           {ReadinessReason::projection_lagged}));
  append_dependency(
      output, first, "risk",
      dependency_condition(guards.risk_valid, reasons,
                           {ReadinessReason::risk_unavailable}));
  append_dependency(
      output, first, "kill_switch",
      dependency_condition(guards.kill_switch_disengaged, reasons,
                           {ReadinessReason::kill_switch_engaged}));
  output += "}}";
}

}  // namespace

std::string HealthState::live_json() const {
  if (const auto current = lifecycle_snapshot()) {
    const auto reasons = normalized_reasons(*current);
    std::string output;
    output.reserve(max_json_size);
    append_lifecycle_snapshot(output, *current, reasons, "live",
                              lifecycle_live(*current, reasons));
    return output;
  }
  const auto current = snapshot();
  std::string output;
  output.reserve(96);
  append_snapshot(output, current, "live", current.live());
  return output;
}

std::string HealthState::health_json() const { return live_json(); }

std::string HealthState::readiness_json() const {
  if (const auto current = lifecycle_snapshot()) {
    const auto reasons = normalized_reasons(*current);
    std::string output;
    output.reserve(max_json_size);
    append_lifecycle_snapshot(output, *current, reasons, "ready",
                              lifecycle_ready(*current, reasons));
    return output;
  }
  const auto current = snapshot();
  std::string output;
  output.reserve(96);
  append_snapshot(output, current, "ready", current.ready());
  return output;
}

}  // namespace central
