#include "backpressure.hpp"
#include "command_router.hpp"
#include "engine.hpp"
#include "evm_signer.hpp"
#include "hyperliquid.hpp"
#include "hyperliquid_ws.hpp"
#include "signed_action.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
std::atomic<std::size_t> g_allocations{0};

[[nodiscard]] void* tracked_allocate(std::size_t size) {
  if (void* memory = std::malloc(size == 0U ? 1U : size)) {
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* tracked_aligned_allocate(std::size_t size,
                                             std::size_t alignment) {
  const auto requested = size == 0U ? 1U : size;
  const auto remainder = requested % alignment;
  if (remainder != 0U &&
      requested > std::numeric_limits<std::size_t>::max() -
                      (alignment - remainder)) {
    throw std::bad_alloc{};
  }
  const auto padded = remainder == 0U
                          ? requested
                          : requested + (alignment - remainder);
  if (void* memory = std::aligned_alloc(alignment, padded)) {
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}
}  // namespace

void* operator new(std::size_t size) { return tracked_allocate(size); }
void* operator new[](std::size_t size) { return tracked_allocate(size); }

void* operator new(std::size_t size, std::align_val_t alignment) {
  return tracked_aligned_allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return tracked_aligned_allocate(size, static_cast<std::size_t>(alignment));
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new[](size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size, alignment);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  try {
    return ::operator new[](size, alignment);
  } catch (...) {
    return nullptr;
  }
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::size_t,
                       std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::align_val_t,
                     const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::align_val_t,
                       const std::nothrow_t&) noexcept {
  std::free(memory);
}

namespace {
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;

constexpr central::ClientId kClientId = 1U;
constexpr std::string_view kToken = "engine-benchmark-token";
constexpr std::string_view kAuthRequest =
    R"({"op":"auth","token":"engine-benchmark-token"})";
constexpr std::string_view kPingRequest = R"({"op":"ping"})";
constexpr std::string_view kPrivateRequest = R"({"op":"private"})";
constexpr std::string_view kAuthResponse =
    R"({"ok":true,"event":"authenticated"})";
constexpr std::string_view kPingResponse = R"({"ok":true,"event":"pong"})";
constexpr std::string_view kPrivateResponse =
    R"({"ok":true,"event":"private-complete"})";
constexpr std::string_view kOrderCommand =
    R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})";
constexpr std::string_view kDummyAction =
    R"({"type":"dummy","num":100000000000})";
// Public deterministic fixture key used by the signer contract tests. It is not
// a credential and must never be used to fund or identify an account.
constexpr std::string_view kFixturePrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr std::size_t kDefaultMessages = 100'000U;
constexpr std::size_t kMaximumMessages = 1'000'000U;

struct Measurement {
  std::size_t messages{};
  double elapsed_seconds{};
  double throughput{};
  std::uint64_t p50{};
  std::uint64_t p95{};
  std::uint64_t p99{};
  std::size_t allocations{};
  bool valid{};
};

struct SinkState {
  std::string_view expected;
  std::size_t responses{0U};
  bool valid{true};
};

struct ResponseSink {
  SinkState* state{};

  void operator()(central::ClientId id, std::string_view response) const noexcept {
    if (id != kClientId || response != state->expected) state->valid = false;
    ++state->responses;
  }
};

[[nodiscard]] std::size_t parse_message_count(int argc, char** argv) {
  if (argc == 1) return kDefaultMessages;
  if (argc != 2) return 0U;

  const std::string_view value(argv[1]);
  std::size_t messages = 0U;
  const auto [end, error] = std::from_chars(
      value.data(), value.data() + value.size(), messages);
  if (error != std::errc{} || end != value.data() + value.size() ||
      messages == 0U || messages > kMaximumMessages) {
    return 0U;
  }
  return messages;
}

[[nodiscard]] std::uint64_t percentile(
    const std::vector<std::uint64_t>& sorted, std::size_t numerator) {
  const auto rank = (sorted.size() * numerator + 99U) / 100U;
  return sorted[rank == 0U ? 0U : rank - 1U];
}

template <typename Operation>
[[nodiscard]] Measurement measure(std::size_t messages, Operation&& operation) {
  std::vector<std::uint64_t> latencies(messages);
  bool valid = true;

  g_allocations.store(0U, std::memory_order_relaxed);
  const auto run_start = Clock::now();
  for (std::size_t index = 0U; index < messages; ++index) {
    const auto operation_start = Clock::now();
    bool operation_valid = false;
    try {
      operation_valid = operation(index);
    } catch (...) {
      operation_valid = false;
    }
    const auto operation_end = Clock::now();
    latencies[index] = static_cast<std::uint64_t>(
        std::chrono::duration_cast<Nanoseconds>(operation_end - operation_start)
            .count());
    valid = operation_valid && valid;
  }
  const auto run_end = Clock::now();
  const auto allocations = g_allocations.load(std::memory_order_relaxed);

  std::sort(latencies.begin(), latencies.end());
  const double elapsed_seconds =
      std::chrono::duration<double>(run_end - run_start).count();
  const double throughput = elapsed_seconds > 0.0
                                ? static_cast<double>(messages) / elapsed_seconds
                                : 0.0;
  return Measurement{messages,
                     elapsed_seconds,
                     throughput,
                     percentile(latencies, 50U),
                     percentile(latencies, 95U),
                     percentile(latencies, 99U),
                     allocations,
                     valid};
}

[[nodiscard]] central::EngineConfig engine_config(std::size_t messages) {
  central::EngineConfig config;
  config.messages_per_second = 1.0e12;
  config.burst = static_cast<double>(messages + 1U);
  config.shared_token = kToken;
  return config;
}

[[nodiscard]] Measurement benchmark_authentication(std::size_t messages) {
  SinkState state{kAuthResponse};
  central::Engine<ResponseSink> engine(engine_config(messages));
  engine.attach(kClientId, ResponseSink{&state});

  auto measurement = measure(messages, [&](std::size_t) {
    const auto before = state.responses;
    engine.receive(kClientId, kAuthRequest);
    return state.valid && state.responses == before + 1U;
  });
  measurement.valid = measurement.valid && state.responses == messages;
  engine.detach(kClientId);
  return measurement;
}

[[nodiscard]] Measurement benchmark_strict_command_parsing(
    std::size_t messages) {
  hyperliquid::CommandRouter router;
  return measure(messages, [&](std::size_t) {
    const auto routed = router.parse(kOrderCommand);
    return routed.has_value() &&
           routed->kind == hyperliquid::RoutedCommand::Kind::place_order &&
           routed->order() != nullptr && routed->order()->asset == 3 &&
           routed->order()->is_buy && routed->order()->price == "100.5" &&
           routed->order()->size == "2" &&
           routed->response == R"({"ok":true,"command":"place_order"})";
  });
}

[[nodiscard]] Measurement benchmark_signing_and_construction(
    std::size_t messages) {
  hyperliquid::Secp256k1ActionSigner signer(
      kFixturePrivateKey, hyperliquid::Secp256k1Network::mainnet);
  return measure(messages, [&](std::size_t index) {
    const auto nonce = static_cast<std::uint64_t>(index);
    const hyperliquid::SigningRequest request{kDummyAction, nonce,
                                               std::nullopt, std::nullopt};
    auto signature = signer.sign(request);
    if (!signature.has_value()) return false;
    auto action = hyperliquid::SignedAction::create(
        std::string(kDummyAction), nonce, std::move(*signature));
    return action.has_value() && action->nonce() == nonce &&
           action->action_json() == kDummyAction &&
           action->signature_json().find(R"("r":"0x)") !=
               std::string_view::npos;
  });
}

[[nodiscard]] Measurement benchmark_backpressure(std::size_t messages) {
  central::BackpressureController controller(
      1.0e12, static_cast<double>(messages + 1U), 1.0e12,
      static_cast<double>(messages + 1U), messages + 1U);
  return measure(messages, [&](std::size_t) {
    const auto admitted = controller.admit(kClientId);
    const bool released = admitted == central::AdmissionResult::accepted &&
                          controller.release();
    return released && controller.pending_size() == 0U;
  });
}

[[nodiscard]] Measurement benchmark_async_callback_delivery(
    std::size_t messages) {
  boost::asio::io_context io;
  SinkState state{kAuthResponse};
  std::size_t handler_calls = 0U;
  auto config = engine_config(messages + 1U);
  config.private_async_handler =
      [&](central::ClientId id, std::string_view request,
          central::EngineConfig::PrivateCompletion completion) {
        ++handler_calls;
        if (id != kClientId || request != kPrivateRequest) state.valid = false;
        boost::asio::post(
            io, [completion = std::move(completion)]() mutable {
              completion(std::string(kPrivateResponse));
            });
      };
  central::Engine<ResponseSink> engine(std::move(config));
  engine.attach(kClientId, ResponseSink{&state});
  engine.receive(kClientId, kAuthRequest);
  if (state.responses != 1U || !state.valid) state.valid = false;
  state.expected = kPrivateResponse;
  state.responses = 0U;

  auto measurement = measure(messages, [&](std::size_t) {
    const auto responses_before = state.responses;
    const auto handlers_before = handler_calls;
    io.restart();
    engine.receive(kClientId, kPrivateRequest);
    const bool deferred =
        state.responses == responses_before &&
        handler_calls == handlers_before + 1U;
    const auto driven = io.run_one();
    const auto extra = io.poll_one();
    return deferred && driven == 1U && extra == 0U && state.valid &&
           state.responses == responses_before + 1U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.responses == messages && handler_calls == messages;
  engine.detach(kClientId);
  return measurement;
}

struct WebSocketFixtureState {
  std::uint64_t expected_id{0U};
  std::size_t writes{0U};
  std::size_t callbacks{0U};
  bool valid{true};
};

[[nodiscard]] std::string_view response_for_id(
    std::uint64_t id, std::array<char, 64U>& storage) {
  constexpr std::string_view prefix = R"({"id":)";
  constexpr std::string_view suffix = R"(,"status":"ok"})";
  char* output = std::copy(prefix.begin(), prefix.end(), storage.data());
  const auto [number_end, error] =
      std::to_chars(output, storage.data() + storage.size(), id);
  if (error != std::errc{}) return {};
  output = std::copy(suffix.begin(), suffix.end(), number_end);
  return {storage.data(), static_cast<std::size_t>(output - storage.data())};
}

[[nodiscard]] bool envelope_has_id(std::string_view envelope,
                                   std::uint64_t id) {
  std::array<char, 64U> storage{};
  constexpr std::string_view prefix = R"({"method":"post","id":)";
  char* output = std::copy(prefix.begin(), prefix.end(), storage.data());
  const auto [number_end, error] =
      std::to_chars(output, storage.data() + storage.size(), id);
  if (error != std::errc{} || number_end == storage.data() + storage.size()) {
    return false;
  }
  *number_end = ',';
  const std::string_view expected(
      storage.data(), static_cast<std::size_t>(number_end + 1 - storage.data()));
  return envelope.starts_with(expected);
}

[[nodiscard]] Measurement benchmark_websocket_envelope_dispatch(
    std::size_t messages) {
  boost::asio::io_context io;
  WebSocketFixtureState state;
  constexpr std::size_t kGatewayBatchSize = 1'024U;
  const auto make_gateway = [&](std::uint64_t first_request_id) {
    hyperliquid::WebSocketConfig config;
    config.max_pending_requests = messages + 1U;
    config.max_tombstones = kGatewayBatchSize;
    config.first_request_id = first_request_id;
    config.automatic_reconnect = false;
    config.write_observer = [&state](std::uint64_t id,
                                     std::string_view envelope) {
      ++state.writes;
      if (id != state.expected_id || !envelope_has_id(envelope, id) ||
          envelope.find(kDummyAction) == std::string_view::npos ||
          envelope.find(R"("signature":"benchmark-signature")") ==
              std::string_view::npos) {
        state.valid = false;
      }
    };
    return std::make_unique<hyperliquid::HyperliquidWebSocketGateway>(
        io, std::move(config));
  };
  auto gateway = make_gateway(700U);
  const auto callback = [&state](hyperliquid::SubmitResult result) {
    ++state.callbacks;
    if (!result.ok()) state.valid = false;
  };

  auto measurement = measure(messages, [&](std::size_t index) {
    if (index != 0U && index % kGatewayBatchSize == 0U) {
      gateway->close();
      gateway = make_gateway(700U + static_cast<std::uint64_t>(index));
    }
    state.expected_id = 700U + static_cast<std::uint64_t>(index);
    const auto writes_before = state.writes;
    const auto callbacks_before = state.callbacks;
    io.restart();
    gateway->submit(std::string(kDummyAction), "benchmark-signature", callback);
    const bool queued =
        state.writes == writes_before && state.callbacks == callbacks_before;
    const auto dispatched = io.run_one();
    const bool written =
        dispatched == 1U && state.writes == writes_before + 1U &&
        state.callbacks == callbacks_before;

    std::array<char, 64U> response{};
    const auto handled =
        gateway->handle_response(response_for_id(state.expected_id, response));
    const auto drained = io.poll();
    return queued && written && state.valid && drained == 1U &&
           handled.status == hyperliquid::WebSocketResponseStatus::delivered &&
           handled.id == state.expected_id && handled.result.ok() &&
           state.callbacks == callbacks_before + 1U &&
           gateway->pending_size() == 0U &&
           gateway->pending_write_size() == 0U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.writes == messages &&
                      state.callbacks == messages &&
                      gateway->pending_size() == 0U &&
                      gateway->pending_write_size() == 0U;
  return measurement;
}

[[nodiscard]] Measurement benchmark_control_message_allocations(
    std::size_t messages) {
  SinkState state{kAuthResponse};
  central::Engine<ResponseSink> engine(engine_config(messages + 1U));
  engine.attach(kClientId, ResponseSink{&state});
  engine.receive(kClientId, kAuthRequest);
  if (state.responses != 1U || !state.valid) state.valid = false;
  state.expected = kPingResponse;
  state.responses = 0U;

  auto measurement = measure(messages, [&](std::size_t) {
    const auto before = state.responses;
    engine.receive(kClientId, kPingRequest);
    return state.valid && state.responses == before + 1U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.responses == messages;
  engine.detach(kClientId);
  return measurement;
}

[[nodiscard]] Measurement benchmark_private_order_allocations(
    std::size_t messages) {
  hyperliquid::CommandRouter router;
  hyperliquid::Secp256k1ActionSigner signer(
      kFixturePrivateKey, hyperliquid::Secp256k1Network::mainnet);
  return measure(messages, [&](std::size_t index) {
    const auto routed = router.parse(kOrderCommand);
    if (!routed.has_value() || routed->order() == nullptr) return false;

    std::string payload;
    if (hyperliquid::order_payload(*routed->order(), payload).has_value()) {
      return false;
    }
    const auto nonce = static_cast<std::uint64_t>(index);
    const hyperliquid::SigningRequest signing_request{
        payload, nonce, std::nullopt, std::nullopt};
    auto signature = signer.sign(signing_request);
    if (!signature.has_value()) return false;
    auto action = hyperliquid::SignedAction::create(
        std::move(payload), nonce, std::move(*signature));
    if (!action.has_value()) return false;
    const auto websocket = action->serialize_websocket(nonce + 1U);
    return action->action_json().find(R"("action":"order")") !=
               std::string_view::npos &&
           websocket.starts_with(R"({"method":"post","id":)") &&
           websocket.find(R"("action":"order")") != std::string::npos;
  });
}

void print_measurement(std::string_view scenario,
                       const Measurement& measurement) {
  std::cout << "scenario=" << scenario
            << " total_messages=" << measurement.messages
            << " latency_p50_ns=" << measurement.p50
            << " latency_p95_ns=" << measurement.p95
            << " latency_p99_ns=" << measurement.p99
            << " allocations_total=" << measurement.allocations
            << " allocations_per_operation="
            << static_cast<double>(measurement.allocations) /
                   static_cast<double>(measurement.messages)
            << " elapsed_seconds=" << measurement.elapsed_seconds
            << " throughput_operations_per_second=" << measurement.throughput
            << " valid=" << (measurement.valid ? 1 : 0) << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  const auto messages = parse_message_count(argc, argv);
  if (messages == 0U) {
    std::cerr << "usage: engine-benchmark [messages (1-1000000)]\n";
    return 2;
  }

  bool valid = true;
  const auto run = [&](std::string_view scenario, auto benchmark) {
    const auto measurement = benchmark(messages);
    print_measurement(scenario, measurement);
    valid = measurement.valid && valid;
  };

  run("authentication", benchmark_authentication);
  run("strict_command_parsing", benchmark_strict_command_parsing);
  run("secp256k1_signing_action_construction",
      benchmark_signing_and_construction);
  run("backpressure_admission_release", benchmark_backpressure);
  run("asynchronous_callback_delivery", benchmark_async_callback_delivery);
  run("websocket_envelope_write_dispatch_response",
      benchmark_websocket_envelope_dispatch);
  run("allocation_control_message", benchmark_control_message_allocations);
  run("allocation_private_order", benchmark_private_order_allocations);
  return valid ? 0 : 1;
}
