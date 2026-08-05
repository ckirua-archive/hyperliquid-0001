#pragma once

#include "startup_lifecycle.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace central {

// Lifecycle values are ordered deliberately: a larger value is a later point
// in the process lifecycle. HealthState permits only forward transitions;
// reset() is the explicit exception.
enum class HealthLifecycle : std::uint8_t {
  starting = 0,
  ready = 1,
  draining = 2,
  stopped = 3,
};

using HealthStatus = HealthLifecycle;

[[nodiscard]] std::string_view to_string(HealthLifecycle state) noexcept;

struct HealthSnapshot {
  HealthLifecycle state{HealthLifecycle::starting};
  std::uint64_t active_clients{0};
  std::uint64_t pending_requests{0};

  [[nodiscard]] bool ready() const noexcept {
    return state == HealthLifecycle::ready;
  }
  [[nodiscard]] bool live() const noexcept {
    return state != HealthLifecycle::stopped;
  }
  [[nodiscard]] bool is_ready() const noexcept { return ready(); }
  [[nodiscard]] bool is_live() const noexcept { return live(); }
};

class HealthState final {
 public:
  using Lifecycle = HealthLifecycle;
  using State = HealthLifecycle;
  using Snapshot = HealthSnapshot;
  using ImmutableLifecycleSnapshot =
      std::shared_ptr<const LifecycleSnapshot>;

  static constexpr std::size_t max_json_size = 4096U;

  explicit HealthState(ImmutableLifecycleSnapshot snapshot) noexcept;

  HealthState() noexcept = default;
  HealthState(const HealthState&) = delete;
  HealthState& operator=(const HealthState&) = delete;
  HealthState(HealthState&&) = delete;
  HealthState& operator=(HealthState&&) = delete;

  // A transition is accepted when target is the current state (idempotence) or
  // is later in the lifecycle. Backward transitions require reset().
  [[nodiscard]] bool transition(Lifecycle target) noexcept;
  [[nodiscard]] bool transition_to(Lifecycle target) noexcept {
    return transition(target);
  }
  [[nodiscard]] bool set_state(Lifecycle target) noexcept {
    return transition(target);
  }

  [[nodiscard]] Lifecycle state() const noexcept;
  [[nodiscard]] Lifecycle lifecycle() const noexcept { return state(); }

  [[nodiscard]] bool is_ready() const noexcept;
  [[nodiscard]] bool ready() const noexcept { return is_ready(); }
  [[nodiscard]] bool is_live() const noexcept;
  [[nodiscard]] bool live() const noexcept { return is_live(); }

  bool mark_ready() noexcept { return transition(Lifecycle::ready); }
  bool start_draining() noexcept { return transition(Lifecycle::draining); }
  bool mark_draining() noexcept { return start_draining(); }
  bool mark_stopped() noexcept { return transition(Lifecycle::stopped); }
  bool stop() noexcept { return mark_stopped(); }

  // Counter updates are saturating: disconnecting/completing an absent item is
  // harmless, and an overflowing increment cannot wrap into a small value.
  void client_connected(std::uint64_t count = 1) noexcept;
  void client_disconnected(std::uint64_t count = 1) noexcept;
  void request_started(std::uint64_t count = 1) noexcept;
  void request_completed(std::uint64_t count = 1) noexcept;

  void increment_active_clients(std::uint64_t count = 1) noexcept {
    client_connected(count);
  }
  void decrement_active_clients(std::uint64_t count = 1) noexcept {
    client_disconnected(count);
  }
  void increment_pending_requests(std::uint64_t count = 1) noexcept {
    request_started(count);
  }
  void decrement_pending_requests(std::uint64_t count = 1) noexcept {
    request_completed(count);
  }

  [[nodiscard]] std::uint64_t active_clients() const noexcept;
  [[nodiscard]] std::uint64_t pending_requests() const noexcept;

  [[nodiscard]] Snapshot snapshot() const noexcept;
  [[nodiscard]] Snapshot take_snapshot() const noexcept { return snapshot(); }

  // Atomically installs one immutable coordinator publication. Publications
  // from an older lifecycle, transport, snapshot, fence, or publication
  // sequence are rejected so health can never regress to stale dependency
  // state. Once installed, readiness/liveness and JSON consume this snapshot;
  // the legacy lifecycle API remains available for the loopback server until
  // runtime wiring cuts over.
  [[nodiscard]] bool publish_lifecycle_snapshot(
      ImmutableLifecycleSnapshot snapshot) noexcept;
  [[nodiscard]] ImmutableLifecycleSnapshot lifecycle_snapshot() const
      noexcept;
  [[nodiscard]] bool lifecycle_managed() const noexcept;

  // Resets lifecycle and counters to a fresh starting state. This is the only
  // operation that permits a backward lifecycle transition.
  void reset() noexcept;

  // Responses are built from one captured snapshot and use a fixed key order.
  // Lifecycle-managed responses contain only closed enum names, aggregate
  // counts, generation, and derived dependency conditions; account and fence
  // values, credentials, request identities, and raw failures are never kept.
  [[nodiscard]] std::string health_json() const;
  [[nodiscard]] std::string readiness_json() const;
  [[nodiscard]] std::string health_response() const { return health_json(); }
  [[nodiscard]] std::string readiness_response() const { return readiness_json(); }
  [[nodiscard]] std::string health() const { return health_json(); }
  [[nodiscard]] std::string live_json() const;
  [[nodiscard]] std::string liveness_json() const { return live_json(); }
  [[nodiscard]] std::string readiness() const { return readiness_json(); }

 private:
  static void increment(std::atomic<std::uint64_t>& value,
                        std::uint64_t count) noexcept;
  static void decrement(std::atomic<std::uint64_t>& value,
                        std::uint64_t count) noexcept;

  std::atomic<Lifecycle> state_{Lifecycle::starting};
  std::atomic<std::uint64_t> active_clients_{0};
  std::atomic<std::uint64_t> pending_requests_{0};
  std::atomic<std::shared_ptr<const LifecycleSnapshot>> lifecycle_snapshot_;
};

}  // namespace central
