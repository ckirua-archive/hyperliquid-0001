#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace central {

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
    if (value < 0) {
      value = 0;
    }
    const auto nanoseconds = static_cast<std::uint64_t>(value);

    samples_.fetch_add(1, std::memory_order_relaxed);
    total_nanoseconds_.fetch_add(nanoseconds, std::memory_order_relaxed);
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
};

// Process-local instrumentation intended to be owned by an integration layer
// and passed by pointer/reference to request handlers. Increment methods do not
// allocate, lock, log, or perform I/O.
class Metrics {
 public:
  using Snapshot = MetricsSnapshot;

  Metrics() noexcept = default;
  Metrics(const Metrics&) = delete;
  Metrics& operator=(const Metrics&) = delete;

  void record_ingress_message(std::uint64_t count = 1) noexcept {
    ingress_messages_.fetch_add(count, std::memory_order_relaxed);
  }
  void ingress_message(std::uint64_t count = 1) noexcept {
    record_ingress_message(count);
  }

  void record_auth_failure(std::uint64_t count = 1) noexcept {
    auth_failures_.fetch_add(count, std::memory_order_relaxed);
  }
  void auth_failure(std::uint64_t count = 1) noexcept {
    record_auth_failure(count);
  }

  void record_rate_limit(std::uint64_t count = 1) noexcept {
    rate_limits_.fetch_add(count, std::memory_order_relaxed);
  }
  void rate_limit(std::uint64_t count = 1) noexcept { record_rate_limit(count); }
  void record_backpressure_rejection(std::uint64_t count = 1) noexcept {
    backpressure_rejections_.fetch_add(count, std::memory_order_relaxed);
  }
  void backpressure_rejection(std::uint64_t count = 1) noexcept {
    record_backpressure_rejection(count);
  }

  void record_duplicate_request(std::uint64_t count = 1) noexcept {
    duplicate_requests_.fetch_add(count, std::memory_order_relaxed);
  }
  void duplicate_request(std::uint64_t count = 1) noexcept {
    record_duplicate_request(count);
  }

  void record_malformed_request(std::uint64_t count = 1) noexcept {
    malformed_requests_.fetch_add(count, std::memory_order_relaxed);
  }
  void malformed_request(std::uint64_t count = 1) noexcept {
    record_malformed_request(count);
  }

  void record_upstream_request() noexcept {
    upstream_requests_.fetch_add(1, std::memory_order_relaxed);
  }

  void record_upstream_request(std::chrono::nanoseconds latency) noexcept {
    record_upstream_request();
    upstream_latency_.observe(latency);
  }

  template <typename Rep, typename Period>
  void record_upstream_request(
      std::chrono::duration<Rep, Period> latency) noexcept {
    record_upstream_request(
        std::chrono::duration_cast<std::chrono::nanoseconds>(latency));
  }

  void upstream_request() noexcept { record_upstream_request(); }

  template <typename Rep, typename Period>
  void upstream_request(std::chrono::duration<Rep, Period> latency) noexcept {
    record_upstream_request(latency);
  }

  void record_upstream_error(std::uint64_t count = 1) noexcept {
    upstream_errors_.fetch_add(count, std::memory_order_relaxed);
  }
  void upstream_error(std::uint64_t count = 1) noexcept {
    record_upstream_error(count);
  }

  void record_upstream_latency(std::chrono::nanoseconds latency) noexcept {
    upstream_latency_.observe(latency);
  }

  template <typename Rep, typename Period>
  void record_upstream_latency(
      std::chrono::duration<Rep, Period> latency) noexcept {
    upstream_latency_.observe(latency);
  }

  void client_connected(std::uint64_t count = 1) noexcept {
    active_clients_.fetch_add(count, std::memory_order_relaxed);
  }

  void client_disconnected(std::uint64_t count = 1) noexcept {
    auto current = active_clients_.load(std::memory_order_relaxed);
    while (count != 0 && current != 0) {
      const auto next = current < count ? 0 : current - count;
      if (active_clients_.compare_exchange_weak(
              current, next, std::memory_order_relaxed,
              std::memory_order_relaxed)) {
        return;
      }
    }
  }

  void record_active_client_connected(std::uint64_t count = 1) noexcept {
    client_connected(count);
  }
  void record_active_client_disconnected(std::uint64_t count = 1) noexcept {
    client_disconnected(count);
  }

  void record_queue_overflow(std::uint64_t count = 1) noexcept {
    queue_overflows_.fetch_add(count, std::memory_order_relaxed);
  }
  void queue_overflow(std::uint64_t count = 1) noexcept {
    record_queue_overflow(count);
  }

  [[nodiscard]] Snapshot snapshot() const noexcept {
    return Snapshot{
        ingress_messages_.load(std::memory_order_relaxed),
        auth_failures_.load(std::memory_order_relaxed),
        rate_limits_.load(std::memory_order_relaxed),
        upstream_requests_.load(std::memory_order_relaxed),
        upstream_errors_.load(std::memory_order_relaxed),
        active_clients_.load(std::memory_order_relaxed),
        queue_overflows_.load(std::memory_order_relaxed),
        upstream_latency_.snapshot(),
        backpressure_rejections_.load(std::memory_order_relaxed),
        duplicate_requests_.load(std::memory_order_relaxed),
        malformed_requests_.load(std::memory_order_relaxed)};
  }

  [[nodiscard]] Snapshot take_snapshot() const noexcept { return snapshot(); }

  void reset() noexcept {
    ingress_messages_.store(0, std::memory_order_relaxed);
    auth_failures_.store(0, std::memory_order_relaxed);
    rate_limits_.store(0, std::memory_order_relaxed);
    upstream_requests_.store(0, std::memory_order_relaxed);
    upstream_errors_.store(0, std::memory_order_relaxed);
    active_clients_.store(0, std::memory_order_relaxed);
    queue_overflows_.store(0, std::memory_order_relaxed);
    backpressure_rejections_.store(0, std::memory_order_relaxed);
    duplicate_requests_.store(0, std::memory_order_relaxed);
    malformed_requests_.store(0, std::memory_order_relaxed);
    upstream_latency_.reset();
  }

  [[nodiscard]] Snapshot snapshot_and_reset() noexcept {
    const auto result = snapshot();
    reset();
    return result;
  }

 private:
  std::atomic<std::uint64_t> ingress_messages_{0};
  std::atomic<std::uint64_t> auth_failures_{0};
  std::atomic<std::uint64_t> rate_limits_{0};
  std::atomic<std::uint64_t> upstream_requests_{0};
  std::atomic<std::uint64_t> upstream_errors_{0};
  std::atomic<std::uint64_t> active_clients_{0};
  std::atomic<std::uint64_t> queue_overflows_{0};
  std::atomic<std::uint64_t> backpressure_rejections_{0};
  std::atomic<std::uint64_t> duplicate_requests_{0};
  std::atomic<std::uint64_t> malformed_requests_{0};
  AtomicLatency upstream_latency_;
};

}  // namespace central
