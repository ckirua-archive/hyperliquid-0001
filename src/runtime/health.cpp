#include "health.hpp"

#include <array>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace central {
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

DependencyCondition generation_condition(bool current) noexcept {
  return current ? DependencyCondition::healthy
                 : DependencyCondition::unhealthy;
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


namespace {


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
  output += R"(},"generations":{)";
  first = true;
  append_dependency(output, first, "signer",
                    generation_condition(guards.lifecycle_generation != 0U));
  append_dependency(output, first, "store",
                    generation_condition(guards.lifecycle_generation != 0U));
  append_dependency(output, first, "lease",
                    generation_condition(nonzero(guards.fence_token)));
  append_dependency(output, first, "feed",
                    generation_condition(guards.snapshot_generation != 0U));
  append_dependency(output, first, "recovery",
                    generation_condition(guards.snapshot_generation != 0U));
  append_dependency(output, first, "audit",
                    generation_condition(guards.lifecycle_generation != 0U));
  append_dependency(output, first, "gateway",
                    generation_condition(guards.transport_generation != 0U));
  append_dependency(output, first, "projection",
                    generation_condition(guards.snapshot_generation != 0U));
  output += "}}";
}

}  // namespace

HealthResponse HealthState::response(HealthRoute route) const {
  const auto current = lifecycle_snapshot();
  const std::string_view predicate_name =
      route == HealthRoute::ready ? "ready" : "live";
  if (!current) {
    std::string body;
    body.reserve(192U);
    body += R"({")";
    body += predicate_name;
    body +=
        R"(":false,"state":"stopped","reason":"internal_failure","reasons":["internal_failure"],"generation":0,"active_clients":0,"pending_requests":0,"dependencies":{},"generations":{}})";
    return HealthResponse{503, std::move(body)};
  }

  const auto reasons = normalized_reasons(*current);
  const bool predicate =
      route == HealthRoute::ready ? lifecycle_ready(*current, reasons)
                                  : lifecycle_live(*current, reasons);
  std::string body;
  body.reserve(max_json_size);
  append_lifecycle_snapshot(body, *current, reasons, predicate_name, predicate);
  return HealthResponse{predicate ? 200 : 503, std::move(body)};
}

}  // namespace central
