#include "health.hpp"

#include <limits>
#include <string_view>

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

bool HealthState::transition(Lifecycle target) noexcept {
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
  return state_.load(std::memory_order_acquire);
}

bool HealthState::is_ready() const noexcept {
  return state() == Lifecycle::ready;
}

bool HealthState::is_live() const noexcept {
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
  return active_clients_.load(std::memory_order_relaxed);
}

std::uint64_t HealthState::pending_requests() const noexcept {
  return pending_requests_.load(std::memory_order_relaxed);
}

HealthState::Snapshot HealthState::snapshot() const noexcept {
  return Snapshot{state(), active_clients(), pending_requests()};
}

void HealthState::reset() noexcept {
  active_clients_.store(0, std::memory_order_relaxed);
  pending_requests_.store(0, std::memory_order_relaxed);
  state_.store(Lifecycle::starting, std::memory_order_release);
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

}  // namespace

std::string HealthState::live_json() const {
  const auto current = snapshot();
  std::string output;
  output.reserve(96);
  append_snapshot(output, current, "live", current.live());
  return output;
}

std::string HealthState::health_json() const { return live_json(); }

std::string HealthState::readiness_json() const {
  const auto current = snapshot();
  std::string output;
  output.reserve(96);
  append_snapshot(output, current, "ready", current.ready());
  return output;
}

}  // namespace central
