#include "engine.hpp"

#include <atomic>
#include <cstdlib>
#include <new>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
std::atomic<std::size_t> g_allocations{0};
}

void* operator new(std::size_t size) {
  if (void* memory = std::malloc(size == 0U ? 1U : size)) {
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;

constexpr central::ClientId kClientId = 1;
constexpr std::string_view kAuthRequest =
    R"({"op":"auth","token":"engine-benchmark-token"})";
constexpr std::string_view kPingRequest = R"({"op":"ping"})";
constexpr std::string_view kAuthResponse =
    R"({"ok":true,"event":"authenticated"})";
constexpr std::string_view kPingResponse = R"({"ok":true,"event":"pong"})";
constexpr std::size_t kDefaultMessages = 100'000;
constexpr std::size_t kMaximumMessages = 1'000'000;

struct MeasurementSink {
  std::vector<std::uint64_t>* latencies{};
  std::size_t* completed{};
  const Clock::time_point* started{};
  const std::string_view* expected_response{};
  bool* valid{};
  std::shared_ptr<central::BackpressureController> backpressure;

  void operator()(central::ClientId, std::string_view response) const noexcept {
    const auto finish = Clock::now();
    if (*completed >= latencies->size()) {
      *valid = false;
    } else {
      (*latencies)[*completed] = static_cast<std::uint64_t>(
          std::chrono::duration_cast<Nanoseconds>(finish - *started).count());
    }
    if (response != *expected_response) *valid = false;
    ++*completed;
    if (backpressure) static_cast<void>(backpressure->release());
  }
};

struct Measurement {
  std::size_t messages;
  double elapsed_seconds;
  double throughput;
  std::uint64_t p50;
  std::uint64_t p95;
  std::uint64_t p99;
  std::size_t allocations;
  bool valid;
};

std::size_t parse_message_count(int argc, char** argv) {
  if (argc == 1) return kDefaultMessages;
  if (argc != 2) return 0;

  const std::string_view value(argv[1]);
  std::size_t messages = 0;
  const auto [end, error] = std::from_chars(
      value.data(), value.data() + value.size(), messages);
  if (error != std::errc{} || end != value.data() + value.size() ||
      messages == 0 || messages > kMaximumMessages) {
    return 0;
  }
  return messages;
}

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted,
                         std::size_t numerator) {
  // The nearest-rank index is deterministic and avoids interpolation-induced
  // floating-point differences between benchmark runs.
  const auto index = ((sorted.size() - 1) * numerator) / 100;
  return sorted[index];
}

Measurement run_benchmark(std::size_t messages, bool use_backpressure) {
  std::vector<std::uint64_t> latencies(messages);
  std::size_t completed = 0;
  bool valid = true;
  Clock::time_point started{};
  std::string_view expected_response = kAuthResponse;
  std::shared_ptr<central::BackpressureController> backpressure;
  if (use_backpressure) {
    const auto capacity = messages == std::numeric_limits<std::size_t>::max()
        ? messages : messages + 1;
    backpressure = std::make_shared<central::BackpressureController>(
        1.0e12, static_cast<double>(capacity), 1.0e12,
        static_cast<double>(capacity), capacity);
  }

  central::EngineConfig config;
  config.messages_per_second = 1.0e12;
  config.burst = static_cast<double>(messages + 1);
  config.shared_token = "engine-benchmark-token";
  config.backpressure = backpressure;
  central::Engine<MeasurementSink> engine(std::move(config));

  MeasurementSink sink{&latencies, &completed, &started, &expected_response,
                       &valid, backpressure};
  engine.attach(kClientId, sink);

  started = Clock::now();
  engine.receive(kClientId, kAuthRequest);
  if (!valid || completed != 1) valid = false;

  completed = 0;
  expected_response = kPingResponse;
  g_allocations.store(0U, std::memory_order_relaxed);
  const auto run_start = Clock::now();
  for (std::size_t index = 0; index < messages; ++index) {
    started = Clock::now();
    engine.receive(kClientId, kPingRequest);
  }
  const auto run_end = Clock::now();
  engine.detach(kClientId);

  if (completed != messages) valid = false;
  const auto allocations = g_allocations.load(std::memory_order_relaxed);
  if (allocations != 0U) valid = false;
  std::sort(latencies.begin(), latencies.end());
  const auto elapsed = run_end - run_start;
  const double elapsed_seconds =
      std::chrono::duration<double>(elapsed).count();
  const double throughput = elapsed_seconds > 0.0
      ? static_cast<double>(messages) / elapsed_seconds : 0.0;
  return {messages, elapsed_seconds, throughput,
          percentile(latencies, 50), percentile(latencies, 95),
          percentile(latencies, 99), allocations, valid};
}

void print_measurement(std::string_view configuration,
                       const Measurement& measurement) {
  std::cout << "configuration=" << configuration << '\n'
            << "total_messages=" << measurement.messages << '\n'
            << "elapsed_seconds=" << measurement.elapsed_seconds << '\n'
            << "throughput_messages_per_second=" << measurement.throughput
            << '\n'
            << "latency_p50_ns=" << measurement.p50 << '\n'
            << "latency_p95_ns=" << measurement.p95 << '\n'
            << "latency_p99_ns=" << measurement.p99 << '\n'
            << "allocations_total=" << measurement.allocations << '\n'
            << "allocations_per_message="
            << static_cast<double>(measurement.allocations) /
                   static_cast<double>(measurement.messages) << '\n'
            << "valid=" << (measurement.valid ? 1 : 0) << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  const auto messages = parse_message_count(argc, argv);
  if (messages == 0) {
    std::cerr << "usage: engine-benchmark [messages (1-1000000)]\n";
    return 2;
  }

  const auto baseline = run_benchmark(messages, false);
  const auto backpressure = run_benchmark(messages, true);
  print_measurement("baseline", baseline);
  print_measurement("backpressure", backpressure);
  return baseline.valid && backpressure.valid ? 0 : 1;
}
