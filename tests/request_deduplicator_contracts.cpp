#include "request_deduplicator.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <thread>
#include <vector>

namespace {

using hyperliquid::RequestDeduplicator;
using hyperliquid::LegacyRequestKey;
using hyperliquid::Reservation;

void test_reserve_lifecycle_and_release() {
  RequestDeduplicator deduplicator(2, std::chrono::seconds(1));
  const LegacyRequestKey key{17, "client-request-1"};

  assert(deduplicator.max_entries() == 2U);
  assert(deduplicator.size() == 0U);
  assert(deduplicator.reserve(key) == Reservation::reserved);
  assert(deduplicator.size() == 1U);
  assert(deduplicator.reserve(key) == Reservation::in_flight);

  deduplicator.complete(key);
  assert(deduplicator.reserve(key) == Reservation::completed);
  assert(deduplicator.size() == 1U);

  // Completion is idempotent, and release removes the completed marker too.
  deduplicator.complete(key);
  deduplicator.release(key);
  assert(deduplicator.size() == 0U);
  assert(deduplicator.reserve(key) == Reservation::reserved);

  deduplicator.release(999U, "unknown-request");
  assert(deduplicator.size() == 1U);
}

void test_capacity_exhaustion_is_bounded_and_release_reopens_capacity() {
  RequestDeduplicator deduplicator(1, std::chrono::seconds(1));
  const LegacyRequestKey first{1, "first"};
  const LegacyRequestKey second{2, "second"};

  assert(deduplicator.reserve(first) == Reservation::reserved);
  assert(deduplicator.reserve(second) == Reservation::capacity_exhausted);
  assert(deduplicator.size() == 1U);
  assert(deduplicator.reserve(first) == Reservation::in_flight);

  deduplicator.release(first);
  assert(deduplicator.size() == 0U);
  assert(deduplicator.reserve(second) == Reservation::reserved);
  assert(deduplicator.size() == 1U);
}

void test_completed_entries_expire_after_short_ttl() {
  constexpr auto ttl = std::chrono::milliseconds(5);
  RequestDeduplicator deduplicator(1, ttl);
  const LegacyRequestKey key{42, "expires"};

  assert(deduplicator.reserve(key) == Reservation::reserved);
  deduplicator.complete(key);
  assert(deduplicator.reserve(key) == Reservation::completed);
  assert(deduplicator.purge_expired() == 0U);

  // The duration is intentionally short, while sleeping for a multiple of it
  // makes expiry deterministic without relying on an implementation timestamp.
  std::this_thread::sleep_for(ttl * 4);
  // Reserve purges an expired completed marker before checking capacity.
  assert(deduplicator.reserve(key) == Reservation::reserved);
  assert(deduplicator.size() == 1U);
  deduplicator.complete(key);
  std::this_thread::sleep_for(ttl * 4);
  assert(deduplicator.purge_expired() == 1U);
  assert(deduplicator.size() == 0U);
  assert(deduplicator.reserve(key) == Reservation::reserved);
}

void test_in_flight_entries_do_not_expire() {
  constexpr auto ttl = std::chrono::milliseconds(5);
  RequestDeduplicator deduplicator(1, ttl);
  const LegacyRequestKey key{43, "still-in-flight"};

  assert(deduplicator.reserve(key) == Reservation::reserved);
  std::this_thread::sleep_for(ttl * 4);

  assert(deduplicator.purge_expired() == 0U);
  assert(deduplicator.reserve(key) == Reservation::in_flight);
  assert(deduplicator.size() == 1U);
}

void test_same_key_reservation_is_atomic_under_concurrency() {
  constexpr std::size_t worker_count = 16U;
  RequestDeduplicator deduplicator(worker_count, std::chrono::seconds(1));
  const LegacyRequestKey key{7, "concurrent-request"};
  std::array<Reservation, worker_count> results{};
  std::vector<std::thread> workers;
  workers.reserve(worker_count);

  std::atomic<std::size_t> ready{0U};
  std::atomic<bool> start{false};
  for (std::size_t index = 0; index < worker_count; ++index) {
    workers.emplace_back([&, index] {
      ready.fetch_add(1U, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      results[index] = deduplicator.reserve(key);
    });
  }

  while (ready.load(std::memory_order_acquire) != worker_count) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);

  for (auto& worker : workers) worker.join();

  std::size_t reserved_count = 0U;
  std::size_t in_flight_count = 0U;
  for (const Reservation result : results) {
    if (result == Reservation::reserved) {
      ++reserved_count;
    } else if (result == Reservation::in_flight) {
      ++in_flight_count;
    }
  }
  assert(reserved_count == 1U);
  assert(in_flight_count == worker_count - 1U);
  assert(deduplicator.size() == 1U);
}

}  // namespace

int main() {
  test_reserve_lifecycle_and_release();
  test_capacity_exhaustion_is_bounded_and_release_reopens_capacity();
  test_completed_entries_expire_after_short_ttl();
  test_in_flight_entries_do_not_expire();
  test_same_key_reservation_is_atomic_under_concurrency();
}
