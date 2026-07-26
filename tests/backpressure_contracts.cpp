#include "backpressure.hpp"
#include "metrics.hpp"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using central::AdmissionResult;
using central::BackpressureConfig;
using central::BackpressureController;

BackpressureConfig config(double global_rate, double global_burst,
                          double account_rate, double account_burst,
                          std::size_t max_pending) {
  return BackpressureConfig{global_rate, global_burst, account_rate,
                            account_burst, max_pending};
}

void release_all(BackpressureController& controller, std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) assert(controller.release());
  assert(!controller.release());
  assert(controller.pending_size() == 0U);
}

void test_global_and_account_admission_are_distinct() {
  // A global limit is shared by distinct account keys.
  BackpressureController global_limited(config(0.0, 1.0, 0.0, 2.0, 4U));
  assert(global_limited.admit("acct-alpha") == AdmissionResult::accepted);
  assert(global_limited.admit("acct-bravo") ==
         AdmissionResult::global_rate_limited);
  assert(global_limited.pending_size() == 1U);
  release_all(global_limited, 1U);

  // An account limit applies only to the repeatedly admitted key.
  BackpressureController account_limited(config(0.0, 4.0, 0.0, 1.0, 4U));
  assert(account_limited.admit("acct-alpha") == AdmissionResult::accepted);
  assert(account_limited.admit("acct-alpha") ==
         AdmissionResult::account_rate_limited);
  assert(account_limited.admit("acct-bravo") == AdmissionResult::accepted);
  assert(account_limited.pending_size() == 2U);
  release_all(account_limited, 2U);
}

void test_per_key_limits_isolate_string_and_client_keys() {
  BackpressureController strings(config(0.0, 8.0, 0.0, 1.0, 8U));
  assert(strings.admit(std::string_view("acct-key")) ==
         AdmissionResult::accepted);
  assert(strings.admit(std::string_view("acct-key")) ==
         AdmissionResult::account_rate_limited);
  assert(strings.admit(std::string_view("other-key")) ==
         AdmissionResult::accepted);
  release_all(strings, 2U);

  // Client IDs are independent typed keys, including from a text key with the
  // same spelling.
  BackpressureController clients(config(0.0, 8.0, 0.0, 1.0, 8U));
  assert(clients.admit(std::uint64_t{7}) == AdmissionResult::accepted);
  assert(clients.admit(std::uint64_t{7}) ==
         AdmissionResult::account_rate_limited);
  assert(clients.admit(std::uint64_t{8}) == AdmissionResult::accepted);
  assert(clients.admit(std::string_view("7")) == AdmissionResult::accepted);
  release_all(clients, 3U);
}

void test_queue_full_does_not_consume_admission_and_release_reopens_it() {
  BackpressureController controller(config(0.0, 4.0, 0.0, 4.0, 1U));
  assert(controller.admit("acct-queue") == AdmissionResult::accepted);
  assert(controller.pending_size() == 1U);

  // Queue capacity is checked before either bucket, so the second request is
  // rejected as a queue overflow even though both buckets still have tokens.
  assert(controller.admit("acct-other") == AdmissionResult::queue_full);
  assert(controller.pending_size() == 1U);
  assert(controller.release());
  assert(controller.pending_size() == 0U);
  assert(controller.admit("acct-other") == AdmissionResult::accepted);
  assert(controller.release());
  assert(!controller.release());
}

void expect_invalid(BackpressureConfig invalid) {
  bool threw = false;
  try {
    BackpressureController controller(invalid);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  assert(threw);
}

void test_invalid_configuration_fails_closed() {
  const BackpressureConfig valid = config(0.0, 1.0, 0.0, 1.0, 1U);
  BackpressureController zero_rate(valid);
  assert(zero_rate.admit("zero-rate") == AdmissionResult::accepted);
  assert(zero_rate.release());

  auto invalid = valid;
  invalid.global_rate = -1.0;
  expect_invalid(invalid);
  invalid = valid;
  invalid.global_rate = std::numeric_limits<double>::quiet_NaN();
  expect_invalid(invalid);
  invalid = valid;
  invalid.global_rate = std::numeric_limits<double>::infinity();
  expect_invalid(invalid);
  invalid = valid;
  invalid.global_burst = 0.0;
  expect_invalid(invalid);
  invalid = valid;
  invalid.account_rate = -1.0;
  expect_invalid(invalid);
  invalid = valid;
  invalid.account_rate = std::numeric_limits<double>::quiet_NaN();
  expect_invalid(invalid);
  invalid = valid;
  invalid.account_burst = 0.0;
  expect_invalid(invalid);
  invalid = valid;
  invalid.max_pending = 0U;
  expect_invalid(invalid);
}

void test_concurrent_admission_is_bounded() {
  constexpr std::size_t worker_count = 64U;
  constexpr std::size_t pending_bound = 8U;
  BackpressureController controller(
      config(0.0, static_cast<double>(pending_bound), 0.0, 1.0,
             pending_bound));

  std::atomic<std::size_t> ready{0U};
  std::atomic<bool> start{false};
  std::atomic<std::size_t> accepted{0U};
  std::atomic<std::size_t> queue_full{0U};
  std::atomic<std::size_t> global_limited{0U};
  std::atomic<std::size_t> account_limited{0U};
  std::vector<std::thread> workers;
  workers.reserve(worker_count);
  for (std::size_t i = 0; i < worker_count; ++i) {
    workers.emplace_back([&, i] {
      ready.fetch_add(1U, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      const AdmissionResult result = controller.admit(
          static_cast<std::uint64_t>(1000U + i));
      switch (result) {
        case AdmissionResult::accepted:
          accepted.fetch_add(1U, std::memory_order_relaxed);
          break;
        case AdmissionResult::global_rate_limited:
          global_limited.fetch_add(1U, std::memory_order_relaxed);
          break;
        case AdmissionResult::account_rate_limited:
          account_limited.fetch_add(1U, std::memory_order_relaxed);
          break;
        case AdmissionResult::queue_full:
          queue_full.fetch_add(1U, std::memory_order_relaxed);
          break;
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != worker_count)
    std::this_thread::yield();
  start.store(true, std::memory_order_release);
  for (auto& worker : workers) worker.join();

  assert(accepted.load(std::memory_order_relaxed) == pending_bound);
  assert(controller.pending_size() == pending_bound);
  assert(account_limited.load(std::memory_order_relaxed) == 0U);
  assert(queue_full.load(std::memory_order_relaxed) +
             global_limited.load(std::memory_order_relaxed) ==
         worker_count - pending_bound);
  release_all(controller, pending_bound);
}

void test_metrics_expose_backpressure_outcomes() {
  central::Metrics metrics;
  metrics.record_backpressure_rejection(3U);
  metrics.backpressure_rejection();
  metrics.record_duplicate_request(2U);
  metrics.duplicate_request();
  metrics.record_malformed_request(4U);
  metrics.malformed_request();

  const auto snapshot = metrics.snapshot();
  assert(snapshot.backpressure_rejections == 4U);
  assert(snapshot.duplicate_requests == 3U);
  assert(snapshot.malformed_requests == 5U);

  const auto drained = metrics.snapshot_and_reset();
  assert(drained.backpressure_rejections == 4U);
  assert(drained.duplicate_requests == 3U);
  assert(drained.malformed_requests == 5U);
  const auto reset = metrics.snapshot();
  assert(reset.backpressure_rejections == 0U);
  assert(reset.duplicate_requests == 0U);
  assert(reset.malformed_requests == 0U);
}

}  // namespace

int main() {
  test_global_and_account_admission_are_distinct();
  test_per_key_limits_isolate_string_and_client_keys();
  test_queue_full_does_not_consume_admission_and_release_reopens_it();
  test_invalid_configuration_fails_closed();
  test_concurrent_admission_is_bounded();
  test_metrics_expose_backpressure_outcomes();
}
