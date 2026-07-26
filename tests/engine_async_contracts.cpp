#include "engine.hpp"

#include <cassert>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using central::ClientId;
using central::Engine;
using central::EngineConfig;
using central::BackpressureConfig;
using central::BackpressureController;

using Send = std::function<void(ClientId, std::string_view)>;
using Completion = EngineConfig::PrivateCompletion;

std::shared_ptr<BackpressureController> one_slot_backpressure() {
  return std::make_shared<BackpressureController>(BackpressureConfig{
      .global_rate = 100.0,
      .global_burst = 10.0,
      .account_rate = 100.0,
      .account_burst = 10.0,
      .max_pending = 1U,
  });
}

EngineConfig base_config() {
  EngineConfig config;
  config.shared_token = "contract-token";
  config.messages_per_second = 1000.0;
  config.burst = 100.0;
  config.backpressure = one_slot_backpressure();
  return config;
}

void authenticate(Engine<Send>& engine, ClientId id) {
  engine.receive(id, R"({"op":"auth","token":"contract-token"})");
}

void test_delayed_completion_owns_response_and_releases_admission() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> delayed;
  config.private_async_handler = [&delayed](ClientId, std::string_view request,
                                             Completion completion) {
    assert(request == R"({"op":"private"})");
    (void)request;
    delayed = std::move(completion);
  };

  Engine<Send> engine(std::move(config));
  engine.attach(7U, Send{[&responses](ClientId, std::string_view response) {
    responses.emplace_back(response);
  }});
  authenticate(engine, 7U);
  assert(responses.size() == 1U);
  assert(responses.front() == R"({"ok":true,"event":"authenticated"})");

  engine.receive(7U, R"({"op":"private"})");
  assert(delayed.has_value());
  assert(backpressure->pending_size() == 1U);
  std::string response = R"({"ok":true,"event":"delayed"})";
  (*delayed)(response);
  response = "mutated-after-completion";
  assert(responses.size() == 2U);
  assert(responses.back() == R"({"ok":true,"event":"delayed"})");
  assert(backpressure->pending_size() == 0U);
}

void test_callback_reentrancy_can_receive_again() {
  auto config = base_config();
  config.backpressure.reset();
  std::vector<std::string> responses;
  std::unique_ptr<Engine<Send>> engine;
  config.private_async_handler = [](ClientId, std::string_view,
                                    Completion completion) {
    completion(R"({"ok":true,"event":"private-complete"})");
  };

  engine = std::make_unique<Engine<Send>>(std::move(config));
  engine->attach(9U, Send{[&responses, &engine](ClientId id,
                                                std::string_view response) {
    responses.emplace_back(response);
    if (response == R"({"ok":true,"event":"private-complete"})")
      engine->receive(id, R"({"op":"ping"})");
  }});
  authenticate(*engine, 9U);
  engine->receive(9U, R"({"op":"private"})");

  assert(responses.size() == 3U);
  assert(responses[1] == R"({"ok":true,"event":"private-complete"})");
  assert(responses[2] == R"({"ok":true,"event":"pong"})");
}

void test_duplicate_completion_is_suppressed() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> completion;
  std::size_t handler_calls = 0U;
  config.private_async_handler = [&completion, &handler_calls](
                                     ClientId, std::string_view,
                                     Completion done) {
    ++handler_calls;
    completion = std::move(done);
  };

  Engine<Send> engine(std::move(config));
  engine.attach(11U, Send{[&responses](ClientId, std::string_view response) {
    responses.emplace_back(response);
  }});
  authenticate(engine, 11U);
  engine.receive(11U, R"({"op":"private"})");
  assert(completion.has_value());
  assert(handler_calls == 1U);
  assert(backpressure->pending_size() == 1U);

  (*completion)(R"({"ok":true,"event":"once"})");
  (*completion)(R"({"ok":true,"event":"twice"})");
  assert(handler_calls == 1U);
  assert(responses.size() == 2U);
  assert(responses.back() == R"({"ok":true,"event":"once"})");
  assert(backpressure->pending_size() == 0U);
}


void test_backpressure_slot_is_held_until_async_completion() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> completion;
  config.private_async_handler = [&completion](ClientId, std::string_view,
                                                Completion done) {
    completion = std::move(done);
  };

  Engine<Send> engine(std::move(config));
  engine.attach(13U, Send{[&responses](ClientId, std::string_view response) {
    responses.emplace_back(response);
  }});
  authenticate(engine, 13U);
  engine.receive(13U, R"({"op":"private"})");
  assert(completion.has_value());
  assert(backpressure->pending_size() == 1U);

  engine.receive(13U, R"({"op":"private"})");
  assert(responses.back() == R"({"error":"queue_full"})");
  assert(backpressure->pending_size() == 1U);

  (*completion)(R"({"ok":true,"event":"first"})");
  assert(backpressure->pending_size() == 0U);
}

}  // namespace

int main() {
  test_delayed_completion_owns_response_and_releases_admission();
  test_callback_reentrancy_can_receive_again();
  test_duplicate_completion_is_suppressed();
  test_backpressure_slot_is_held_until_async_completion();
}
