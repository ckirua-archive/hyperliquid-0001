#include "backpressure.hpp"
#include "engine.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using central::BackpressureController;
using central::ClientId;
using central::Engine;
using central::EngineConfig;

constexpr std::size_t kWorkers = 4;
constexpr std::size_t kClients = 16;
constexpr std::size_t kRequestsPerClient = 10;
constexpr std::uint64_t kSeed = 0x4d59535452455354ULL;

struct ClientState {
  std::mutex mutex;
  std::vector<std::string> expected;
  std::size_t received{0};
  bool detached{true};
};

[[nodiscard]] std::uint64_t mix(std::uint64_t value) noexcept {
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31U);
}

[[nodiscard]] bool is_private(ClientId client, std::size_t ordinal) noexcept {
  if (ordinal == 0U) return true;
  if (ordinal == 1U) return false;
  return (mix(kSeed + client * 131U + ordinal * 17U) & 3U) == 0U;
}

[[nodiscard]] std::string request_id(ClientId client, std::size_t ordinal) {
  return "client-" + std::to_string(client) + "-request-" +
         std::to_string(ordinal);
}

[[nodiscard]] central::AuthenticatedConnection authentication(ClientId client) {
  auto principal =
      central::PrincipalId::parse("stress/client-" + std::to_string(client));
  assert(principal.has_value());
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{100}};
  return {client, std::move(*principal), central::AuthMethod::bearer,
          "stress-credential", authenticated_at,
          authenticated_at + std::chrono::hours{1}, true};
}

[[nodiscard]] hyperliquid::PersistedOrderOutcome private_outcome(
    const central::AuthenticatedConnection& authentication,
    std::string_view id) {
  return {
      {
          hyperliquid::CanonicalOrderOutcome::accepted,
          hyperliquid::OutcomeSource::exchange_response,
          hyperliquid::OutcomeFailureCategory::none,
          hyperliquid::OutcomeReason::acknowledged,
          {authentication.principal_id, std::string(id), std::string(id), {},
           authentication.connection_id + 1U},
          {},
          {},
          hyperliquid::SubmissionPhase::awaiting_reply,
          false,
          false,
          false,
      },
      1U,
      {},
  };
}

[[nodiscard]] std::string private_response(ClientId client,
                                           std::string_view id) {
  return serialize_client_outcome(private_outcome(authentication(client), id));
}

using Sender = std::function<void(ClientId, std::string_view)>;

[[nodiscard]] Sender make_sender(ClientId expected_id, ClientState* state,
                                 std::atomic<bool>* failed) {
  return [expected_id, state, failed](ClientId id, std::string_view response) {
    std::scoped_lock lock(state->mutex);
    if (id != expected_id || state->detached ||
        state->received >= state->expected.size() ||
        state->expected[state->received] != response) {
      failed->store(true, std::memory_order_relaxed);
      return;
    }
    ++state->received;
  };
}

}  // namespace

int main() {
  std::array<ClientState, kClients> states;
  std::array<std::array<std::string, kRequestsPerClient>, kClients> requests;
  std::size_t expected_private_calls = 0;

  for (std::size_t client = 0; client < kClients; ++client) {
    ClientState& state = states[client];
    state.detached = false;
    for (std::size_t ordinal = 0; ordinal < kRequestsPerClient; ++ordinal) {
      const bool private_request = is_private(client, ordinal);
      const std::string id = request_id(client, ordinal);
      requests[client][ordinal] =
          private_request
              ? "{\"op\":\"private\",\"id\":\"" + id + "\"}"
              : "{\"op\":\"ping\",\"id\":\"" + id + "\"}";
      if (private_request) {
        state.expected.push_back(private_response(client, id));
        ++expected_private_calls;
      } else {
        state.expected.emplace_back(R"({"ok":true,"event":"pong"})");
      }
    }
    // This response is produced only after the same ID is attached again with
    // a freshly authenticated principal.
    state.expected.emplace_back(R"({"ok":true,"event":"pong"})");
  }

  std::atomic<bool> failed{false};
  std::atomic<std::size_t> private_calls{0};
  auto backpressure = std::make_shared<BackpressureController>(
      BackpressureController::Config{
          1.0e9, 4096.0, 1.0e9, 4096.0, kWorkers * kClients});

  EngineConfig config;
  config.messages_per_second = 1.0e9;
  config.burst = 4096.0;
  config.backpressure = backpressure;
  config.private_async_handler =
      [&private_calls](const central::AuthenticatedConnection& authentication,
                       std::string_view message,
                       EngineConfig::PrivateCompletion completion) {
        constexpr std::string_view operation = "\"op\":\"private\"";
        constexpr std::string_view marker = "\"id\":\"";
        if (message.find(operation) == std::string_view::npos) return;
        const std::size_t marker_position = message.find(marker);
        if (marker_position == std::string_view::npos) return;
        const std::size_t id_start = marker_position + marker.size();
        const std::size_t id_end = message.find('"', id_start);
        if (id_end == std::string_view::npos || id_end == id_start) return;
        private_calls.fetch_add(1, std::memory_order_relaxed);
        completion(private_outcome(authentication,
                                   message.substr(id_start, id_end - id_start)));
      };

  Engine<Sender> engine(std::move(config));
  std::barrier phase(static_cast<std::ptrdiff_t>(kWorkers + 1));
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);

  for (std::size_t worker = 0; worker < kWorkers; ++worker) {
    workers.emplace_back([&, worker] {
      for (std::size_t client = worker; client < kClients;
           client += kWorkers) {
        const auto id = static_cast<ClientId>(client);
        engine.attach(authentication(id),
                      make_sender(id, &states[client], &failed));
      }
      phase.arrive_and_wait();

      for (std::size_t client = worker; client < kClients;
           client += kWorkers) {
        const ClientId id = static_cast<ClientId>(client);
        for (const std::string& request : requests[client]) {
          engine.receive(id, request);
        }
      }
      phase.arrive_and_wait();

      for (std::size_t client = worker; client < kClients;
           client += kWorkers) {
        const ClientId id = static_cast<ClientId>(client);
        engine.detach(id);
        {
          std::scoped_lock lock(states[client].mutex);
          states[client].detached = true;
        }
        // A removed client must not retain a sender or principal.
        engine.receive(id, R"({"op":"ping"})");
      }
      phase.arrive_and_wait();

      for (std::size_t client = worker; client < kClients;
           client += kWorkers) {
        const ClientId id = static_cast<ClientId>(client);
        engine.attach(authentication(id),
                      make_sender(id, &states[client], &failed));
        {
          std::scoped_lock lock(states[client].mutex);
          states[client].detached = false;
        }
        engine.receive(id, R"({"op":"ping"})");
      }
      phase.arrive_and_wait();

      for (std::size_t client = worker; client < kClients;
           client += kWorkers) {
        const ClientId id = static_cast<ClientId>(client);
        engine.detach(id);
        {
          std::scoped_lock lock(states[client].mutex);
          states[client].detached = true;
        }
        engine.receive(id, R"({"op":"ping"})");
      }
      phase.arrive_and_wait();
    });
  }

  // Main participates in each phase so every concurrent transition has a
  // deterministic boundary without using a sleep or a timing assumption.
  for (int phase_number = 0; phase_number < 5; ++phase_number) {
    phase.arrive_and_wait();
  }

  bool state_ok = true;
  for (ClientState& state : states) {
    std::scoped_lock lock(state.mutex);
    state_ok = state_ok && state.detached && state.received == state.expected.size();
  }
  state_ok = state_ok &&
             private_calls.load(std::memory_order_relaxed) == expected_private_calls &&
             backpressure->pending_size() == 0U;

  for (std::thread& worker : workers) worker.join();

  assert(!failed.load(std::memory_order_relaxed));
  assert(state_ok);
  if (failed.load(std::memory_order_relaxed) || !state_ok) return 1;
  return 0;
}
