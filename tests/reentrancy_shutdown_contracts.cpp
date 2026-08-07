#include "engine.hpp"

#include <cassert>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Sender = std::function<void(central::ClientId, std::string_view)>;

central::EngineConfig engine_config() {
  return {.messages_per_second = 1000.0, .burst = 32.0};
}

central::AuthenticatedConnection authentication(central::ClientId client_id) {
  auto principal = central::PrincipalId::parse("reentrancy/client");
  assert(principal.has_value());
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{100}};
  return {client_id, std::move(*principal), central::AuthMethod::bearer,
          "reentrancy-credential", authenticated_at,
          authenticated_at + std::chrono::hours{1}, true};
}

void test_callback_can_reenter_receive_and_detach() {
  central::Engine<Sender> engine(engine_config());
  constexpr central::ClientId client_id = 101;
  std::vector<std::string> original_responses;
  std::vector<std::string> replacement_responses;
  bool entered = false;

  engine.attach(
      authentication(client_id),
      [&](central::ClientId id, std::string_view response) {
        original_responses.emplace_back(response);
        if (entered) return;
        entered = true;

        // The callback is outside Engine's mutex, so both nested receive and
        // detach complete synchronously without waiting on another thread.
        engine.receive(id, R"({"op":"ping"})");
        engine.detach(id);
        engine.receive(id, R"({"op":"ping"})");
        engine.attach(
            authentication(client_id),
            [&](central::ClientId, std::string_view replacement) {
              replacement_responses.emplace_back(replacement);
            });
      });

  engine.receive(client_id, R"({"op":"ping"})");
  assert(entered);
  assert(original_responses.size() == 2U);
  assert(original_responses[0] == R"({"ok":true,"event":"pong"})");
  assert(original_responses[1] == R"({"ok":true,"event":"pong"})");
  assert(replacement_responses.empty());

  engine.receive(client_id, R"({"op":"ping"})");
  assert(replacement_responses.size() == 1U);
  assert(replacement_responses[0] == R"({"ok":true,"event":"pong"})");

  engine.detach(client_id);
  engine.receive(client_id, R"({"op":"ping"})");
  assert(original_responses.size() == 2U);
  assert(replacement_responses.size() == 1U);
}

void test_private_exception_returns_error_and_releases_admission() {
  auto backpressure = std::make_shared<central::BackpressureController>(
      central::BackpressureConfig{1000.0, 8.0, 1000.0, 8.0, 1U});
  auto config = engine_config();
  config.backpressure = backpressure;
  std::size_t handler_calls = 0U;
  config.private_async_handler =
      [&](const central::AuthenticatedConnection&, std::string_view,
          central::EngineConfig::PrivateCompletion) {
        ++handler_calls;
        throw std::runtime_error("upstream unavailable");
      };

  central::Engine<Sender> engine(std::move(config));
  constexpr central::ClientId client_id = 202;
  std::vector<std::string> responses;
  engine.attach(
      authentication(client_id),
      [&](central::ClientId, std::string_view response) {
        responses.emplace_back(response);
      });
  assert(backpressure->pending_size() == 0U);

  engine.receive(client_id, R"({"op":"private","id":"one"})");
  assert(handler_calls == 1U);
  assert(responses.empty());
  assert(backpressure->pending_size() == 0U);

  // A second request proves the accepted first admission was released even
  // though private_async_handler exited by throwing.
  engine.receive(client_id, R"({"op":"private","id":"two"})");
  assert(handler_calls == 2U);
  assert(responses.empty());
  assert(backpressure->pending_size() == 0U);
}

void test_repeated_attach_detach_does_not_retain_clients() {
  central::Engine<Sender> engine(engine_config());
  constexpr central::ClientId client_id = 303;
  std::size_t callback_calls = 0U;

  for (unsigned cycle = 0U; cycle < 64U; ++cycle) {
    auto marker = std::make_shared<unsigned>(cycle);
    const std::weak_ptr<unsigned> weak_marker = marker;
    engine.attach(
        authentication(client_id),
        [marker, &callback_calls](central::ClientId, std::string_view) {
          assert(marker);
          ++callback_calls;
        });

    engine.receive(client_id, R"({"op":"ping"})");
    assert(callback_calls == static_cast<std::size_t>(cycle) + 1U);

    engine.detach(client_id);
    marker.reset();
    assert(weak_marker.expired());

    engine.receive(client_id, R"({"op":"ping"})");
    assert(callback_calls == static_cast<std::size_t>(cycle) + 1U);
  }
}

}  // namespace

int main() {
  test_callback_can_reenter_receive_and_detach();
  test_private_exception_returns_error_and_releases_admission();
  test_repeated_attach_detach_does_not_retain_clients();
}
