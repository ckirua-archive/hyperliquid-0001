#include "startup_lifecycle.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace central {
namespace {

constexpr std::size_t reason_count =
    static_cast<std::size_t>(ReadinessReason::count);
constexpr std::size_t retry_target_count = 4U;

constexpr std::size_t index(ReadinessReason reason) noexcept {
  return static_cast<std::size_t>(reason);
}

constexpr std::size_t index(RetryTarget target) noexcept {
  return static_cast<std::size_t>(target);
}

bool valid_policy(const RetryPolicy& policy) noexcept {
  return policy.initial.count() > 0 &&
         policy.initial <= LifecycleTiming::max_retry_delay &&
         policy.maximum >= policy.initial &&
         policy.maximum <= LifecycleTiming::max_retry_delay &&
         policy.multiplier >= 1U && std::isfinite(policy.symmetric_jitter) &&
         policy.symmetric_jitter >= 0.0 && policy.symmetric_jitter <= 0.20;
}

bool valid_timing(const LifecycleTiming& timing) noexcept {
  return valid_policy(timing.store_or_lease) && valid_policy(timing.upstream) &&
         valid_policy(timing.recovery_or_snapshot) &&
         timing.stability_reset.count() > 0 &&
         timing.stability_reset <= LifecycleTiming::max_stability_reset &&
         timing.snapshot_refresh.count() > 0 &&
         timing.snapshot_refresh <= LifecycleTiming::max_snapshot_refresh &&
         timing.snapshot_freshness > timing.snapshot_refresh &&
         timing.snapshot_freshness <= LifecycleTiming::max_snapshot_freshness &&
         timing.drain_grace.count() > 0 &&
         timing.drain_grace <= LifecycleTiming::max_drain_grace;
}

bool nonzero(FenceToken token) noexcept {
  return token.fence_epoch != 0U || token.fence_counter != 0U;
}

bool strictly_newer(FenceToken candidate, FenceToken current) noexcept {
  return candidate.fence_epoch > current.fence_epoch ||
         (candidate.fence_epoch == current.fence_epoch &&
          candidate.fence_counter > current.fence_counter);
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
         guards.transport_generation != 0U &&
         guards.snapshot_generation != 0U;
}

RetryTarget retry_target_for(DependencyEvent::Kind kind) noexcept {
  using Kind = DependencyEvent::Kind;
  switch (kind) {
    case Kind::store_failed:
    case Kind::audit_failed:
    case Kind::writer_lock_lost:
    case Kind::writer_lease_lost:
    case Kind::private_egress_lost:
      return RetryTarget::store_or_lease;
    case Kind::upstream_disconnected:
      return RetryTarget::upstream;
    case Kind::snapshot_failed:
    case Kind::snapshot_expired:
      return RetryTarget::snapshot_refresh;
    default:
      return RetryTarget::recovery_or_snapshot;
  }
}

}  // namespace

std::string_view to_string(LifecycleState state) noexcept {
  using enum LifecycleState;
  switch (state) {
    case validating_configuration: return "validating_configuration";
    case validating_signer: return "validating_signer";
    case opening_store: return "opening_store";
    case connecting_upstream: return "connecting_upstream";
    case recovering_requests: return "recovering_requests";
    case reconciling_snapshot: return "reconciling_snapshot";
    case serving: return "serving";
    case degraded: return "degraded";
    case draining: return "draining";
    case stopped: return "stopped";
  }
  return "stopped";
}

std::string_view to_string(ReadinessReason reason) noexcept {
  using enum ReadinessReason;
  switch (reason) {
    case configuration_pending: return "configuration_pending";
    case configuration_invalid: return "configuration_invalid";
    case signer_pending: return "signer_pending";
    case signer_unavailable: return "signer_unavailable";
    case signer_identity_mismatch: return "signer_identity_mismatch";
    case authentication_unavailable: return "authentication_unavailable";
    case secret_unavailable: return "secret_unavailable";
    case durable_store_unavailable: return "durable_store_unavailable";
    case audit_unavailable: return "audit_unavailable";
    case writer_lock_unavailable: return "writer_lock_unavailable";
    case writer_lease_unavailable: return "writer_lease_unavailable";
    case writer_lease_lost: return "writer_lease_lost";
    case fence_stale: return "fence_stale";
    case private_egress_unavailable: return "private_egress_unavailable";
    case upstream_unavailable: return "upstream_unavailable";
    case recovery_pending: return "recovery_pending";
    case recovery_failed: return "recovery_failed";
    case recovery_work_unowned: return "recovery_work_unowned";
    case recovery_work_unresolved: return "recovery_work_unresolved";
    case initial_reconciliation_pending:
      return "initial_reconciliation_pending";
    case initial_reconciliation_failed:
      return "initial_reconciliation_failed";
    case reconciliation_stale: return "reconciliation_stale";
    case recovery_checkpoint_failed: return "recovery_checkpoint_failed";
    case projection_lagged: return "projection_lagged";
    case risk_unavailable: return "risk_unavailable";
    case kill_switch_engaged: return "kill_switch_engaged";
    case draining: return "draining";
    case stopped: return "stopped";
    case internal_failure: return "internal_failure";
    case count: break;
  }
  return "internal_failure";
}

LifecycleWritePermit::LifecycleWritePermit(
    std::string account_value, std::uint64_t lifecycle_generation_value,
    FenceToken fence_token_value, std::uint64_t transport_generation_value,
    std::uint64_t snapshot_generation_value,
    std::uint64_t revocation_generation_value)
    : account(std::move(account_value)),
      lifecycle_generation(lifecycle_generation_value),
      fence_token(fence_token_value),
      transport_generation(transport_generation_value),
      snapshot_generation(snapshot_generation_value),
      revocation_generation_(revocation_generation_value) {}

struct LifecycleWriteGate::State {
  mutable std::mutex mutex;
  bool open{};
  ReadinessReason reason{ReadinessReason::configuration_pending};
  std::string account;
  LifecycleGuards guards;
  std::uint64_t revocation_generation{1U};
};

LifecycleWriteGate::LifecycleWriteGate(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

std::expected<LifecycleWritePermit, ReadinessReason>
LifecycleWriteGate::try_acquire() const {
  std::lock_guard lock(state_->mutex);
  if (!state_->open) {
    return std::unexpected(state_->reason);
  }
  return LifecycleWritePermit(
      state_->account, state_->guards.lifecycle_generation,
      state_->guards.fence_token, state_->guards.transport_generation,
      state_->guards.snapshot_generation, state_->revocation_generation);
}

bool LifecycleWriteGate::validate(
    const LifecycleWritePermit& permit) const noexcept {
  std::lock_guard lock(state_->mutex);
  return state_->open &&
         permit.revocation_generation_ == state_->revocation_generation &&
         permit.account == state_->account &&
         permit.lifecycle_generation == state_->guards.lifecycle_generation &&
         permit.fence_token == state_->guards.fence_token &&
         permit.transport_generation == state_->guards.transport_generation &&
         permit.snapshot_generation == state_->guards.snapshot_generation;
}

void LifecycleWriteGate::revoke(ReadinessReason reason) noexcept {
  std::lock_guard lock(state_->mutex);
  state_->open = false;
  state_->reason = reason;
  if (state_->revocation_generation !=
      std::numeric_limits<std::uint64_t>::max()) {
    ++state_->revocation_generation;
  }
}

bool LifecycleWriteGate::is_open() const noexcept {
  std::lock_guard lock(state_->mutex);
  return state_->open;
}

void LifecycleWriteGate::open(std::string_view account,
                              const LifecycleGuards& guards) {
  std::lock_guard lock(state_->mutex);
  state_->account.assign(account);
  state_->guards = guards;
  state_->open = true;
}

struct StartupCoordinator::Impl {
  struct RetrySlot {
    std::uint32_t attempt{};
    bool attempt_in_flight{};
    std::optional<ScheduledTaskId> retry_timer;
    std::optional<ScheduledTaskId> stability_timer;
    std::uint64_t dependency_generation{};
  };

  std::string account;
  LifecycleClock& clock;
  RetryScheduler& scheduler;
  JitterSource& jitter;
  LifecycleTiming timing;
  RetryObserver retry_observer;
  PublicationObserver publication_observer;
  mutable std::mutex mutex;
  LifecycleState state{LifecycleState::validating_configuration};
  LifecycleGuards guards;
  std::array<bool, reason_count> active_reasons{};
  std::uint64_t active_clients{};
  std::uint64_t pending_requests{};
  std::uint64_t publication_sequence{};
  std::shared_ptr<const LifecycleSnapshot> published;
  std::unique_ptr<LifecycleWriteGate> gate{
      StartupCoordinator::make_write_gate()};
  std::array<RetrySlot, retry_target_count> retry_slots{};
  std::uint64_t lease_generation{};
  std::uint64_t recovery_generation{};
  std::optional<ScheduledTaskId> refresh_timer;
  std::optional<ScheduledTaskId> expiry_timer;
  std::optional<ScheduledTaskId> drain_timer;
  std::optional<std::chrono::steady_clock::time_point> drain_deadline;
  bool drain_work_classified{};
  bool drain_store_flushed{};
  bool drain_upstream_closed{};
  bool drain_writer_released{};
  bool drain_deadline_expired{};
  bool started{};
  bool destroying{};

  Impl(std::string account_value, std::uint64_t lifecycle_generation,
       LifecycleClock& clock_value, RetryScheduler& scheduler_value,
       JitterSource& jitter_value, LifecycleTiming timing_value,
       RetryObserver observer)
      : account(std::move(account_value)),
        clock(clock_value),
        scheduler(scheduler_value),
        jitter(jitter_value),
        timing(timing_value),
        retry_observer(std::move(observer)) {
    guards.lifecycle_generation = lifecycle_generation;
    active_reasons[index(ReadinessReason::configuration_pending)] = true;
    publish_locked();
  }

  ~Impl() {
    std::lock_guard lock(mutex);
    destroying = true;
    cancel_all_timers_locked();
  }

  void set_reason(ReadinessReason reason, bool active = true) noexcept {
    if (reason != ReadinessReason::count) {
      active_reasons[index(reason)] = active;
    }
  }

  void clear_phase_reasons() noexcept {
    set_reason(ReadinessReason::configuration_pending, false);
    set_reason(ReadinessReason::signer_pending, false);
    set_reason(ReadinessReason::recovery_pending, false);
    set_reason(ReadinessReason::initial_reconciliation_pending, false);
  }

  void transition(LifecycleState next) noexcept {
    state = next;
    clear_phase_reasons();
    switch (next) {
      case LifecycleState::validating_configuration:
        set_reason(ReadinessReason::configuration_pending);
        break;
      case LifecycleState::validating_signer:
        set_reason(ReadinessReason::signer_pending);
        break;
      case LifecycleState::recovering_requests:
        set_reason(ReadinessReason::recovery_pending);
        break;
      case LifecycleState::reconciling_snapshot:
        set_reason(ReadinessReason::initial_reconciliation_pending);
        break;
      case LifecycleState::draining:
        set_reason(ReadinessReason::draining);
        break;
      case LifecycleState::stopped:
        set_reason(ReadinessReason::stopped);
        break;
      default:
        break;
    }
  }

  ReadinessReason first_reason_locked() const noexcept {
    for (std::size_t i = 0; i < reason_count; ++i) {
      if (active_reasons[i]) {
        return static_cast<ReadinessReason>(i);
      }
    }
    return ReadinessReason::internal_failure;
  }

  void publish_locked() {
    auto next = std::make_shared<LifecycleSnapshot>();
    next->state = state;
    next->guards = guards;
    next->active_clients = active_clients;
    next->pending_requests = pending_requests;
    next->publication_sequence = ++publication_sequence;
    next->drain_deadline = drain_deadline;
    next->drain_deadline_expired = drain_deadline_expired;
    next->live = state != LifecycleState::stopped;
    for (std::size_t i = 0; i < reason_count; ++i) {
      if (active_reasons[i]) {
        next->reasons.push_back(static_cast<ReadinessReason>(i));
      }
    }
    if (next->reasons.empty() && state != LifecycleState::serving) {
      switch (state) {
        case LifecycleState::opening_store:
          if (!guards.store_healthy) {
            next->reasons.push_back(ReadinessReason::durable_store_unavailable);
          } else if (!guards.audit_healthy) {
            next->reasons.push_back(ReadinessReason::audit_unavailable);
          } else if (!guards.writer_lock_held) {
            next->reasons.push_back(ReadinessReason::writer_lock_unavailable);
          } else if (!guards.writer_lease_held || !guards.fence_current) {
            next->reasons.push_back(ReadinessReason::writer_lease_unavailable);
          } else {
            next->reasons.push_back(
                ReadinessReason::private_egress_unavailable);
          }
          break;
        case LifecycleState::connecting_upstream:
          next->reasons.push_back(ReadinessReason::upstream_unavailable);
          break;
        case LifecycleState::recovering_requests:
          next->reasons.push_back(ReadinessReason::recovery_pending);
          break;
        case LifecycleState::reconciling_snapshot:
          next->reasons.push_back(
              ReadinessReason::initial_reconciliation_pending);
          break;
        case LifecycleState::degraded:
          next->reasons.push_back(ReadinessReason::internal_failure);
          break;
        case LifecycleState::stopped:
          next->reasons.push_back(ReadinessReason::stopped);
          break;
        default:
          break;
      }
    }
    next->ready = state == LifecycleState::serving &&
                  all_serving_guards(guards) && next->reasons.empty();
    if (next->ready) {
      StartupCoordinator::open_write_gate(*gate, account, guards);
    } else {
      gate->revoke(next->reasons.empty() ? ReadinessReason::internal_failure
                                       : next->reasons.front());
    }
    published = std::move(next);
    if (publication_observer) {
      try {
        publication_observer(published);
      } catch (...) {
      }
    }
  }

  void cancel_timer(std::optional<ScheduledTaskId>& timer) noexcept {
    if (timer) {
      scheduler.cancel(*timer);
      timer.reset();
    }
  }

  void cancel_all_timers_locked() noexcept {
    cancel_timer(refresh_timer);
    cancel_timer(expiry_timer);
    cancel_timer(drain_timer);
    for (auto& slot : retry_slots) {
      cancel_timer(slot.retry_timer);
      cancel_timer(slot.stability_timer);
      slot.attempt_in_flight = false;
    }
  }

  std::chrono::steady_clock::time_point deadline_after_locked(
      std::chrono::milliseconds delay) const {
    const auto delta =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay);
    const auto now = clock.now();
    if (delta <= std::chrono::steady_clock::duration::zero() ||
        now > std::chrono::steady_clock::time_point::max() - delta) {
      throw std::overflow_error("lifecycle timer deadline out of range");
    }
    return now + delta;
  }

  std::uint64_t current_dependency_generation(RetryTarget target) const noexcept {
    switch (target) {
      case RetryTarget::store_or_lease: return lease_generation;
      case RetryTarget::upstream: return guards.transport_generation;
      case RetryTarget::recovery_or_snapshot: return recovery_generation;
      case RetryTarget::snapshot_refresh: return guards.snapshot_generation;
    }
    return 0U;
  }

  const RetryPolicy& policy_for(RetryTarget target) const noexcept {
    switch (target) {
      case RetryTarget::store_or_lease: return timing.store_or_lease;
      case RetryTarget::upstream: return timing.upstream;
      case RetryTarget::recovery_or_snapshot:
      case RetryTarget::snapshot_refresh:
        return timing.recovery_or_snapshot;
    }
    return timing.recovery_or_snapshot;
  }

  std::chrono::milliseconds retry_delay_locked(RetryTarget target,
                                                std::uint32_t attempt) {
    const auto& policy = policy_for(target);
    std::int64_t base = policy.initial.count();
    for (std::uint32_t i = 0; i < attempt; ++i) {
      if (base >= policy.maximum.count() /
                      static_cast<std::int64_t>(policy.multiplier)) {
        base = policy.maximum.count();
        break;
      }
      base *= static_cast<std::int64_t>(policy.multiplier);
    }
    base = std::min(base, policy.maximum.count());
    const double sample = jitter.next();
    if (!std::isfinite(sample) || sample < -1.0 || sample > 1.0) {
      throw std::runtime_error("invalid lifecycle jitter sample");
    }
    const double adjusted = static_cast<double>(base) *
                            (1.0 + sample * policy.symmetric_jitter);
    if (!std::isfinite(adjusted) ||
        adjusted >
            static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
      throw std::overflow_error("lifecycle retry delay out of range");
    }
    const auto rounded = static_cast<std::int64_t>(std::llround(adjusted));
    return std::chrono::milliseconds{
        std::clamp<std::int64_t>(rounded, 1, policy.maximum.count())};
  }

  void fail_internal_locked() noexcept {
    gate->revoke(ReadinessReason::internal_failure);
    active_reasons.fill(false);
    set_reason(ReadinessReason::internal_failure);
    state = LifecycleState::stopped;
    cancel_all_timers_locked();
    publish_locked();
  }

  void fire_retry(RetryTarget target, std::uint64_t lifecycle_generation,
                  std::uint64_t dependency_generation) {
    RetryObserver observer;
    {
      std::lock_guard lock(mutex);
      auto& slot = retry_slots[index(target)];
      slot.retry_timer.reset();
      if (destroying || state == LifecycleState::draining ||
          state == LifecycleState::stopped ||
          lifecycle_generation != guards.lifecycle_generation ||
          dependency_generation != current_dependency_generation(target)) {
        return;
      }
      slot.attempt_in_flight = true;
      observer = retry_observer;
    }
    if (observer) {
      observer(target, lifecycle_generation, dependency_generation);
    }
  }

  void schedule_retry_locked(RetryTarget target) {
    auto& slot = retry_slots[index(target)];
    if (slot.retry_timer || slot.attempt_in_flight ||
        state == LifecycleState::draining ||
        state == LifecycleState::stopped) {
      return;
    }
    try {
      const auto dependency_generation = current_dependency_generation(target);
      const auto delay = retry_delay_locked(target, slot.attempt);
      if (slot.attempt != std::numeric_limits<std::uint32_t>::max()) {
        ++slot.attempt;
      }
      slot.dependency_generation = dependency_generation;
      const auto lifecycle_generation = guards.lifecycle_generation;
      slot.retry_timer = scheduler.schedule_at(
          deadline_after_locked(delay),
          [this, target, lifecycle_generation, dependency_generation] {
            fire_retry(target, lifecycle_generation, dependency_generation);
          });
    } catch (...) {
      fail_internal_locked();
    }
  }

  bool mark_retry_success_locked(RetryTarget target) {
    auto& slot = retry_slots[index(target)];
    cancel_timer(slot.retry_timer);
    cancel_timer(slot.stability_timer);
    slot.attempt_in_flight = false;
    slot.dependency_generation = current_dependency_generation(target);
    const auto lifecycle_generation = guards.lifecycle_generation;
    const auto dependency_generation = slot.dependency_generation;
    try {
      slot.stability_timer = scheduler.schedule_at(
          deadline_after_locked(timing.stability_reset),
          [this, target, lifecycle_generation, dependency_generation] {
            std::lock_guard lock(mutex);
            auto& current = retry_slots[index(target)];
            current.stability_timer.reset();
            if (!destroying && state != LifecycleState::draining &&
                state != LifecycleState::stopped &&
                guards.lifecycle_generation == lifecycle_generation &&
                current_dependency_generation(target) ==
                    dependency_generation) {
              current.attempt = 0U;
            }
          });
      return true;
    } catch (...) {
      fail_internal_locked();
      return false;
    }
  }

  void mark_retry_failure_locked(RetryTarget target) {
    auto& slot = retry_slots[index(target)];
    slot.attempt_in_flight = false;
    cancel_timer(slot.stability_timer);
    schedule_retry_locked(target);
  }

  bool event_has_current_fence(const DependencyEvent& event) const noexcept {
    return guards.fence_current && event.fence_token &&
           *event.fence_token == guards.fence_token;
  }

  bool requires_current_fence(DependencyEvent::Kind kind) const noexcept {
    using Kind = DependencyEvent::Kind;
    switch (kind) {
      case Kind::writer_lease_lost:
      case Kind::private_egress_enabled:
      case Kind::private_egress_lost:
      case Kind::upstream_connected:
      case Kind::upstream_disconnected:
      case Kind::recovery_scan_completed:
      case Kind::recovery_failed:
      case Kind::recovery_work_resolved:
      case Kind::recovery_work_unowned:
      case Kind::recovery_work_unresolved:
      case Kind::snapshot_committed:
      case Kind::snapshot_failed:
      case Kind::snapshot_expired:
      case Kind::projection_current:
      case Kind::projection_lagged:
      case Kind::risk_validated:
      case Kind::risk_failed:
      case Kind::kill_switch_disengaged:
      case Kind::kill_switch_engaged:
        return true;
      default:
        return false;
    }
  }

  void invalidate_snapshot_locked() noexcept {
    guards.initial_checkpoint_committed = false;
    guards.reconciliation_fresh = false;
    cancel_timer(refresh_timer);
    cancel_timer(expiry_timer);
  }

  void degrade_locked(ReadinessReason reason) {
    const bool was_serving = state == LifecycleState::serving;
    gate->revoke(reason);  // Revocation precedes state publication and cleanup.
    set_reason(reason);
    if (was_serving) {
      invalidate_snapshot_locked();
    }
    transition(LifecycleState::degraded);
  }

  LifecycleState earliest_invalid_phase_locked() const noexcept {
    if (!guards.configuration_valid) {
      return LifecycleState::validating_configuration;
    }
    if (!guards.signer_valid) {
      return LifecycleState::validating_signer;
    }
    if (!guards.store_healthy || !guards.audit_healthy ||
        !guards.writer_lock_held || !guards.writer_lease_held ||
        !guards.fence_current || !guards.private_egress_enabled) {
      return LifecycleState::opening_store;
    }
    if (!guards.upstream_info_healthy ||
        !guards.upstream_submission_healthy) {
      return LifecycleState::connecting_upstream;
    }
    if (!guards.recovery_scan_complete || !guards.recovery_work_owned) {
      return LifecycleState::recovering_requests;
    }
    if (!guards.no_unresolved_accepted_or_indeterminate ||
        !guards.initial_checkpoint_committed ||
        !guards.reconciliation_fresh || !guards.projection_within_lag ||
        !guards.authentication_valid || !guards.secret_valid ||
        !guards.risk_valid || !guards.kill_switch_disengaged) {
      return LifecycleState::reconciling_snapshot;
    }
    return LifecycleState::serving;
  }

  void advance_after_success_locked() {
    if (state == LifecycleState::draining || state == LifecycleState::stopped) {
      return;
    }
    const auto next = earliest_invalid_phase_locked();
    if (next == LifecycleState::serving) {
      active_reasons.fill(false);
      transition(LifecycleState::serving);
      return;
    }
    if (state == LifecycleState::degraded) {
      transition(next);
      return;
    }
    if (state == LifecycleState::opening_store &&
        next == LifecycleState::connecting_upstream) {
      transition(next);
    } else if (state == LifecycleState::connecting_upstream &&
               next == LifecycleState::recovering_requests) {
      transition(next);
    } else if (state == LifecycleState::recovering_requests &&
               next == LifecycleState::reconciling_snapshot) {
      transition(next);
    }
  }

  bool schedule_freshness_locked() {
    cancel_timer(refresh_timer);
    cancel_timer(expiry_timer);
    const auto lifecycle_generation = guards.lifecycle_generation;
    const auto fence_token = guards.fence_token;
    const auto transport_generation = guards.transport_generation;
    const auto snapshot_generation = guards.snapshot_generation;
    try {
      const auto refresh_deadline =
          deadline_after_locked(timing.snapshot_refresh);
      const auto expiry_deadline =
          deadline_after_locked(timing.snapshot_freshness);
      refresh_timer = scheduler.schedule_at(
          refresh_deadline,
          [this, lifecycle_generation, snapshot_generation] {
            RetryObserver observer;
            {
              std::lock_guard lock(mutex);
              refresh_timer.reset();
              if (destroying || state == LifecycleState::draining ||
                  state == LifecycleState::stopped ||
                  lifecycle_generation != guards.lifecycle_generation ||
                  snapshot_generation != guards.snapshot_generation) {
                return;
              }
              observer = retry_observer;
            }
            if (observer) {
              observer(RetryTarget::snapshot_refresh, lifecycle_generation,
                       snapshot_generation);
            }
          });
      expiry_timer = scheduler.schedule_at(
          expiry_deadline,
          [this, lifecycle_generation, fence_token, transport_generation,
           snapshot_generation] {
            DependencyEvent event{
                .kind = DependencyEvent::Kind::snapshot_expired,
                .lifecycle_generation = lifecycle_generation,
                .dependency_generation = snapshot_generation,
                .fence_token = fence_token,
                .transport_generation = transport_generation,
                .snapshot_generation = snapshot_generation,
                .reason = ReadinessReason::reconciliation_stale};
            on_event(event);
          });
      return true;
    } catch (...) {
      fail_internal_locked();
      return false;
    }
  }

  void complete_drain_if_possible_locked() {
    if (state == LifecycleState::draining && drain_work_classified &&
        drain_store_flushed && drain_upstream_closed &&
        drain_writer_released) {
      cancel_timer(drain_timer);
      active_reasons.fill(false);
      transition(LifecycleState::stopped);
    }
  }

  EventDisposition on_event(const DependencyEvent& event) {
    std::lock_guard lock(mutex);
    if (event.lifecycle_generation != guards.lifecycle_generation) {
      return EventDisposition::ignored_stale;
    }
    if (state == LifecycleState::stopped) {
      return EventDisposition::ignored_terminal;
    }
    using Kind = DependencyEvent::Kind;
    if (state == LifecycleState::draining) {
      switch (event.kind) {
        case Kind::inflight_changed:
          active_clients = event.active_clients;
          pending_requests = event.pending_requests;
          publish_locked();
          return EventDisposition::applied;
        case Kind::drain_work_classified:
          drain_work_classified = true;
          break;
        case Kind::drain_store_flushed:
          if (!drain_work_classified) return EventDisposition::illegal_transition;
          drain_store_flushed = true;
          break;
        case Kind::drain_upstream_closed:
          if (!drain_store_flushed) return EventDisposition::illegal_transition;
          drain_upstream_closed = true;
          break;
        case Kind::drain_writer_released:
          if (!drain_upstream_closed) return EventDisposition::illegal_transition;
          drain_writer_released = true;
          break;
        case Kind::drain_deadline:
          drain_deadline_expired = true;
          active_reasons.fill(false);
          transition(LifecycleState::stopped);
          cancel_all_timers_locked();
          publish_locked();
          return EventDisposition::applied;
        case Kind::drain_requested:
          return EventDisposition::applied;
        default:
          return EventDisposition::ignored_terminal;
      }
      complete_drain_if_possible_locked();
      publish_locked();
      return EventDisposition::applied;
    }

    if (requires_current_fence(event.kind) &&
        !event_has_current_fence(event)) {
      return EventDisposition::ignored_stale;
    }

    switch (event.kind) {
      case Kind::recovery_failed:
      case Kind::recovery_work_resolved:
      case Kind::recovery_work_unowned:
      case Kind::recovery_work_unresolved:
        if (event.dependency_generation < recovery_generation) {
          return EventDisposition::ignored_stale;
        }
        break;
      case Kind::snapshot_failed:
        if (guards.snapshot_generation != 0U &&
            (!event.snapshot_generation ||
             *event.snapshot_generation != guards.snapshot_generation)) {
          return EventDisposition::ignored_stale;
        }
        break;
      case Kind::snapshot_expired:
        // Must run before admission revoke. A stale expiry used to revoke the
        // write gate and then return ignored_stale without publish_locked,
        // leaving /ready green while every place failed with gateway_shutdown.
        if (!event.snapshot_generation ||
            *event.snapshot_generation != guards.snapshot_generation ||
            !event.transport_generation ||
            *event.transport_generation != guards.transport_generation) {
          return EventDisposition::ignored_stale;
        }
        break;
      case Kind::writer_lease_lost:
        if (event.dependency_generation != lease_generation) {
          return EventDisposition::ignored_stale;
        }
        break;
      case Kind::upstream_disconnected: {
        const auto generation =
            event.transport_generation.value_or(event.dependency_generation);
        if (generation != guards.transport_generation) {
          return EventDisposition::ignored_stale;
        }
        break;
      }
      default:
        break;
    }
    auto reason_or = [&](ReadinessReason fallback) {
      return event.reason.value_or(fallback);
    };

    // Admission revocation is the first observable effect of every current
    // dependency-loss event. Guard mutation and retry/cleanup follow it.
    switch (event.kind) {
      case Kind::authentication_failed:
        gate->revoke(reason_or(ReadinessReason::authentication_unavailable));
        break;
      case Kind::secret_failed:
        gate->revoke(reason_or(ReadinessReason::secret_unavailable));
        break;
      case Kind::store_failed:
        gate->revoke(reason_or(ReadinessReason::durable_store_unavailable));
        break;
      case Kind::audit_failed:
        gate->revoke(reason_or(ReadinessReason::audit_unavailable));
        break;
      case Kind::writer_lock_lost:
        gate->revoke(reason_or(ReadinessReason::writer_lock_unavailable));
        break;
      case Kind::writer_lease_lost:
        gate->revoke(reason_or(ReadinessReason::writer_lease_lost));
        break;
      case Kind::private_egress_lost:
        gate->revoke(reason_or(ReadinessReason::private_egress_unavailable));
        break;
      case Kind::upstream_disconnected:
        gate->revoke(reason_or(ReadinessReason::upstream_unavailable));
        break;
      case Kind::recovery_failed:
        gate->revoke(reason_or(ReadinessReason::recovery_failed));
        break;
      case Kind::recovery_work_unowned:
        gate->revoke(reason_or(ReadinessReason::recovery_work_unowned));
        break;
      case Kind::recovery_work_unresolved:
        gate->revoke(reason_or(ReadinessReason::recovery_work_unresolved));
        break;
      case Kind::snapshot_expired:
        gate->revoke(reason_or(ReadinessReason::reconciliation_stale));
        break;
      case Kind::projection_lagged:
        gate->revoke(reason_or(ReadinessReason::projection_lagged));
        break;
      case Kind::risk_failed:
        gate->revoke(reason_or(ReadinessReason::risk_unavailable));
        break;
      case Kind::kill_switch_engaged:
        gate->revoke(reason_or(ReadinessReason::kill_switch_engaged));
        break;
      case Kind::coordinator_failed:
        gate->revoke(reason_or(ReadinessReason::internal_failure));
        break;
      default:
        break;
    }

    switch (event.kind) {
      case Kind::configuration_validated:
        if (state != LifecycleState::validating_configuration) {
          return EventDisposition::illegal_transition;
        }
        guards.configuration_valid = true;
        set_reason(ReadinessReason::configuration_pending, false);
        set_reason(ReadinessReason::configuration_invalid, false);
        transition(LifecycleState::validating_signer);
        break;
      case Kind::configuration_failed:
        if (state != LifecycleState::validating_configuration) {
          return EventDisposition::illegal_transition;
        }
        guards.configuration_valid = false;
        active_reasons.fill(false);
        set_reason(ReadinessReason::configuration_invalid);
        state = LifecycleState::stopped;
        cancel_all_timers_locked();
        break;
      case Kind::signer_validated:
        if (state != LifecycleState::validating_signer) {
          return EventDisposition::illegal_transition;
        }
        guards.signer_valid = true;
        set_reason(ReadinessReason::signer_pending, false);
        set_reason(ReadinessReason::signer_unavailable, false);
        set_reason(ReadinessReason::signer_identity_mismatch, false);
        transition(LifecycleState::opening_store);
        break;
      case Kind::signer_failed:
        if (state != LifecycleState::validating_signer) {
          return EventDisposition::illegal_transition;
        }
        guards.signer_valid = false;
        active_reasons.fill(false);
        set_reason(reason_or(ReadinessReason::signer_unavailable));
        state = LifecycleState::stopped;
        cancel_all_timers_locked();
        break;
      case Kind::authentication_validated:
        guards.authentication_valid = true;
        set_reason(ReadinessReason::authentication_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::authentication_failed:
        guards.authentication_valid = false;
        degrade_locked(reason_or(ReadinessReason::authentication_unavailable));
        break;
      case Kind::secret_validated:
        guards.secret_valid = true;
        set_reason(ReadinessReason::secret_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::secret_failed:
        guards.secret_valid = false;
        degrade_locked(reason_or(ReadinessReason::secret_unavailable));
        break;
      case Kind::store_opened:
        guards.store_healthy = true;
        set_reason(ReadinessReason::durable_store_unavailable, false);
        if (!mark_retry_success_locked(RetryTarget::store_or_lease)) {
          return EventDisposition::applied;
        }
        advance_after_success_locked();
        break;
      case Kind::store_failed:
        guards.store_healthy = false;
        guards.writer_lock_held = false;
        guards.writer_lease_held = false;
        guards.fence_current = false;
        guards.private_egress_enabled = false;
        guards.upstream_info_healthy = false;
        guards.upstream_submission_healthy = false;
        guards.recovery_scan_complete = false;
        guards.recovery_work_owned = false;
        invalidate_snapshot_locked();
        degrade_locked(reason_or(ReadinessReason::durable_store_unavailable));
        mark_retry_failure_locked(RetryTarget::store_or_lease);
        break;
      case Kind::audit_validated:
        guards.audit_healthy = true;
        set_reason(ReadinessReason::audit_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::audit_failed:
        guards.audit_healthy = false;
        degrade_locked(reason_or(ReadinessReason::audit_unavailable));
        mark_retry_failure_locked(RetryTarget::store_or_lease);
        break;
      case Kind::writer_lock_acquired:
        guards.writer_lock_held = true;
        set_reason(ReadinessReason::writer_lock_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::writer_lock_lost:
        guards.writer_lock_held = false;
        guards.writer_lease_held = false;
        guards.fence_current = false;
        invalidate_snapshot_locked();
        degrade_locked(reason_or(ReadinessReason::writer_lock_unavailable));
        mark_retry_failure_locked(RetryTarget::store_or_lease);
        break;
      case Kind::writer_lease_acquired:
        if (!event.fence_token || !nonzero(*event.fence_token) ||
            event.dependency_generation <= lease_generation ||
            (nonzero(guards.fence_token) &&
             !strictly_newer(*event.fence_token, guards.fence_token))) {
          return EventDisposition::ignored_stale;
        }
        lease_generation = event.dependency_generation;
        guards.writer_lease_held = true;
        guards.fence_current = true;
        guards.fence_token = *event.fence_token;
        set_reason(ReadinessReason::writer_lease_unavailable, false);
        set_reason(ReadinessReason::writer_lease_lost, false);
        set_reason(ReadinessReason::fence_stale, false);
        if (!mark_retry_success_locked(RetryTarget::store_or_lease)) {
          return EventDisposition::applied;
        }
        advance_after_success_locked();
        break;
      case Kind::writer_lease_lost:
        guards.writer_lease_held = false;
        guards.fence_current = false;
        guards.private_egress_enabled = false;
        guards.recovery_scan_complete = false;
        guards.recovery_work_owned = false;
        guards.upstream_info_healthy = false;
        guards.upstream_submission_healthy = false;
        invalidate_snapshot_locked();
        degrade_locked(reason_or(ReadinessReason::writer_lease_lost));
        mark_retry_failure_locked(RetryTarget::store_or_lease);
        break;
      case Kind::private_egress_enabled:
        guards.private_egress_enabled = true;
        set_reason(ReadinessReason::private_egress_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::private_egress_lost:
        guards.private_egress_enabled = false;
        degrade_locked(reason_or(ReadinessReason::private_egress_unavailable));
        mark_retry_failure_locked(RetryTarget::store_or_lease);
        break;
      case Kind::upstream_connected: {
        const auto generation =
            event.transport_generation.value_or(event.dependency_generation);
        if (generation == 0U || generation <= guards.transport_generation) {
          return EventDisposition::ignored_stale;
        }
        guards.transport_generation = generation;
        guards.upstream_info_healthy = true;
        guards.upstream_submission_healthy = true;
        set_reason(ReadinessReason::upstream_unavailable, false);
        if (!mark_retry_success_locked(RetryTarget::upstream)) {
          return EventDisposition::applied;
        }
        advance_after_success_locked();
        break;
      }
      case Kind::upstream_disconnected: {
        guards.upstream_info_healthy = false;
        guards.upstream_submission_healthy = false;
        guards.recovery_scan_complete = false;
        guards.recovery_work_owned = false;
        invalidate_snapshot_locked();
        degrade_locked(reason_or(ReadinessReason::upstream_unavailable));
        mark_retry_failure_locked(RetryTarget::upstream);
        break;
      }
      case Kind::recovery_scan_completed:
        if (event.dependency_generation < recovery_generation) {
          return EventDisposition::ignored_stale;
        }
        recovery_generation = event.dependency_generation;
        guards.recovery_scan_complete = true;
        guards.recovery_work_owned = true;
        guards.no_unresolved_accepted_or_indeterminate = true;
        set_reason(ReadinessReason::recovery_pending, false);
        set_reason(ReadinessReason::recovery_failed, false);
        set_reason(ReadinessReason::recovery_work_unowned, false);
        set_reason(ReadinessReason::recovery_work_unresolved, false);
        if (!mark_retry_success_locked(RetryTarget::recovery_or_snapshot)) {
          return EventDisposition::applied;
        }
        advance_after_success_locked();
        break;
      case Kind::recovery_failed:
        recovery_generation = event.dependency_generation;
        guards.recovery_scan_complete = false;
        guards.recovery_work_owned = false;
        degrade_locked(reason_or(ReadinessReason::recovery_failed));
        mark_retry_failure_locked(RetryTarget::recovery_or_snapshot);
        break;
      case Kind::recovery_work_resolved:
        guards.recovery_work_owned = true;
        guards.no_unresolved_accepted_or_indeterminate = true;
        set_reason(ReadinessReason::recovery_work_unowned, false);
        set_reason(ReadinessReason::recovery_work_unresolved, false);
        advance_after_success_locked();
        break;
      case Kind::recovery_work_unowned:
        guards.recovery_work_owned = false;
        guards.no_unresolved_accepted_or_indeterminate = false;
        degrade_locked(reason_or(ReadinessReason::recovery_work_unowned));
        mark_retry_failure_locked(RetryTarget::recovery_or_snapshot);
        break;
      case Kind::recovery_work_unresolved:
        guards.no_unresolved_accepted_or_indeterminate = false;
        degrade_locked(reason_or(ReadinessReason::recovery_work_unresolved));
        mark_retry_failure_locked(RetryTarget::recovery_or_snapshot);
        break;
      case Kind::snapshot_committed: {
        if (!event.transport_generation ||
            *event.transport_generation != guards.transport_generation ||
            !event.snapshot_generation ||
            *event.snapshot_generation <= guards.snapshot_generation) {
          return EventDisposition::ignored_stale;
        }
        guards.snapshot_generation = *event.snapshot_generation;
        guards.initial_checkpoint_committed = true;
        guards.reconciliation_fresh = true;
        set_reason(ReadinessReason::initial_reconciliation_pending, false);
        set_reason(ReadinessReason::initial_reconciliation_failed, false);
        set_reason(ReadinessReason::reconciliation_stale, false);
        set_reason(ReadinessReason::recovery_checkpoint_failed, false);
        if (!mark_retry_success_locked(RetryTarget::snapshot_refresh) ||
            !schedule_freshness_locked()) {
          return EventDisposition::applied;
        }
        advance_after_success_locked();
        break;
      }
      case Kind::snapshot_failed:
        if (state == LifecycleState::serving &&
            guards.reconciliation_fresh) {
          mark_retry_failure_locked(RetryTarget::snapshot_refresh);
        } else {
          invalidate_snapshot_locked();
          degrade_locked(reason_or(
              ReadinessReason::initial_reconciliation_failed));
          mark_retry_failure_locked(RetryTarget::snapshot_refresh);
        }
        break;
      case Kind::snapshot_expired:
        guards.reconciliation_fresh = false;
        guards.initial_checkpoint_committed = false;
        degrade_locked(reason_or(ReadinessReason::reconciliation_stale));
        mark_retry_failure_locked(RetryTarget::snapshot_refresh);
        break;
      case Kind::projection_current:
        guards.projection_within_lag = true;
        set_reason(ReadinessReason::projection_lagged, false);
        advance_after_success_locked();
        break;
      case Kind::projection_lagged:
        guards.projection_within_lag = false;
        degrade_locked(reason_or(ReadinessReason::projection_lagged));
        break;
      case Kind::risk_validated:
        guards.risk_valid = true;
        set_reason(ReadinessReason::risk_unavailable, false);
        advance_after_success_locked();
        break;
      case Kind::risk_failed:
        guards.risk_valid = false;
        degrade_locked(reason_or(ReadinessReason::risk_unavailable));
        break;
      case Kind::kill_switch_disengaged:
        guards.kill_switch_disengaged = true;
        set_reason(ReadinessReason::kill_switch_engaged, false);
        advance_after_success_locked();
        break;
      case Kind::kill_switch_engaged:
        guards.kill_switch_disengaged = false;
        degrade_locked(reason_or(ReadinessReason::kill_switch_engaged));
        break;
      case Kind::drain_requested:
        try {
          begin_drain_locked(deadline_after_locked(timing.drain_grace));
        } catch (...) {
          fail_internal_locked();
          return EventDisposition::applied;
        }
        break;
      case Kind::inflight_changed:
        active_clients = event.active_clients;
        pending_requests = event.pending_requests;
        break;
      case Kind::coordinator_failed:
        fail_internal_locked();
        return EventDisposition::applied;
      case Kind::drain_deadline:
      case Kind::drain_work_classified:
      case Kind::drain_store_flushed:
      case Kind::drain_upstream_closed:
      case Kind::drain_writer_released:
        return EventDisposition::illegal_transition;
    }
    publish_locked();
    return EventDisposition::applied;
  }

  void fire_drain_deadline(std::uint64_t generation,
                           std::chrono::steady_clock::time_point deadline) {
    DependencyEvent event{.kind = DependencyEvent::Kind::drain_deadline,
                          .lifecycle_generation = generation};
    {
      std::lock_guard lock(mutex);
      if (destroying || state != LifecycleState::draining ||
          drain_deadline != deadline || clock.now() < deadline) {
        return;
      }
      drain_timer.reset();
    }
    on_event(event);
  }

  void begin_drain_locked(std::chrono::steady_clock::time_point deadline) {
    if (state == LifecycleState::stopped) return;
    if (state != LifecycleState::draining) {
      gate->revoke(ReadinessReason::draining);
      active_reasons.fill(false);
      transition(LifecycleState::draining);
      for (auto& slot : retry_slots) {
        cancel_timer(slot.retry_timer);
        cancel_timer(slot.stability_timer);
        slot.attempt_in_flight = false;
      }
      cancel_timer(refresh_timer);
      cancel_timer(expiry_timer);
      drain_deadline = deadline;
    } else if (!drain_deadline || deadline < *drain_deadline) {
      drain_deadline = deadline;
      cancel_timer(drain_timer);
    } else {
      return;
    }
    const auto generation = guards.lifecycle_generation;
    if (deadline <= clock.now()) {
      drain_deadline_expired = true;
      active_reasons.fill(false);
      transition(LifecycleState::stopped);
      cancel_all_timers_locked();
      return;
    }
    try {
      drain_timer = scheduler.schedule_at(
          deadline,
          [this, generation, deadline] {
            fire_drain_deadline(generation, deadline);
          });
    } catch (...) {
      fail_internal_locked();
    }
  }
};

std::unique_ptr<LifecycleWriteGate> StartupCoordinator::make_write_gate() {
  return std::unique_ptr<LifecycleWriteGate>(
      new LifecycleWriteGate(std::make_shared<LifecycleWriteGate::State>()));
}

void StartupCoordinator::open_write_gate(LifecycleWriteGate& gate,
                                         std::string_view account,
                                         const LifecycleGuards& guards) {
  gate.open(account, guards);
}

StartupCoordinator::StartupCoordinator(
    std::string account, std::uint64_t lifecycle_generation,
    LifecycleClock& clock, RetryScheduler& scheduler, JitterSource& jitter,
    LifecycleTiming timing, RetryObserver retry_observer) {
  if (account.empty() || account.size() > 128U || lifecycle_generation == 0U ||
      !valid_timing(timing)) {
    throw std::invalid_argument("invalid lifecycle coordinator configuration");
  }
  impl_ = std::make_unique<Impl>(
      std::move(account), lifecycle_generation, clock, scheduler, jitter,
      timing, std::move(retry_observer));
}

StartupCoordinator::~StartupCoordinator() = default;

void StartupCoordinator::start() {
  std::lock_guard lock(impl_->mutex);
  if (!impl_->started && impl_->state ==
                             LifecycleState::validating_configuration) {
    impl_->started = true;
    impl_->publish_locked();
  }
}

EventDisposition StartupCoordinator::on_event(const DependencyEvent& event) {
  return impl_->on_event(event);
}

void StartupCoordinator::begin_drain(
    std::chrono::steady_clock::time_point deadline) {
  std::lock_guard lock(impl_->mutex);
  impl_->begin_drain_locked(deadline);
  impl_->publish_locked();
}

void StartupCoordinator::set_publication_observer(
    PublicationObserver observer) {
  std::lock_guard lock(impl_->mutex);
  impl_->publication_observer = std::move(observer);
}

LifecycleSnapshot StartupCoordinator::snapshot() const {
  const auto immutable = immutable_snapshot();
  return *immutable;
}

std::shared_ptr<const LifecycleSnapshot>
StartupCoordinator::immutable_snapshot() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->published;
}

LifecycleWriteGate& StartupCoordinator::write_gate() noexcept {
  return *impl_->gate;
}

RetryStatus StartupCoordinator::retry_status(RetryTarget target) const {
  std::lock_guard lock(impl_->mutex);
  const auto& slot = impl_->retry_slots[index(target)];
  return RetryStatus{.attempt = slot.attempt,
                     .timer_scheduled = slot.retry_timer.has_value(),
                     .attempt_in_flight = slot.attempt_in_flight};
}

}  // namespace central
