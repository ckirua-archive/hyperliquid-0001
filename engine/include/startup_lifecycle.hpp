#pragma once

#include "fence_token.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace central {

enum class LifecycleState : std::uint8_t {
  validating_configuration,
  validating_signer,
  opening_store,
  connecting_upstream,
  recovering_requests,
  reconciling_snapshot,
  serving,
  degraded,
  draining,
  stopped,
};

enum class DependencyCondition : std::uint8_t { unknown, healthy, unhealthy };

// Closed, stable, priority-ordered readiness taxonomy. Appenditions require a
// shared-contract change; callers must not surface dependency error strings.
enum class ReadinessReason : std::uint8_t {
  configuration_pending,
  configuration_invalid,
  signer_pending,
  signer_unavailable,
  signer_identity_mismatch,
  authentication_unavailable,
  secret_unavailable,
  durable_store_unavailable,
  audit_unavailable,
  writer_lock_unavailable,
  writer_lease_unavailable,
  writer_lease_lost,
  fence_stale,
  private_egress_unavailable,
  upstream_unavailable,
  recovery_pending,
  recovery_failed,
  recovery_work_unowned,
  recovery_work_unresolved,
  initial_reconciliation_pending,
  initial_reconciliation_failed,
  reconciliation_stale,
  recovery_checkpoint_failed,
  projection_lagged,
  risk_unavailable,
  kill_switch_engaged,
  draining,
  stopped,
  internal_failure,
  count,
};

[[nodiscard]] std::string_view to_string(LifecycleState state) noexcept;
[[nodiscard]] std::string_view to_string(ReadinessReason reason) noexcept;

struct LifecycleGuards {
  bool configuration_valid{};
  bool signer_valid{};
  bool authentication_valid{};
  bool secret_valid{};
  bool store_healthy{};
  bool audit_healthy{};
  bool writer_lock_held{};
  bool writer_lease_held{};
  bool fence_current{};
  bool private_egress_enabled{};
  bool upstream_info_healthy{};
  bool upstream_submission_healthy{};
  bool recovery_scan_complete{};
  bool recovery_work_owned{};
  bool no_unresolved_accepted_or_indeterminate{};
  bool initial_checkpoint_committed{};
  bool reconciliation_fresh{};
  bool projection_within_lag{};
  bool risk_valid{};
  bool kill_switch_disengaged{};
  std::uint64_t lifecycle_generation{};
  FenceToken fence_token{};
  std::uint64_t transport_generation{};
  std::uint64_t snapshot_generation{};

  friend bool operator==(const LifecycleGuards&, const LifecycleGuards&) = default;
};

struct LifecycleSnapshot {
  LifecycleState state{LifecycleState::validating_configuration};
  bool ready{};
  bool live{true};
  std::vector<ReadinessReason> reasons;
  LifecycleGuards guards;
  std::uint64_t active_clients{};
  std::uint64_t pending_requests{};
  std::uint64_t publication_sequence{};
  std::optional<std::chrono::steady_clock::time_point> drain_deadline;
  bool drain_deadline_expired{};
};

class LifecycleWriteGate;

struct LifecycleWritePermit final {
  std::string account;
  std::uint64_t lifecycle_generation{};
  FenceToken fence_token{};
  std::uint64_t transport_generation{};
  std::uint64_t snapshot_generation{};

 private:
  friend class LifecycleWriteGate;
  LifecycleWritePermit(std::string account_value,
                       std::uint64_t lifecycle_generation_value,
                       FenceToken fence_token_value,
                       std::uint64_t transport_generation_value,
                       std::uint64_t snapshot_generation_value,
                       std::uint64_t revocation_generation_value);

  std::uint64_t revocation_generation_{};
};

class LifecycleWriteGate final {
 public:
  LifecycleWriteGate(const LifecycleWriteGate&) = delete;
  LifecycleWriteGate& operator=(const LifecycleWriteGate&) = delete;

  [[nodiscard]] std::expected<LifecycleWritePermit, ReadinessReason>
  try_acquire() const;
  [[nodiscard]] bool validate(const LifecycleWritePermit& permit) const noexcept;
  void revoke(ReadinessReason reason) noexcept;
  [[nodiscard]] bool is_open() const noexcept;

 private:
  friend class StartupCoordinator;
  struct State;
  explicit LifecycleWriteGate(std::shared_ptr<State> state);
  void open(std::string_view account, const LifecycleGuards& guards);

  std::shared_ptr<State> state_;
};

struct DependencyEvent {
  enum class Kind : std::uint8_t {
    configuration_validated,
    configuration_failed,
    signer_validated,
    signer_failed,
    authentication_validated,
    authentication_failed,
    secret_validated,
    secret_failed,
    store_opened,
    store_failed,
    audit_validated,
    audit_failed,
    writer_lock_acquired,
    writer_lock_lost,
    writer_lease_acquired,
    writer_lease_lost,
    private_egress_enabled,
    private_egress_lost,
    upstream_connected,
    upstream_disconnected,
    recovery_scan_completed,
    recovery_failed,
    recovery_work_resolved,
    recovery_work_unowned,
    recovery_work_unresolved,
    snapshot_committed,
    snapshot_failed,
    snapshot_expired,
    projection_current,
    projection_lagged,
    risk_validated,
    risk_failed,
    kill_switch_disengaged,
    kill_switch_engaged,
    drain_requested,
    drain_deadline,
    inflight_changed,
    drain_work_classified,
    drain_store_flushed,
    drain_upstream_closed,
    drain_writer_released,
    coordinator_failed,
  } kind;

  std::uint64_t lifecycle_generation{};
  std::uint64_t dependency_generation{};
  std::optional<FenceToken> fence_token;
  std::optional<std::uint64_t> transport_generation;
  std::optional<std::uint64_t> snapshot_generation;
  std::optional<ReadinessReason> reason;
  std::uint64_t active_clients{};
  std::uint64_t pending_requests{};
};

enum class EventDisposition : std::uint8_t {
  applied,
  ignored_stale,
  ignored_terminal,
  illegal_transition,
};

enum class RetryTarget : std::uint8_t {
  store_or_lease,
  upstream,
  recovery_or_snapshot,
  snapshot_refresh,
};

using ScheduledTaskId = std::uint64_t;

class LifecycleClock {
 public:
  virtual ~LifecycleClock() = default;
  [[nodiscard]] virtual std::chrono::steady_clock::time_point now() const
      noexcept = 0;
};

class RetryScheduler {
 public:
  virtual ~RetryScheduler() = default;
  virtual ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point when,
      std::function<void()> callback) = 0;
  virtual void cancel(ScheduledTaskId id) noexcept = 0;
};

class JitterSource {
 public:
  virtual ~JitterSource() = default;
  // Returns a value in [-1, 1]. Values outside the interval are rejected.
  [[nodiscard]] virtual double next() = 0;
};

struct RetryPolicy {
  std::chrono::milliseconds initial{250};
  std::chrono::milliseconds maximum{10'000};
  std::uint32_t multiplier{2};
  double symmetric_jitter{0.20};
};

struct LifecycleTiming {
  // Retry, stability, refresh, and drain timers are capped at 24 hours;
  // freshness is capped at 48 hours so it may remain later than refresh.
  // These limits keep multiplication/rounding inside int64_t. Deadline
  // addition is checked separately against steady_clock::time_point::max().
  static constexpr std::chrono::milliseconds max_retry_delay{86'400'000};
  static constexpr std::chrono::milliseconds max_stability_reset{86'400'000};
  static constexpr std::chrono::milliseconds max_snapshot_refresh{86'400'000};
  static constexpr std::chrono::milliseconds max_snapshot_freshness{
      172'800'000};
  static constexpr std::chrono::milliseconds max_drain_grace{86'400'000};

  RetryPolicy store_or_lease{};
  RetryPolicy upstream{};
  RetryPolicy recovery_or_snapshot{std::chrono::milliseconds{1'000},
                                   std::chrono::milliseconds{30'000}, 2,
                                   0.20};
  std::chrono::milliseconds stability_reset{30'000};
  std::chrono::milliseconds snapshot_refresh{15'000};
  std::chrono::milliseconds snapshot_freshness{30'000};
  std::chrono::milliseconds drain_grace{25'000};
};

struct RetryStatus {
  std::uint32_t attempt{};
  bool timer_scheduled{};
  bool attempt_in_flight{};
};

using RetryObserver = std::function<void(
    RetryTarget, std::uint64_t lifecycle_generation,
    std::uint64_t dependency_generation)>;
using PublicationObserver =
    std::function<void(std::shared_ptr<const LifecycleSnapshot>)>;

class StartupCoordinator final {
 public:
  StartupCoordinator(std::string account, std::uint64_t lifecycle_generation,
                     LifecycleClock& clock, RetryScheduler& scheduler,
                     JitterSource& jitter, LifecycleTiming timing = {},
                     RetryObserver retry_observer = {});
  ~StartupCoordinator();

  StartupCoordinator(const StartupCoordinator&) = delete;
  StartupCoordinator& operator=(const StartupCoordinator&) = delete;

  void start();
  [[nodiscard]] EventDisposition on_event(const DependencyEvent& event);
  void begin_drain(std::chrono::steady_clock::time_point deadline);
  void set_publication_observer(PublicationObserver observer);

  [[nodiscard]] LifecycleSnapshot snapshot() const;
  [[nodiscard]] std::shared_ptr<const LifecycleSnapshot> immutable_snapshot()
      const;
  [[nodiscard]] LifecycleWriteGate& write_gate() noexcept;
  [[nodiscard]] RetryStatus retry_status(RetryTarget target) const;

 private:
  struct Impl;
  static std::unique_ptr<LifecycleWriteGate> make_write_gate();
  static void open_write_gate(LifecycleWriteGate& gate,
                              std::string_view account,
                              const LifecycleGuards& guards);
  std::unique_ptr<Impl> impl_;
};

}  // namespace central
