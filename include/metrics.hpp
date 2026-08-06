#pragma once

#include "audit.hpp"
#include "reconciliation.hpp"
#include "startup_lifecycle.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace central {
namespace metrics_detail {
[[nodiscard]] constexpr std::uint64_t saturating_add(
    std::uint64_t left, std::uint64_t right) noexcept {
  const auto maximum = (std::numeric_limits<std::uint64_t>::max)();
  return right > maximum - left ? maximum : left + right;
}

[[nodiscard]] constexpr std::uint64_t saturating_multiply(
    std::uint64_t left, std::uint64_t right) noexcept {
  const auto maximum = (std::numeric_limits<std::uint64_t>::max)();
  return left != 0U && right > maximum / left ? maximum : left * right;
}

inline void saturating_add(std::atomic<std::uint64_t>& value,
                           std::uint64_t count) noexcept {
  auto current = value.load(std::memory_order_relaxed);
  for (;;) {
    const auto next = saturating_add(current, count);
    if (next == current ||
        value.compare_exchange_weak(current, next, std::memory_order_relaxed,
                                    std::memory_order_relaxed)) {
      return;
    }
  }
}
}  // namespace metrics_detail


// A lock-free (where supported by the platform) aggregate for elapsed times.
// Updates use relaxed atomics; a snapshot is an inexpensive, best-effort view of
// all updates that happened before each individual load.
class AtomicLatency {
 public:
  struct Snapshot {
    std::uint64_t samples{0};
    std::uint64_t total_nanoseconds{0};
    std::uint64_t minimum_nanoseconds{0};
    std::uint64_t maximum_nanoseconds{0};

    [[nodiscard]] bool empty() const noexcept { return samples == 0; }
    [[nodiscard]] std::uint64_t average_nanoseconds() const noexcept {
      return samples == 0 ? 0 : total_nanoseconds / samples;
    }
  };

  constexpr AtomicLatency() noexcept = default;
  AtomicLatency(const AtomicLatency&) = delete;
  AtomicLatency& operator=(const AtomicLatency&) = delete;

  void observe(std::chrono::nanoseconds elapsed) noexcept {
    auto value = elapsed.count();
    if (value < 0) value = 0;
    const auto nanoseconds = static_cast<std::uint64_t>(value);
    metrics_detail::saturating_add(samples_, 1U);
    metrics_detail::saturating_add(total_nanoseconds_, nanoseconds);
    update_minimum(nanoseconds);
    update_maximum(nanoseconds);
  }

  template <typename Rep, typename Period>
  void observe(std::chrono::duration<Rep, Period> elapsed) noexcept {
    observe(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
  }

  [[nodiscard]] Snapshot snapshot() const noexcept {
    const auto samples = samples_.load(std::memory_order_relaxed);
    const auto minimum = minimum_nanoseconds_.load(std::memory_order_relaxed);
    return Snapshot{samples,
                    total_nanoseconds_.load(std::memory_order_relaxed),
                    samples == 0 ? 0 : minimum,
                    maximum_nanoseconds_.load(std::memory_order_relaxed)};
  }

  void reset() noexcept {
    samples_.store(0, std::memory_order_relaxed);
    total_nanoseconds_.store(0, std::memory_order_relaxed);
    minimum_nanoseconds_.store(kNoMinimum, std::memory_order_relaxed);
    maximum_nanoseconds_.store(0, std::memory_order_relaxed);
  }

 private:
  static constexpr std::uint64_t kNoMinimum =
      (std::numeric_limits<std::uint64_t>::max)();

  void update_minimum(std::uint64_t value) noexcept {
    auto current = minimum_nanoseconds_.load(std::memory_order_relaxed);
    while (value < current &&
           !minimum_nanoseconds_.compare_exchange_weak(
               current, value, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
  }
  void update_maximum(std::uint64_t value) noexcept {
    auto current = maximum_nanoseconds_.load(std::memory_order_relaxed);
    while (value > current &&
           !maximum_nanoseconds_.compare_exchange_weak(
               current, value, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
  }

  std::atomic<std::uint64_t> samples_{0};
  std::atomic<std::uint64_t> total_nanoseconds_{0};
  std::atomic<std::uint64_t> minimum_nanoseconds_{kNoMinimum};
  std::atomic<std::uint64_t> maximum_nanoseconds_{0};
};

inline constexpr std::array<std::uint64_t, 14>
    operational_latency_bucket_nanoseconds{
        1'000'000ULL,     5'000'000ULL,     10'000'000ULL,
        25'000'000ULL,    50'000'000ULL,    100'000'000ULL,
        250'000'000ULL,   500'000'000ULL,   750'000'000ULL,
        1'000'000'000ULL, 2'000'000'000ULL, 5'000'000'000ULL,
        10'000'000'000ULL, 30'000'000'000ULL};

struct FixedLatencySnapshot {
  std::array<std::uint64_t, operational_latency_bucket_nanoseconds.size()>
      buckets{};  // Non-cumulative counts; index is enum/fixed-boundary keyed.
  std::uint64_t overflow{};
  std::uint64_t samples{};
  std::uint64_t total_nanoseconds{};

  [[nodiscard]] std::uint64_t quantile_upper_bound(
      std::uint32_t numerator, std::uint32_t denominator = 100U) const noexcept {
    if (samples == 0U || denominator == 0U || numerator == 0U) return 0U;
    const auto whole = samples / denominator;
    const auto remainder = samples % denominator;
    const auto whole_rank =
        metrics_detail::saturating_multiply(whole, numerator);
    // remainder and both operands are uint32-bounded, so this product cannot
    // overflow uint64_t.
    const auto partial_rank =
        (remainder * numerator + denominator - 1U) / denominator;
    const auto rank =
        metrics_detail::saturating_add(whole_rank, partial_rank);
    std::uint64_t cumulative = 0U;
    for (std::size_t index = 0; index < buckets.size(); ++index) {
      cumulative =
          metrics_detail::saturating_add(cumulative, buckets[index]);
      if (cumulative >= rank) {
        return operational_latency_bucket_nanoseconds[index];
      }
    }
    return operational_latency_bucket_nanoseconds.back();
  }
};

class AtomicFixedLatency {
 public:
  void observe(std::chrono::nanoseconds elapsed) noexcept {
    auto count = elapsed.count();
    if (count < 0) count = 0;
    const auto value = static_cast<std::uint64_t>(count);
    metrics_detail::saturating_add(samples_, 1U);
    metrics_detail::saturating_add(total_, value);
    for (std::size_t index = 0;
         index < operational_latency_bucket_nanoseconds.size(); ++index) {
      if (value <= operational_latency_bucket_nanoseconds[index]) {
        metrics_detail::saturating_add(buckets_[index], 1U);
        return;
      }
    }
    metrics_detail::saturating_add(overflow_, 1U);
  }

  template <typename Rep, typename Period>
  void observe(std::chrono::duration<Rep, Period> elapsed) noexcept {
    observe(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
  }

  [[nodiscard]] FixedLatencySnapshot snapshot() const noexcept {
    FixedLatencySnapshot result;
    for (std::size_t index = 0; index < result.buckets.size(); ++index) {
      result.buckets[index] = buckets_[index].load(std::memory_order_relaxed);
    }
    result.overflow = overflow_.load(std::memory_order_relaxed);
    result.samples = samples_.load(std::memory_order_relaxed);
    result.total_nanoseconds = total_.load(std::memory_order_relaxed);
    return result;
  }

  void reset() noexcept {
    for (auto& bucket : buckets_) bucket.store(0U, std::memory_order_relaxed);
    overflow_.store(0U, std::memory_order_relaxed);
    samples_.store(0U, std::memory_order_relaxed);
    total_.store(0U, std::memory_order_relaxed);
  }

 private:
  std::array<std::atomic<std::uint64_t>,
             operational_latency_bucket_nanoseconds.size()>
      buckets_{};
  std::atomic<std::uint64_t> overflow_{0};
  std::atomic<std::uint64_t> samples_{0};
  std::atomic<std::uint64_t> total_{0};
};

// These are metric dimensions only. Domain state and error dimensions use the
// owning component's enums below; callers cannot supply arbitrary label text.
enum class GatewaySignal : std::uint8_t {
  enqueued,
  response,
  duplicate_response,
  unknown_transport,
  tombstone_hit,
  tombstone_expired,
  callback_delivered,
  callback_dropped,
  correlation_mismatch,
  count,
};
enum class AuditSignal : std::uint8_t { committed, failed, dropped, count };
enum class LeaseSignal : std::uint8_t {
  acquired,
  renewed,
  released,
  fenced,
  count,
};
enum class RecoverySignal : std::uint8_t {
  claimed,
  resolved,
  unresolved,
  failed,
  count,
};
enum class ObservabilityDropReason : std::uint8_t {
  rate_limited,
  too_many_fields,
  oversized,
  invalid_utf8,
  sink_failure,
  count,
};

template <typename Enum, Enum Last>
inline constexpr std::size_t enum_count = static_cast<std::size_t>(Last) + 1U;

template <std::size_t Size>
using MetricValues = std::array<std::uint64_t, Size>;

inline constexpr std::size_t risk_decision_count = 2U;
inline constexpr std::size_t risk_code_count =
    enum_count<hyperliquid::risk::RiskCode,
               hyperliquid::risk::RiskCode::internal_failure>;
inline constexpr std::size_t risk_disposition_count =
    enum_count<hyperliquid::RiskDisposition,
               hyperliquid::RiskDisposition::released>;
inline constexpr std::size_t outcome_count =
    enum_count<hyperliquid::CanonicalOrderOutcome,
               hyperliquid::CanonicalOrderOutcome::indeterminate>;
inline constexpr std::size_t outcome_source_count =
    enum_count<hyperliquid::OutcomeSource,
               hyperliquid::OutcomeSource::reconciliation>;
inline constexpr std::size_t outcome_reason_count =
    enum_count<hyperliquid::OutcomeReason,
               hyperliquid::OutcomeReason::internal_error>;
inline constexpr std::size_t durable_request_status_count =
    enum_count<hyperliquid::DurableRequestStatus,
               hyperliquid::DurableRequestStatus::invalid_rejected>;
inline constexpr std::size_t durable_order_status_count =
    enum_count<hyperliquid::DurableClientOrderStatus,
               hyperliquid::DurableClientOrderStatus::filled>;
inline constexpr std::size_t store_error_count =
    enum_count<hyperliquid::StoreErrorCode,
               hyperliquid::StoreErrorCode::unavailable>;
inline constexpr std::size_t transaction_boundary_count =
    enum_count<hyperliquid::TransactionBoundary,
               hyperliquid::TransactionBoundary::epoch_install>;
inline constexpr std::size_t lease_error_count =
    enum_count<hyperliquid::runtime::LeaseError,
               hyperliquid::runtime::LeaseError::permit_revoked>;
inline constexpr std::size_t audit_event_count =
    enum_count<hyperliquid::runtime::AuditEventType,
               hyperliquid::runtime::AuditEventType::operator_break_glass>;
inline constexpr std::size_t audit_failure_count =
    enum_count<hyperliquid::runtime::AuditFailureCode,
               hyperliquid::runtime::AuditFailureCode::receipt_mismatch>;
inline constexpr std::size_t lifecycle_state_count =
    enum_count<LifecycleState, LifecycleState::stopped>;
inline constexpr std::size_t readiness_reason_count =
    static_cast<std::size_t>(ReadinessReason::count);
inline constexpr std::size_t reconciliation_error_count =
    enum_count<hyperliquid::ReconciliationErrorCode,
               hyperliquid::ReconciliationErrorCode::normalization_failure>;

struct OperationalMetricsSnapshot {
  MetricValues<risk_decision_count> risk_decisions{};
  MetricValues<risk_code_count> risk_rejections{};
  MetricValues<risk_disposition_count> risk_dispositions{};
  std::uint64_t policy_epoch{};
  std::uint64_t kill_switch_engaged{};

  MetricValues<outcome_count * outcome_source_count> order_outcomes{};
  MetricValues<outcome_reason_count> order_failures{};
  MetricValues<static_cast<std::size_t>(GatewaySignal::count)> gateway_signals{};

  MetricValues<durable_request_status_count> durable_request_states{};
  MetricValues<durable_order_status_count> durable_order_states{};
  MetricValues<transaction_boundary_count * store_error_count> store_errors{};
  std::uint64_t durable_tombstones{};
  std::uint64_t unresolved_recovery_records{};
  std::uint64_t store_healthy{};

  MetricValues<static_cast<std::size_t>(LeaseSignal::count)> lease_signals{};
  MetricValues<lease_error_count> lease_errors{};
  std::uint64_t lease_held{};
  std::uint64_t lease_seconds_remaining{};
  std::uint64_t fence_epoch{};
  std::uint64_t fence_counter{};

  MetricValues<audit_event_count> audit_events{};
  MetricValues<audit_failure_count> audit_failures{};
  MetricValues<static_cast<std::size_t>(AuditSignal::count)> audit_signals{};
  std::uint64_t audit_healthy{};

  MetricValues<lifecycle_state_count> lifecycle_transitions{};
  MetricValues<readiness_reason_count> readiness_reasons{};
  MetricValues<static_cast<std::size_t>(RecoverySignal::count)> recovery_signals{};
  MetricValues<reconciliation_error_count> reconciliation_errors{};
  std::uint64_t lifecycle_state{};
  std::uint64_t ready{};
  std::uint64_t recovery_queue_depth{};

  MetricValues<static_cast<std::size_t>(ObservabilityDropReason::count)>
      observability_drops{};
  std::uint64_t structured_events_emitted{};
  std::uint64_t account_label_slots_used{};
  std::uint64_t principal_label_slots_used{};
  std::uint64_t account_label_overflow{};
  std::uint64_t principal_label_overflow{};

  FixedLatencySnapshot end_to_end_latency{};
  FixedLatencySnapshot upstream_latency{};
  FixedLatencySnapshot lease_renew_latency{};
  FixedLatencySnapshot sqlite_transaction_latency{};
};

struct MetricsSnapshot {
  std::uint64_t ingress_messages{0};
  std::uint64_t auth_failures{0};
  std::uint64_t rate_limits{0};
  std::uint64_t upstream_requests{0};
  std::uint64_t upstream_errors{0};
  std::uint64_t active_clients{0};
  std::uint64_t queue_overflows{0};
  AtomicLatency::Snapshot upstream_latency{};
  std::uint64_t backpressure_rejections{0};
  std::uint64_t duplicate_requests{0};
  std::uint64_t malformed_requests{0};
  // Operational fields are appended so existing aggregate initialization and
  // every legacy metric name remain source-compatible.
  std::uint64_t pending_requests{0};
  std::uint64_t queue_depth{0};
  std::uint64_t reconnect_attempts{0};
  std::uint64_t accepted_requests{0};
  std::uint64_t rejected_requests{0};
  std::uint64_t timeout_count{0};
  std::uint64_t reconciliation_age_seconds{0};
  OperationalMetricsSnapshot operational{};
};

namespace metrics_detail {
inline void append_number(std::string& output, std::string_view name,
                          std::uint64_t value) {
  output += "\"";
  output += name;
  output += "\":";
  output += std::to_string(value);
}
template <std::size_t Size>
void append_array(std::string& output, std::string_view name,
                  const std::array<std::uint64_t, Size>& values) {
  output += "\"";
  output += name;
  output += "\":[";
  for (std::size_t index = 0; index < Size; ++index) {
    if (index != 0U) output.push_back(',');
    output += std::to_string(values[index]);
  }
  output.push_back(']');
}
inline void append_histogram(std::string& output, std::string_view name,
                             const FixedLatencySnapshot& value) {
  output += "\"";
  output += name;
  output += "\":{\"buckets\":[";
  for (std::size_t index = 0; index < value.buckets.size(); ++index) {
    if (index != 0U) output.push_back(',');
    output += std::to_string(value.buckets[index]);
  }
  output += "],\"overflow\":" + std::to_string(value.overflow);
  output += ",\"samples\":" + std::to_string(value.samples);
  output += ",\"total_nanoseconds\":" +
            std::to_string(value.total_nanoseconds) + "}";
}
}  // namespace metrics_detail

[[nodiscard]] inline std::string metrics_json(const MetricsSnapshot& snapshot) {
  const auto& latency = snapshot.upstream_latency;
  const auto& op = snapshot.operational;
  std::string output;
  output.reserve(4096U);
  output += R"({"active_clients":)" + std::to_string(snapshot.active_clients);
  output += R"(,"pending_requests":)" + std::to_string(snapshot.pending_requests);
  output += R"(,"queue_depth":)" + std::to_string(snapshot.queue_depth);
  output += R"(,"reconnect_attempts":)" + std::to_string(snapshot.reconnect_attempts);
  output += R"(,"upstream_latency":{"samples":)" + std::to_string(latency.samples);
  output += R"(,"average_nanoseconds":)" + std::to_string(latency.average_nanoseconds());
  output += R"(,"minimum_nanoseconds":)" + std::to_string(latency.minimum_nanoseconds);
  output += R"(,"maximum_nanoseconds":)" + std::to_string(latency.maximum_nanoseconds) + "}";
  output += R"(,"accepted_requests":)" + std::to_string(snapshot.accepted_requests);
  output += R"(,"rejected_requests":)" + std::to_string(snapshot.rejected_requests);
  output += R"(,"timeout_count":)" + std::to_string(snapshot.timeout_count);
  output += R"(,"reconciliation_age_seconds":)" + std::to_string(snapshot.reconciliation_age_seconds);
  output += R"(,"ingress_messages":)" + std::to_string(snapshot.ingress_messages);
  output += R"(,"auth_failures":)" + std::to_string(snapshot.auth_failures);
  output += R"(,"rate_limits":)" + std::to_string(snapshot.rate_limits);
  output += R"(,"upstream_requests":)" + std::to_string(snapshot.upstream_requests);
  output += R"(,"upstream_errors":)" + std::to_string(snapshot.upstream_errors);
  output += R"(,"queue_overflows":)" + std::to_string(snapshot.queue_overflows);
  output += R"(,"backpressure_rejections":)" + std::to_string(snapshot.backpressure_rejections);
  output += R"(,"duplicate_requests":)" + std::to_string(snapshot.duplicate_requests);
  output += R"(,"malformed_requests":)" + std::to_string(snapshot.malformed_requests);
  output += R"(,"operational":{)";
  metrics_detail::append_array(output, "risk_decisions", op.risk_decisions);
  output.push_back(',');
  metrics_detail::append_array(output, "risk_rejections", op.risk_rejections);
  output.push_back(',');
  metrics_detail::append_array(output, "risk_dispositions", op.risk_dispositions);
  output += ",";
  metrics_detail::append_number(output, "policy_epoch", op.policy_epoch);
  output += ",";
  metrics_detail::append_number(output, "kill_switch_engaged", op.kill_switch_engaged);
  output.push_back(',');
  metrics_detail::append_array(output, "order_outcomes", op.order_outcomes);
  output.push_back(',');
  metrics_detail::append_array(output, "order_failures", op.order_failures);
  output.push_back(',');
  metrics_detail::append_array(output, "gateway_signals", op.gateway_signals);
  output.push_back(',');
  metrics_detail::append_array(output, "durable_request_states", op.durable_request_states);
  output.push_back(',');
  metrics_detail::append_array(output, "durable_order_states", op.durable_order_states);
  output.push_back(',');
  metrics_detail::append_array(output, "store_errors", op.store_errors);
  output += ",";
  metrics_detail::append_number(output, "durable_tombstones", op.durable_tombstones);
  output += ",";
  metrics_detail::append_number(output, "unresolved_recovery_records", op.unresolved_recovery_records);
  output += ",";
  metrics_detail::append_number(output, "store_healthy", op.store_healthy);
  output.push_back(',');
  metrics_detail::append_array(output, "lease_signals", op.lease_signals);
  output.push_back(',');
  metrics_detail::append_array(output, "lease_errors", op.lease_errors);
  output += ",";
  metrics_detail::append_number(output, "lease_held", op.lease_held);
  output += ",";
  metrics_detail::append_number(output, "lease_seconds_remaining", op.lease_seconds_remaining);
  output += ",";
  metrics_detail::append_number(output, "fence_epoch", op.fence_epoch);
  output += ",";
  metrics_detail::append_number(output, "fence_counter", op.fence_counter);
  output.push_back(',');
  metrics_detail::append_array(output, "audit_events", op.audit_events);
  output.push_back(',');
  metrics_detail::append_array(output, "audit_failures", op.audit_failures);
  output.push_back(',');
  metrics_detail::append_array(output, "audit_signals", op.audit_signals);
  output += ",";
  metrics_detail::append_number(output, "audit_healthy", op.audit_healthy);
  output.push_back(',');
  metrics_detail::append_array(output, "lifecycle_transitions", op.lifecycle_transitions);
  output.push_back(',');
  metrics_detail::append_array(output, "readiness_reasons", op.readiness_reasons);
  output.push_back(',');
  metrics_detail::append_array(output, "recovery_signals", op.recovery_signals);
  output.push_back(',');
  metrics_detail::append_array(output, "reconciliation_errors", op.reconciliation_errors);
  output += ",";
  metrics_detail::append_number(output, "lifecycle_state", op.lifecycle_state);
  output += ",";
  metrics_detail::append_number(output, "ready", op.ready);
  output += ",";
  metrics_detail::append_number(output, "recovery_queue_depth", op.recovery_queue_depth);
  output.push_back(',');
  metrics_detail::append_array(output, "observability_drops", op.observability_drops);
  output += ",";
  metrics_detail::append_number(output, "structured_events_emitted", op.structured_events_emitted);
  output += ",";
  metrics_detail::append_number(output, "account_label_slots_used", op.account_label_slots_used);
  output += ",";
  metrics_detail::append_number(output, "principal_label_slots_used", op.principal_label_slots_used);
  output += ",";
  metrics_detail::append_number(output, "account_label_overflow", op.account_label_overflow);
  output += ",";
  metrics_detail::append_number(output, "principal_label_overflow", op.principal_label_overflow);
  output.push_back(',');
  metrics_detail::append_histogram(output, "end_to_end_latency", op.end_to_end_latency);
  output.push_back(',');
  metrics_detail::append_histogram(output, "upstream_fixed_latency", op.upstream_latency);
  output.push_back(',');
  metrics_detail::append_histogram(output, "lease_renew_latency", op.lease_renew_latency);
  output.push_back(',');
  metrics_detail::append_histogram(output, "sqlite_transaction_latency", op.sqlite_transaction_latency);
  output += "}}";
  return output;
}

[[nodiscard]] inline std::string metrics_prometheus(
    const MetricsSnapshot& snapshot) {
  constexpr std::array<std::string_view, risk_code_count> risk_code_names{
      "risk_kill_switch",
      "risk_asset_not_allowed",
      "risk_decimal_out_of_range",
      "risk_arithmetic_overflow",
      "risk_batch_size_limit",
      "risk_order_size_limit",
      "risk_order_notional_limit",
      "risk_market_snapshot_unavailable",
      "risk_market_data_stale",
      "risk_reference_price_unavailable",
      "risk_price_band",
      "risk_account_snapshot_unavailable",
      "risk_account_state_stale",
      "risk_initial_reconciliation_required",
      "risk_reduce_only_no_position",
      "risk_reduce_only_wrong_side",
      "risk_reduce_only_exceeds_position",
      "risk_position_limit",
      "risk_asset_exposure_limit",
      "risk_principal_open_order_limit",
      "risk_principal_notional_limit",
      "risk_principal_exposure_limit",
      "risk_account_open_order_limit",
      "risk_account_notional_limit",
      "risk_account_exposure_limit",
      "risk_global_open_order_limit",
      "risk_global_notional_limit",
      "risk_global_exposure_limit",
      "risk_amend_target_unknown",
      "risk_amend_ownership_conflict",
      "risk_state_conflict",
      "risk_audit_unavailable",
      "risk_internal_failure"};
  constexpr std::array<std::string_view, risk_disposition_count>
      risk_disposition_names{"reserved", "submission_unknown", "open",
                             "released"};
  constexpr std::array<std::string_view,
                       static_cast<std::size_t>(GatewaySignal::count)>
      gateway_names{"enqueued",          "response",
                    "duplicate_response", "unknown_transport",
                    "tombstone_hit",      "tombstone_expired",
                    "callback_delivered", "callback_dropped",
                    "correlation_mismatch"};
  constexpr std::array<std::string_view, durable_request_status_count>
      request_state_names{"reserved",          "risk_approved",
                          "retryable_pre_submit", "submit_armed",
                          "uncertain",         "accepted",
                          "upstream_rejected", "risk_rejected",
                          "invalid_rejected"};
  constexpr std::array<std::string_view, durable_order_status_count>
      order_state_names{"reserved", "risk_approved", "submit_armed",
                        "uncertain", "open",          "rejected",
                        "canceled",  "filled"};
  constexpr std::array<std::string_view,
                       static_cast<std::size_t>(LeaseSignal::count)>
      lease_names{"acquired", "renewed", "released", "fenced"};
  constexpr std::array<std::string_view,
                       static_cast<std::size_t>(AuditSignal::count)>
      audit_names{"committed", "failed", "dropped"};
  constexpr std::array<std::string_view,
                       static_cast<std::size_t>(RecoverySignal::count)>
      recovery_names{"claimed", "resolved", "unresolved", "failed"};
  constexpr std::array<std::string_view,
                       static_cast<std::size_t>(
                           ObservabilityDropReason::count)>
      drop_names{"rate_limited", "too_many_fields", "oversized",
                 "invalid_utf8", "sink_failure"};
  constexpr std::array store_error_names{
      std::string_view{"busy"},       std::string_view{"io"},
      std::string_view{"full"},       std::string_view{"corrupt"},
      std::string_view{"account_mismatch"},
      std::string_view{"stale_fence"},
      std::string_view{"invalid_transition"},
      std::string_view{"invalid_record"},
      std::string_view{"divergent_outcome"},
      std::string_view{"unavailable"}};
  constexpr std::array transaction_boundary_names{
      std::string_view{"reserve"},         std::string_view{"risk"},
      std::string_view{"arm"},             std::string_view{"terminal_commit"},
      std::string_view{"recovery_claim"},  std::string_view{"recovery_commit"},
      std::string_view{"epoch_install"}};
  constexpr std::array lease_error_names{
      std::string_view{"unavailable"},
      std::string_view{"account_mismatch"},
      std::string_view{"writer_held"},
      std::string_view{"epoch_not_prepared"},
      std::string_view{"epoch_not_advanced"},
      std::string_view{"stale_epoch"},
      std::string_view{"stale_fence"},
      std::string_view{"wrong_holder"},
      std::string_view{"expired"},
      std::string_view{"released"},
      std::string_view{"invalid_timing"},
      std::string_view{"invalid_record"},
      std::string_view{"dependency_unavailable"},
      std::string_view{"insufficient_lifetime"},
      std::string_view{"permit_mismatch"},
      std::string_view{"permit_consumed"},
      std::string_view{"permit_revoked"}};
  constexpr std::array audit_event_names{
      std::string_view{"authentication_decision"},
      std::string_view{"durable_reservation"},
      std::string_view{"deduplication_hit"},
      std::string_view{"risk_decision"},
      std::string_view{"risk_reservation_transition"},
      std::string_view{"lease_acquired"},
      std::string_view{"lease_renewal_lost"},
      std::string_view{"lease_released"},
      std::string_view{"fenced_write_rejected"},
      std::string_view{"signing_decision"},
      std::string_view{"submission_emitted"},
      std::string_view{"canonical_outcome_committed"},
      std::string_view{"response_made_durable"},
      std::string_view{"reconciliation_correction"},
      std::string_view{"reconciliation_ambiguity"},
      std::string_view{"configuration_validation"},
      std::string_view{"signer_loaded"},
      std::string_view{"signer_rotation"},
      std::string_view{"backup_completed"},
      std::string_view{"restore_completed"},
      std::string_view{"readiness_transition"},
      std::string_view{"recovery_transition"},
      std::string_view{"operator_break_glass"}};
  constexpr std::array audit_failure_names{
      std::string_view{"invalid_event_type"},
      std::string_view{"invalid_decision"},
      std::string_view{"missing_required_field"},
      std::string_view{"invalid_field"},
      std::string_view{"field_too_long"},
      std::string_view{"invalid_utf8"},
      std::string_view{"forbidden_content"},
      std::string_view{"too_many_details"},
      std::string_view{"invalid_outcome"},
      std::string_view{"sink_unavailable"},
      std::string_view{"sink_rejected"},
      std::string_view{"receipt_mismatch"}};
  constexpr std::array reconciliation_error_names{
      std::string_view{"invalid_binding"},
      std::string_view{"account_mismatch"},
      std::string_view{"stale_transport_generation"},
      std::string_view{"invalid_snapshot_generation"},
      std::string_view{"incomplete_snapshot"},
      std::string_view{"pagination_limit_exceeded"},
      std::string_view{"oversized_bundle"},
      std::string_view{"invalid_recovery_record"},
      std::string_view{"duplicate_recovery_record"},
      std::string_view{"invalid_snapshot_identity"},
      std::string_view{"contradictory_evidence"},
      std::string_view{"invalid_sequence"},
      std::string_view{"normalization_failure"}};
  static_assert(store_error_names.size() == store_error_count);
  static_assert(transaction_boundary_names.size() ==
                transaction_boundary_count);
  static_assert(lease_error_names.size() == lease_error_count);
  static_assert(audit_event_names.size() == audit_event_count);
  static_assert(audit_failure_names.size() == audit_failure_count);
  static_assert(reconciliation_error_names.size() ==
                reconciliation_error_count);
  const auto& op = snapshot.operational;
  std::string output;
  output.reserve(8192U);
  const auto line = [&output](std::string_view name, std::uint64_t value) {
    output += name;
    output.push_back(' ');
    output += std::to_string(value);
    output.push_back('\n');
  };
  const auto labeled =
      [&output](std::string_view name, std::string_view key,
                std::string_view value, std::uint64_t count) {
        output += name;
        output += "{";
        output += key;
        output += "=\"";
        output += value;
        output += "\"} ";
        output += std::to_string(count);
        output.push_back('\n');
      };
  const auto labeled2 =
      [&output](std::string_view name, std::string_view first_key,
                std::string_view first_value, std::string_view second_key,
                std::string_view second_value, std::uint64_t count) {
        output += name;
        output += "{";
        output += first_key;
        output += "=\"";
        output += first_value;
        output += "\",";
        output += second_key;
        output += "=\"";
        output += second_value;
        output += "\"} ";
        output += std::to_string(count);
        output.push_back('\n');
      };
  line("central_active_clients", snapshot.active_clients);
  line("central_pending_requests", snapshot.pending_requests);
  line("central_queue_depth", snapshot.queue_depth);
  line("central_queue_overflows_total", snapshot.queue_overflows);
  line("central_durable_tombstones", op.durable_tombstones);
  line("central_unresolved_recovery_records",
       op.unresolved_recovery_records);
  line("central_store_healthy", op.store_healthy);
  line("central_audit_healthy", op.audit_healthy);
  line("central_lease_held", op.lease_held);
  line("central_lease_seconds_remaining", op.lease_seconds_remaining);
  line("central_fence_epoch", op.fence_epoch);
  line("central_fence_counter", op.fence_counter);
  line("central_policy_epoch", op.policy_epoch);
  line("central_kill_switch_engaged", op.kill_switch_engaged);
  line("central_ready", op.ready);
  line("central_recovery_queue_depth", op.recovery_queue_depth);
  line("central_structured_events_emitted_total",
       op.structured_events_emitted);
  line("central_account_label_slots_used", op.account_label_slots_used);
  line("central_principal_label_slots_used", op.principal_label_slots_used);
  line("central_account_label_overflow_total", op.account_label_overflow);
  line("central_principal_label_overflow_total", op.principal_label_overflow);
  line("central_ingress_messages_total", snapshot.ingress_messages);
  line("central_auth_failures_total", snapshot.auth_failures);
  line("central_rate_limits_total", snapshot.rate_limits);
  line("central_upstream_requests_total", snapshot.upstream_requests);
  line("central_upstream_errors_total", snapshot.upstream_errors);
  line("central_upstream_latency_samples",
       snapshot.upstream_latency.samples);
  line("central_upstream_latency_total_nanoseconds",
       snapshot.upstream_latency.total_nanoseconds);
  line("central_upstream_latency_average_nanoseconds",
       snapshot.upstream_latency.average_nanoseconds());
  line("central_upstream_latency_minimum_nanoseconds",
       snapshot.upstream_latency.minimum_nanoseconds);
  line("central_upstream_latency_maximum_nanoseconds",
       snapshot.upstream_latency.maximum_nanoseconds);
  line("central_backpressure_rejections_total",
       snapshot.backpressure_rejections);
  line("central_duplicate_requests_total", snapshot.duplicate_requests);
  line("central_malformed_requests_total", snapshot.malformed_requests);
  line("central_reconnect_attempts_total", snapshot.reconnect_attempts);
  line("central_accepted_requests_total", snapshot.accepted_requests);
  line("central_rejected_requests_total", snapshot.rejected_requests);
  line("central_timeouts_total", snapshot.timeout_count);
  line("central_reconciliation_age_seconds",
       snapshot.reconciliation_age_seconds);
  labeled("central_risk_decisions_total", "result", "allowed",
          op.risk_decisions[0]);
  labeled("central_risk_decisions_total", "result", "rejected",
          op.risk_decisions[1]);
  for (std::size_t index = 0; index < op.risk_rejections.size(); ++index) {
    labeled("central_risk_rejections_total", "code",
            risk_code_names[index], op.risk_rejections[index]);
  }
  for (std::size_t index = 0; index < risk_disposition_names.size();
       ++index) {
    labeled("central_risk_disposition", "state",
            risk_disposition_names[index], op.risk_dispositions[index]);
  }
  for (std::size_t index = 0; index < gateway_names.size(); ++index) {
    labeled("central_gateway_signals_total", "signal", gateway_names[index],
            op.gateway_signals[index]);
  }
  for (std::size_t index = 0; index < request_state_names.size(); ++index) {
    labeled("central_durable_request_state", "state",
            request_state_names[index], op.durable_request_states[index]);
  }
  for (std::size_t index = 0; index < order_state_names.size(); ++index) {
    labeled("central_durable_order_state", "state", order_state_names[index],
            op.durable_order_states[index]);
  }
  for (std::size_t index = 0; index < lease_names.size(); ++index) {
    labeled("central_lease_signals_total", "signal", lease_names[index],
            op.lease_signals[index]);
  }
  for (std::size_t index = 0; index < audit_names.size(); ++index) {
    labeled("central_audit_signals_total", "signal", audit_names[index],
            op.audit_signals[index]);
  }
  for (std::size_t index = 0; index < recovery_names.size(); ++index) {
    labeled("central_recovery_signals_total", "signal",
            recovery_names[index], op.recovery_signals[index]);
  }
  for (std::size_t index = 0; index < drop_names.size(); ++index) {
    labeled("central_observability_drops_total", "reason", drop_names[index],
            op.observability_drops[index]);
  }
  for (std::size_t outcome = 0U; outcome < outcome_count; ++outcome) {
    for (std::size_t source = 0U; source < outcome_source_count; ++source) {
      const auto index = outcome * outcome_source_count + source;
      labeled2(
          "central_order_outcomes_total", "outcome",
          hyperliquid::to_string(
              static_cast<hyperliquid::CanonicalOrderOutcome>(outcome)),
          "source",
          hyperliquid::to_string(
              static_cast<hyperliquid::OutcomeSource>(source)),
          op.order_outcomes[index]);
    }
  }
  for (std::size_t index = 0U; index < outcome_reason_count; ++index) {
    labeled("central_order_failures_total", "reason",
            hyperliquid::to_string(
                static_cast<hyperliquid::OutcomeReason>(index)),
            op.order_failures[index]);
  }
  for (std::size_t boundary = 0U; boundary < transaction_boundary_count;
       ++boundary) {
    for (std::size_t error = 0U; error < store_error_count; ++error) {
      const auto index = boundary * store_error_count + error;
      labeled2("central_store_errors_total", "boundary",
               transaction_boundary_names[boundary], "code",
               store_error_names[error], op.store_errors[index]);
    }
  }
  for (std::size_t index = 0U; index < lease_error_count; ++index) {
    labeled("central_lease_errors_total", "code", lease_error_names[index],
            op.lease_errors[index]);
  }
  for (std::size_t index = 0U; index < audit_event_count; ++index) {
    labeled("central_audit_events_total", "event", audit_event_names[index],
            op.audit_events[index]);
  }
  for (std::size_t index = 0U; index < audit_failure_count; ++index) {
    labeled("central_audit_failures_total", "code",
            audit_failure_names[index], op.audit_failures[index]);
  }
  for (std::size_t index = 0U; index < lifecycle_state_count; ++index) {
    labeled("central_lifecycle_transitions_total", "state",
            central::to_string(static_cast<LifecycleState>(index)),
            op.lifecycle_transitions[index]);
  }
  for (std::size_t index = 0U; index < readiness_reason_count; ++index) {
    labeled("central_readiness_reasons_total", "reason",
            central::to_string(static_cast<ReadinessReason>(index)),
            op.readiness_reasons[index]);
  }
  for (std::size_t index = 0U; index < reconciliation_error_count; ++index) {
    labeled("central_reconciliation_errors_total", "code",
            reconciliation_error_names[index],
            op.reconciliation_errors[index]);
  }
  const auto histogram =
      [&output](std::string_view name, const FixedLatencySnapshot& value) {
        std::uint64_t cumulative = 0U;
        for (std::size_t index = 0; index < value.buckets.size(); ++index) {
          cumulative =
              metrics_detail::saturating_add(cumulative,
                                             value.buckets[index]);
          output += name;
          output += "_bucket{le_nanoseconds=\"";
          output +=
              std::to_string(operational_latency_bucket_nanoseconds[index]);
          output += "\"} ";
          output += std::to_string(cumulative);
          output.push_back('\n');
        }
        output += name;
        output += "_bucket{le_nanoseconds=\"+Inf\"} ";
        output += std::to_string(value.samples);
        output.push_back('\n');
        output += name;
        output += "_count ";
        output += std::to_string(value.samples);
        output.push_back('\n');
        output += name;
        output += "_sum_nanoseconds ";
        output += std::to_string(value.total_nanoseconds);
        output.push_back('\n');
      };
  histogram("central_end_to_end_latency", op.end_to_end_latency);
  histogram("central_upstream_latency", op.upstream_latency);
  histogram("central_lease_renew_latency", op.lease_renew_latency);
  histogram("central_sqlite_transaction_latency",
            op.sqlite_transaction_latency);
  return output;
}

// Process-local instrumentation intended to be owned by an integration layer.
// Counter and fixed-cardinality updates do not allocate, lock, log, retain
// identifiers, or perform I/O. Lifecycle publication uses one bounded lock so
// prerequisite gauges and readiness are observed as one coherent generation.
class Metrics {
 public:
  using Snapshot = MetricsSnapshot;
  static constexpr std::size_t max_account_label_slots = 8U;
  static constexpr std::size_t max_principal_label_slots = 64U;
  static constexpr std::size_t max_identifier_bytes = 128U;

  Metrics() noexcept = default;
  Metrics(const Metrics&) = delete;
  Metrics& operator=(const Metrics&) = delete;

  void record_ingress_message(std::uint64_t count = 1) noexcept { add(ingress_messages_, count); }
  void ingress_message(std::uint64_t count = 1) noexcept { record_ingress_message(count); }
  void record_auth_failure(std::uint64_t count = 1) noexcept { add(auth_failures_, count); }
  void auth_failure(std::uint64_t count = 1) noexcept { record_auth_failure(count); }
  void record_rate_limit(std::uint64_t count = 1) noexcept { add(rate_limits_, count); }
  void rate_limit(std::uint64_t count = 1) noexcept { record_rate_limit(count); }
  void record_backpressure_rejection(std::uint64_t count = 1) noexcept { add(backpressure_rejections_, count); }
  void backpressure_rejection(std::uint64_t count = 1) noexcept { record_backpressure_rejection(count); }
  void record_duplicate_request(std::uint64_t count = 1) noexcept { add(duplicate_requests_, count); }
  void duplicate_request(std::uint64_t count = 1) noexcept { record_duplicate_request(count); }
  void record_malformed_request(std::uint64_t count = 1) noexcept { add(malformed_requests_, count); }
  void malformed_request(std::uint64_t count = 1) noexcept { record_malformed_request(count); }
  void record_upstream_request() noexcept { add(upstream_requests_, 1U); }
  void record_upstream_request(std::chrono::nanoseconds latency) noexcept {
    record_upstream_request();
    record_upstream_latency(latency);
  }
  template <typename Rep, typename Period>
  void record_upstream_request(std::chrono::duration<Rep, Period> latency) noexcept {
    record_upstream_request(std::chrono::duration_cast<std::chrono::nanoseconds>(latency));
  }
  void upstream_request() noexcept { record_upstream_request(); }
  template <typename Rep, typename Period>
  void upstream_request(std::chrono::duration<Rep, Period> latency) noexcept { record_upstream_request(latency); }
  void record_upstream_error(std::uint64_t count = 1) noexcept { add(upstream_errors_, count); }
  void upstream_error(std::uint64_t count = 1) noexcept { record_upstream_error(count); }
  void record_upstream_latency(std::chrono::nanoseconds latency) noexcept {
    upstream_latency_.observe(latency);
    upstream_fixed_latency_.observe(latency);
  }
  template <typename Rep, typename Period>
  void record_upstream_latency(std::chrono::duration<Rep, Period> latency) noexcept {
    record_upstream_latency(std::chrono::duration_cast<std::chrono::nanoseconds>(latency));
  }
  void client_connected(std::uint64_t count = 1) noexcept { add(active_clients_, count); }
  void client_disconnected(std::uint64_t count = 1) noexcept { subtract_floor(active_clients_, count); }
  void record_active_client_connected(std::uint64_t count = 1) noexcept { client_connected(count); }
  void record_active_client_disconnected(std::uint64_t count = 1) noexcept { client_disconnected(count); }
  void record_queue_overflow(std::uint64_t count = 1) noexcept { add(queue_overflows_, count); }
  void queue_overflow(std::uint64_t count = 1) noexcept { record_queue_overflow(count); }
  void set_queue_depth(std::uint64_t depth) noexcept { queue_depth_.store(depth, std::memory_order_relaxed); }
  void record_queue_depth(std::uint64_t depth) noexcept { set_queue_depth(depth); }
  [[nodiscard]] std::uint64_t queue_depth() const noexcept { return load(queue_depth_); }
  void record_reconnect_attempt(std::uint64_t count = 1) noexcept { add(reconnect_attempts_, count); }
  void reconnect_attempt(std::uint64_t count = 1) noexcept { record_reconnect_attempt(count); }
  void record_reconnect_attempts(std::uint64_t count = 1) noexcept { record_reconnect_attempt(count); }
  [[nodiscard]] std::uint64_t reconnect_attempts() const noexcept { return load(reconnect_attempts_); }
  void record_accepted_request(std::uint64_t count = 1) noexcept { add(accepted_requests_, count); }
  void accepted_request(std::uint64_t count = 1) noexcept { record_accepted_request(count); }
  void record_accepted_action(std::uint64_t count = 1) noexcept { record_accepted_request(count); }
  [[nodiscard]] std::uint64_t accepted_requests() const noexcept { return load(accepted_requests_); }
  void record_rejected_request(std::uint64_t count = 1) noexcept { add(rejected_requests_, count); }
  void rejected_request(std::uint64_t count = 1) noexcept { record_rejected_request(count); }
  void record_rejected_action(std::uint64_t count = 1) noexcept { record_rejected_request(count); }
  [[nodiscard]] std::uint64_t rejected_requests() const noexcept { return load(rejected_requests_); }
  void record_timeout(std::uint64_t count = 1) noexcept { add(timeout_count_, count); }
  void record_timeout_count(std::uint64_t count = 1) noexcept { record_timeout(count); }
  void timeout(std::uint64_t count = 1) noexcept { record_timeout(count); }
  [[nodiscard]] std::uint64_t timeout_count() const noexcept { return load(timeout_count_); }
  void set_reconciliation_age_seconds(std::uint64_t age) noexcept { reconciliation_age_seconds_.store(age, std::memory_order_relaxed); }
  void record_reconciliation_age_seconds(std::uint64_t age) noexcept { set_reconciliation_age_seconds(age); }
  [[nodiscard]] std::uint64_t reconciliation_age_seconds() const noexcept { return load(reconciliation_age_seconds_); }
  void request_started(std::uint64_t count = 1) noexcept { add(pending_requests_, count); }
  void increment_pending_requests(std::uint64_t count = 1) noexcept { request_started(count); }
  void request_completed(std::uint64_t count = 1) noexcept { subtract_floor(pending_requests_, count); }
  void decrement_pending_requests(std::uint64_t count = 1) noexcept { request_completed(count); }
  [[nodiscard]] std::uint64_t pending_requests() const noexcept { return load(pending_requests_); }

  void record_risk_decision(hyperliquid::risk::RiskDecision decision,
                            std::uint64_t count = 1U) noexcept {
    add_index(risk_decisions_, decision, count);
  }
  void record_risk_rejection(hyperliquid::risk::RiskCode code,
                             std::uint64_t count = 1U) noexcept {
    add_index(risk_rejections_, code, count);
    if (code == hyperliquid::risk::RiskCode::arithmetic_overflow ||
        code == hyperliquid::risk::RiskCode::audit_unavailable ||
        code == hyperliquid::risk::RiskCode::internal_failure) {
      std::lock_guard lock(lifecycle_mutex_);
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  void set_risk_disposition(hyperliquid::RiskDisposition disposition,
                            std::uint64_t value) noexcept {
    store_index(risk_dispositions_, disposition, value);
  }
  void set_policy_epoch(std::uint64_t epoch) noexcept { policy_epoch_.store(epoch, std::memory_order_relaxed); }
  void set_kill_switch_engaged(bool engaged) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    kill_switch_engaged_.store(engaged ? 1U : 0U, std::memory_order_relaxed);
    if (engaged) ready_.store(0U, std::memory_order_relaxed);
  }

  void record_order_outcome(hyperliquid::CanonicalOrderOutcome outcome,
                            hyperliquid::OutcomeSource source,
                            std::uint64_t count = 1U) noexcept {
    const auto index = static_cast<std::size_t>(outcome) * outcome_source_count +
                       static_cast<std::size_t>(source);
    if (index < order_outcomes_.size()) add(order_outcomes_[index], count);
    if (outcome == hyperliquid::CanonicalOrderOutcome::indeterminate) {
      std::lock_guard lock(lifecycle_mutex_);
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  void record_order_failure(hyperliquid::OutcomeReason reason,
                            std::uint64_t count = 1U) noexcept { add_index(order_failures_, reason, count); }
  void record_gateway_signal(GatewaySignal signal,
                             std::uint64_t count = 1U) noexcept { add_index(gateway_signals_, signal, count); }

  void set_durable_request_state(hyperliquid::DurableRequestStatus state,
                                 std::uint64_t value) noexcept { store_index(durable_request_states_, state, value); }
  void set_durable_order_state(hyperliquid::DurableClientOrderStatus state,
                               std::uint64_t value) noexcept { store_index(durable_order_states_, state, value); }
  void record_store_error(hyperliquid::TransactionBoundary boundary,
                          hyperliquid::StoreErrorCode error,
                          std::uint64_t count = 1U) noexcept {
    const auto index = static_cast<std::size_t>(boundary) * store_error_count +
                       static_cast<std::size_t>(error);
    if (index < store_errors_.size()) add(store_errors_[index], count);
    std::lock_guard lock(lifecycle_mutex_);
    ready_.store(0U, std::memory_order_relaxed);
  }
  void set_durable_tombstones(std::uint64_t value) noexcept { durable_tombstones_.store(value, std::memory_order_relaxed); }
  void set_unresolved_recovery_records(std::uint64_t value) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    unresolved_recovery_records_.store(value, std::memory_order_relaxed);
    if (value != 0U) ready_.store(0U, std::memory_order_relaxed);
  }
  void set_store_healthy(bool healthy) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    store_healthy_.store(healthy ? 1U : 0U, std::memory_order_relaxed);
    if (!healthy) ready_.store(0U, std::memory_order_relaxed);
  }

  void record_lease_signal(LeaseSignal signal, std::uint64_t count = 1U) noexcept { add_index(lease_signals_, signal, count); }
  void record_lease_error(hyperliquid::runtime::LeaseError error,
                          std::uint64_t count = 1U) noexcept { add_index(lease_errors_, error, count); }
  void set_lease_held(bool held) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    lease_held_.store(held ? 1U : 0U, std::memory_order_relaxed);
    if (!held) ready_.store(0U, std::memory_order_relaxed);
  }
  void set_lease_seconds_remaining(std::uint64_t value) noexcept { lease_seconds_remaining_.store(value, std::memory_order_relaxed); }
  void set_fence(central::FenceToken token) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    fence_epoch_.store(token.fence_epoch, std::memory_order_relaxed);
    fence_counter_.store(token.fence_counter, std::memory_order_relaxed);
    if (lifecycle_publication_seen_ && token != lifecycle_fence_token_) {
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  void record_lease_renew_latency(std::chrono::nanoseconds value) noexcept { lease_renew_latency_.observe(value); }

  void record_audit_event(hyperliquid::runtime::AuditEventType type,
                          std::uint64_t count = 1U) noexcept { add_index(audit_events_, type, count); }
  void record_audit_failure(hyperliquid::runtime::AuditFailureCode code,
                            std::uint64_t count = 1U) noexcept {
    add_index(audit_failures_, code, count);
    std::lock_guard lock(lifecycle_mutex_);
    ready_.store(0U, std::memory_order_relaxed);
  }
  void record_audit_signal(AuditSignal signal,
                           std::uint64_t count = 1U) noexcept {
    add_index(audit_signals_, signal, count);
    if (signal != AuditSignal::committed) {
      std::lock_guard lock(lifecycle_mutex_);
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  void set_audit_healthy(bool healthy) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    audit_healthy_.store(healthy ? 1U : 0U, std::memory_order_relaxed);
    if (!healthy) ready_.store(0U, std::memory_order_relaxed);
  }

  void set_lifecycle_state(LifecycleState state) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    set_lifecycle_state_unlocked(state);
  }
  void record_lifecycle_transition(LifecycleState state,
                                   std::uint64_t count = 1U) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    set_lifecycle_state_unlocked(state);
    add_index(lifecycle_transitions_, state, count);
  }
  // Compatibility callers may only fail readiness closed. Promotion is
  // reserved for an accepted authoritative lifecycle publication.
  void set_ready(bool ready) noexcept {
    if (ready) return;
    std::lock_guard lock(lifecycle_mutex_);
    ready_.store(0U, std::memory_order_relaxed);
  }
  void set_lifecycle_snapshot(const LifecycleSnapshot& snapshot) noexcept {
    std::lock_guard lock(lifecycle_mutex_);
    const auto& guards = snapshot.guards;
    if (guards.lifecycle_generation == 0U ||
        snapshot.publication_sequence == 0U) {
      return;
    }
    if (lifecycle_publication_seen_) {
      if (guards.lifecycle_generation < lifecycle_generation_) return;
      if (guards.lifecycle_generation == lifecycle_generation_ &&
          (snapshot.publication_sequence <= lifecycle_publication_sequence_ ||
           guards.transport_generation < lifecycle_transport_generation_ ||
           guards.snapshot_generation < lifecycle_snapshot_generation_ ||
           fence_precedes(guards.fence_token, lifecycle_fence_token_))) {
        return;
      }
    }

    lifecycle_publication_seen_ = true;
    lifecycle_generation_ = guards.lifecycle_generation;
    lifecycle_publication_sequence_ = snapshot.publication_sequence;
    lifecycle_transport_generation_ = guards.transport_generation;
    lifecycle_snapshot_generation_ = guards.snapshot_generation;
    lifecycle_fence_token_ = guards.fence_token;

    // These gauges and the readiness bit are one lifecycle publication. Store
    // every prerequisite first, then publish readiness last while the same lock
    // excludes fail-closed updates and scrape snapshots.
    lifecycle_state_.store(static_cast<std::uint64_t>(snapshot.state),
                           std::memory_order_relaxed);
    active_clients_.store(snapshot.active_clients, std::memory_order_relaxed);
    pending_requests_.store(snapshot.pending_requests,
                            std::memory_order_relaxed);
    store_healthy_.store(guards.store_healthy ? 1U : 0U,
                         std::memory_order_relaxed);
    audit_healthy_.store(guards.audit_healthy ? 1U : 0U,
                         std::memory_order_relaxed);
    lease_held_.store(guards.writer_lease_held ? 1U : 0U,
                      std::memory_order_relaxed);
    fence_epoch_.store(guards.fence_token.fence_epoch,
                       std::memory_order_relaxed);
    fence_counter_.store(guards.fence_token.fence_counter,
                         std::memory_order_relaxed);
    kill_switch_engaged_.store(guards.kill_switch_disengaged ? 0U : 1U,
                               std::memory_order_relaxed);

    const bool guards_valid =
        guards.configuration_valid && guards.signer_valid &&
        guards.authentication_valid && guards.secret_valid &&
        guards.store_healthy && guards.audit_healthy &&
        guards.writer_lock_held && guards.writer_lease_held &&
        guards.fence_current && nonzero(guards.fence_token) &&
        guards.private_egress_enabled && guards.upstream_info_healthy &&
        guards.upstream_submission_healthy &&
        guards.recovery_scan_complete && guards.recovery_work_owned &&
        guards.no_unresolved_accepted_or_indeterminate &&
        guards.initial_checkpoint_committed && guards.reconciliation_fresh &&
        guards.projection_within_lag && guards.risk_valid &&
        guards.kill_switch_disengaged && guards.transport_generation != 0U &&
        guards.snapshot_generation != 0U;
    ready_.store(snapshot.ready && snapshot.state == LifecycleState::serving &&
                         snapshot.reasons.empty() && guards_valid
                     ? 1U
                     : 0U,
                 std::memory_order_relaxed);
    for (const auto reason : snapshot.reasons) {
      add_index(readiness_reasons_, reason, 1U);
    }
  }
  void record_readiness_reason(ReadinessReason reason,
                               std::uint64_t count = 1U) noexcept {
    add_index(readiness_reasons_, reason, count);
    std::lock_guard lock(lifecycle_mutex_);
    ready_.store(0U, std::memory_order_relaxed);
  }
  void record_recovery_signal(RecoverySignal signal,
                              std::uint64_t count = 1U) noexcept {
    add_index(recovery_signals_, signal, count);
    if (signal == RecoverySignal::unresolved ||
        signal == RecoverySignal::failed) {
      std::lock_guard lock(lifecycle_mutex_);
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  void record_reconciliation_error(hyperliquid::ReconciliationErrorCode code,
                                   std::uint64_t count = 1U) noexcept {
    add_index(reconciliation_errors_, code, count);
    std::lock_guard lock(lifecycle_mutex_);
    ready_.store(0U, std::memory_order_relaxed);
  }
  void set_recovery_queue_depth(std::uint64_t value) noexcept { recovery_queue_depth_.store(value, std::memory_order_relaxed); }

  void record_observability_drop(ObservabilityDropReason reason,
                                 std::uint64_t count = 1U) noexcept { add_index(observability_drops_, reason, count); }
  void record_structured_event(std::uint64_t count = 1U) noexcept { add(structured_events_emitted_, count); }
  void record_end_to_end_latency(std::chrono::nanoseconds value) noexcept { end_to_end_latency_.observe(value); }
  void record_sqlite_transaction_latency(std::chrono::nanoseconds value) noexcept { sqlite_transaction_latency_.observe(value); }

  // Identifiers are hashed into fixed slots and never retained or exported.
  // Values over the owning 128-byte contract are aggregated directly into the
  // overflow counter without scanning the unbounded suffix.
  [[nodiscard]] bool observe_account_label(std::string_view value) noexcept {
    return observe_bounded_label(value, account_label_hashes_, account_label_overflow_);
  }
  [[nodiscard]] bool observe_principal_label(std::string_view value) noexcept {
    return observe_bounded_label(value, principal_label_hashes_, principal_label_overflow_);
  }

  [[nodiscard]] Snapshot snapshot() const noexcept {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    Snapshot result{
        load(ingress_messages_), load(auth_failures_), load(rate_limits_),
        load(upstream_requests_), load(upstream_errors_), load(active_clients_),
        load(queue_overflows_), upstream_latency_.snapshot(),
        load(backpressure_rejections_), load(duplicate_requests_),
        load(malformed_requests_), load(pending_requests_), load(queue_depth_),
        load(reconnect_attempts_), load(accepted_requests_),
        load(rejected_requests_), load(timeout_count_),
        load(reconciliation_age_seconds_)};
    auto& op = result.operational;
    load_array(risk_decisions_, op.risk_decisions);
    load_array(risk_rejections_, op.risk_rejections);
    load_array(risk_dispositions_, op.risk_dispositions);
    op.policy_epoch = load(policy_epoch_);
    op.kill_switch_engaged = load(kill_switch_engaged_);
    load_array(order_outcomes_, op.order_outcomes);
    load_array(order_failures_, op.order_failures);
    load_array(gateway_signals_, op.gateway_signals);
    load_array(durable_request_states_, op.durable_request_states);
    load_array(durable_order_states_, op.durable_order_states);
    load_array(store_errors_, op.store_errors);
    op.durable_tombstones = load(durable_tombstones_);
    op.unresolved_recovery_records = load(unresolved_recovery_records_);
    op.store_healthy = load(store_healthy_);
    load_array(lease_signals_, op.lease_signals);
    load_array(lease_errors_, op.lease_errors);
    op.lease_held = load(lease_held_);
    op.lease_seconds_remaining = load(lease_seconds_remaining_);
    op.fence_epoch = load(fence_epoch_);
    op.fence_counter = load(fence_counter_);
    load_array(audit_events_, op.audit_events);
    load_array(audit_failures_, op.audit_failures);
    load_array(audit_signals_, op.audit_signals);
    op.audit_healthy = load(audit_healthy_);
    load_array(lifecycle_transitions_, op.lifecycle_transitions);
    load_array(readiness_reasons_, op.readiness_reasons);
    load_array(recovery_signals_, op.recovery_signals);
    load_array(reconciliation_errors_, op.reconciliation_errors);
    op.lifecycle_state = load(lifecycle_state_);
    op.ready = load(ready_);
    op.recovery_queue_depth = load(recovery_queue_depth_);
    load_array(observability_drops_, op.observability_drops);
    op.structured_events_emitted = load(structured_events_emitted_);
    op.account_label_slots_used = occupied(account_label_hashes_);
    op.principal_label_slots_used = occupied(principal_label_hashes_);
    op.account_label_overflow = load(account_label_overflow_);
    op.principal_label_overflow = load(principal_label_overflow_);
    op.end_to_end_latency = end_to_end_latency_.snapshot();
    op.upstream_latency = upstream_fixed_latency_.snapshot();
    op.lease_renew_latency = lease_renew_latency_.snapshot();
    op.sqlite_transaction_latency = sqlite_transaction_latency_.snapshot();
    return result;
  }

  [[nodiscard]] Snapshot take_snapshot() const noexcept { return snapshot(); }
  [[nodiscard]] std::string metrics_json() const { return central::metrics_json(snapshot()); }
  [[nodiscard]] static std::string metrics_json(const Snapshot& value) { return central::metrics_json(value); }
  [[nodiscard]] std::string prometheus_text() const {
    return central::metrics_prometheus(snapshot());
  }
  [[nodiscard]] static std::string prometheus_text(const Snapshot& value) {
    return central::metrics_prometheus(value);
  }

  void reset() noexcept {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    reset_atomic(ingress_messages_, auth_failures_, rate_limits_, upstream_requests_,
                 upstream_errors_, active_clients_, queue_overflows_,
                 backpressure_rejections_, duplicate_requests_, malformed_requests_,
                 pending_requests_, queue_depth_, reconnect_attempts_,
                 accepted_requests_, rejected_requests_, timeout_count_,
                 reconciliation_age_seconds_, policy_epoch_, kill_switch_engaged_,
                 durable_tombstones_, unresolved_recovery_records_, store_healthy_,
                 lease_held_, lease_seconds_remaining_, fence_epoch_, fence_counter_,
                 audit_healthy_, lifecycle_state_, ready_, recovery_queue_depth_,
                 structured_events_emitted_, account_label_overflow_,
                 principal_label_overflow_);
    reset_arrays(risk_decisions_, risk_rejections_, risk_dispositions_,
                 order_outcomes_, order_failures_, gateway_signals_,
                 durable_request_states_, durable_order_states_, store_errors_,
                 lease_signals_, lease_errors_, audit_events_, audit_failures_,
                 audit_signals_, lifecycle_transitions_, readiness_reasons_,
                 recovery_signals_, reconciliation_errors_, observability_drops_,
                 account_label_hashes_, principal_label_hashes_);
    upstream_latency_.reset();
    upstream_fixed_latency_.reset();
    end_to_end_latency_.reset();
    lease_renew_latency_.reset();
    sqlite_transaction_latency_.reset();
    lifecycle_publication_seen_ = false;
    lifecycle_generation_ = 0U;
    lifecycle_publication_sequence_ = 0U;
    lifecycle_transport_generation_ = 0U;
    lifecycle_snapshot_generation_ = 0U;
    lifecycle_fence_token_ = {};
  }

  [[nodiscard]] Snapshot snapshot_and_reset() noexcept {
    const auto result = snapshot();
    reset();
    return result;
  }

 private:
  static void add(std::atomic<std::uint64_t>& value,
                  std::uint64_t count) noexcept {
    metrics_detail::saturating_add(value, count);
  }
  [[nodiscard]] static std::uint64_t load(
      const std::atomic<std::uint64_t>& value) noexcept {
    return value.load(std::memory_order_relaxed);
  }
  [[nodiscard]] static bool nonzero(FenceToken token) noexcept {
    return token.fence_epoch != 0U || token.fence_counter != 0U;
  }
  [[nodiscard]] static bool fence_precedes(FenceToken candidate,
                                            FenceToken current) noexcept {
    return candidate.fence_epoch < current.fence_epoch ||
           (candidate.fence_epoch == current.fence_epoch &&
            candidate.fence_counter < current.fence_counter);
  }
  void set_lifecycle_state_unlocked(LifecycleState state) noexcept {
    lifecycle_state_.store(static_cast<std::uint64_t>(state),
                           std::memory_order_relaxed);
    if (state != LifecycleState::serving) {
      ready_.store(0U, std::memory_order_relaxed);
    }
  }
  static void subtract_floor(std::atomic<std::uint64_t>& value,
                             std::uint64_t count) noexcept {
    auto current = load(value);
    while (count != 0U && current != 0U) {
      const auto next = current < count ? 0U : current - count;
      if (value.compare_exchange_weak(current, next, std::memory_order_relaxed,
                                      std::memory_order_relaxed)) {
        return;
      }
    }
  }
  template <std::size_t Size, typename Enum>
  static void add_index(std::array<std::atomic<std::uint64_t>, Size>& values,
                        Enum key, std::uint64_t count) noexcept {
    const auto index = static_cast<std::size_t>(key);
    if (index < Size) add(values[index], count);
  }
  template <std::size_t Size, typename Enum>
  static void store_index(std::array<std::atomic<std::uint64_t>, Size>& values,
                          Enum key, std::uint64_t value) noexcept {
    const auto index = static_cast<std::size_t>(key);
    if (index < Size) values[index].store(value, std::memory_order_relaxed);
  }
  template <std::size_t Size>
  static void load_array(const std::array<std::atomic<std::uint64_t>, Size>& from,
                         std::array<std::uint64_t, Size>& to) noexcept {
    for (std::size_t index = 0; index < Size; ++index) to[index] = load(from[index]);
  }
  template <std::size_t Size>
  [[nodiscard]] static std::uint64_t occupied(
      const std::array<std::atomic<std::uint64_t>, Size>& values) noexcept {
    std::uint64_t result = 0U;
    for (const auto& value : values) result += load(value) != 0U ? 1U : 0U;
    return result;
  }
  template <std::size_t Size>
  static bool observe_bounded_label(
      std::string_view value,
      std::array<std::atomic<std::uint64_t>, Size>& slots,
      std::atomic<std::uint64_t>& overflow) noexcept {
    if (value.empty() || value.size() > max_identifier_bytes) {
      add(overflow, 1U);
      return false;
    }
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : value) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    if (hash == 0U) hash = 1U;
    for (auto& slot : slots) {
      auto current = load(slot);
      if (current == hash) return true;
      if (current == 0U && slot.compare_exchange_strong(
                               current, hash, std::memory_order_relaxed,
                               std::memory_order_relaxed)) return true;
      if (current == hash) return true;
    }
    add(overflow, 1U);
    return false;
  }
  template <typename... Atomics>
  static void reset_atomic(Atomics&... values) noexcept { (values.store(0U, std::memory_order_relaxed), ...); }
  template <typename... Arrays>
  static void reset_arrays(Arrays&... arrays) noexcept {
    const auto reset_one = [](auto& values) noexcept {
      for (auto& value : values) value.store(0U, std::memory_order_relaxed);
    };
    (reset_one(arrays), ...);
  }

  std::atomic<std::uint64_t> ingress_messages_{0}, auth_failures_{0}, rate_limits_{0};
  std::atomic<std::uint64_t> upstream_requests_{0}, upstream_errors_{0}, active_clients_{0};
  std::atomic<std::uint64_t> queue_overflows_{0}, backpressure_rejections_{0};
  std::atomic<std::uint64_t> duplicate_requests_{0}, malformed_requests_{0};
  AtomicLatency upstream_latency_;
  std::atomic<std::uint64_t> pending_requests_{0}, queue_depth_{0}, reconnect_attempts_{0};
  std::atomic<std::uint64_t> accepted_requests_{0}, rejected_requests_{0}, timeout_count_{0};
  std::atomic<std::uint64_t> reconciliation_age_seconds_{0};

  std::array<std::atomic<std::uint64_t>, risk_decision_count> risk_decisions_{};
  std::array<std::atomic<std::uint64_t>, risk_code_count> risk_rejections_{};
  std::array<std::atomic<std::uint64_t>, risk_disposition_count> risk_dispositions_{};
  std::atomic<std::uint64_t> policy_epoch_{0}, kill_switch_engaged_{0};
  std::array<std::atomic<std::uint64_t>, outcome_count * outcome_source_count> order_outcomes_{};
  std::array<std::atomic<std::uint64_t>, outcome_reason_count> order_failures_{};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(GatewaySignal::count)> gateway_signals_{};
  std::array<std::atomic<std::uint64_t>, durable_request_status_count> durable_request_states_{};
  std::array<std::atomic<std::uint64_t>, durable_order_status_count> durable_order_states_{};
  std::array<std::atomic<std::uint64_t>, transaction_boundary_count * store_error_count> store_errors_{};
  std::atomic<std::uint64_t> durable_tombstones_{0}, unresolved_recovery_records_{0}, store_healthy_{0};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(LeaseSignal::count)> lease_signals_{};
  std::array<std::atomic<std::uint64_t>, lease_error_count> lease_errors_{};
  std::atomic<std::uint64_t> lease_held_{0}, lease_seconds_remaining_{0}, fence_epoch_{0}, fence_counter_{0};
  std::array<std::atomic<std::uint64_t>, audit_event_count> audit_events_{};
  std::array<std::atomic<std::uint64_t>, audit_failure_count> audit_failures_{};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(AuditSignal::count)> audit_signals_{};
  std::atomic<std::uint64_t> audit_healthy_{0};
  std::array<std::atomic<std::uint64_t>, lifecycle_state_count> lifecycle_transitions_{};
  std::array<std::atomic<std::uint64_t>, readiness_reason_count> readiness_reasons_{};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(RecoverySignal::count)> recovery_signals_{};
  std::array<std::atomic<std::uint64_t>, reconciliation_error_count> reconciliation_errors_{};
  std::atomic<std::uint64_t> lifecycle_state_{0}, ready_{0}, recovery_queue_depth_{0};
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(ObservabilityDropReason::count)> observability_drops_{};
  std::atomic<std::uint64_t> structured_events_emitted_{0};
  std::array<std::atomic<std::uint64_t>, max_account_label_slots> account_label_hashes_{};
  std::array<std::atomic<std::uint64_t>, max_principal_label_slots> principal_label_hashes_{};
  std::atomic<std::uint64_t> account_label_overflow_{0}, principal_label_overflow_{0};
  AtomicFixedLatency end_to_end_latency_, upstream_fixed_latency_;
  AtomicFixedLatency lease_renew_latency_, sqlite_transaction_latency_;
  mutable std::mutex lifecycle_mutex_;
  bool lifecycle_publication_seen_{false};
  std::uint64_t lifecycle_generation_{0U};
  std::uint64_t lifecycle_publication_sequence_{0U};
  std::uint64_t lifecycle_transport_generation_{0U};
  std::uint64_t lifecycle_snapshot_generation_{0U};
  FenceToken lifecycle_fence_token_{};
};

}  // namespace central
