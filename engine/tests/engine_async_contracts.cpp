#include "engine.hpp"

#include <cassert>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using central::AuthenticatedConnection;
using central::AuthMethod;
using central::BackpressureConfig;
using central::BackpressureController;
using central::ClientId;
using central::Engine;
using central::EngineConfig;
using central::PrincipalId;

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
  config.messages_per_second = 1000.0;
  config.burst = 100.0;
  config.backpressure = one_slot_backpressure();
  return config;
}

AuthenticatedConnection authentication(
    ClientId connection_id, std::string_view principal = "desk/alice") {
  auto parsed = PrincipalId::parse(principal);
  assert(parsed.has_value());
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{200}};
  return AuthenticatedConnection(
      connection_id, std::move(parsed.value()), AuthMethod::bearer,
      "credential-async", authenticated_at,
      authenticated_at + std::chrono::hours{1}, true);
}

hyperliquid::PersistedOrderOutcome accepted_outcome(std::string_view request_id) {
  auto principal = PrincipalId::parse("desk/alice");
  assert(principal.has_value());
  return {
      {
          hyperliquid::CanonicalOrderOutcome::accepted,
          hyperliquid::OutcomeSource::exchange_response,
          hyperliquid::OutcomeFailureCategory::none,
          hyperliquid::OutcomeReason::acknowledged,
          {std::move(*principal), std::string(request_id), "client-order", {},
           1U},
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

std::string accepted_response(std::string_view request_id) {
  return serialize_client_outcome(accepted_outcome(request_id));
}

void test_delayed_completion_owns_response_and_releases_admission() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> delayed;
  config.private_async_handler =
      [&delayed](const AuthenticatedConnection& authenticated,
                 std::string_view request, Completion completion) {
        assert(authenticated.principal_id.value() == "desk/alice");
        assert(authenticated.connection_id == 7U);
        assert(request == R"({"op":"private"})");
        delayed = std::move(completion);
      };

  Engine<Send> engine(std::move(config));
  engine.attach(
      authentication(7U),
      Send{[&responses](ClientId id, std::string_view response) {
        assert(id == 7U);
        responses.emplace_back(response);
      }});

  engine.receive(7U, R"({"op":"private"})");
  assert(delayed.has_value());
  assert(responses.empty());
  assert(backpressure->pending_size() == 1U);
  auto outcome = accepted_outcome("delayed");
  (*delayed)(std::move(outcome));
  assert(responses.size() == 1U);
  assert(responses.back() == accepted_response("delayed"));
  assert(backpressure->pending_size() == 0U);
}

void test_callback_reentrancy_can_receive_again() {
  auto config = base_config();
  config.backpressure.reset();
  std::vector<std::string> responses;
  std::unique_ptr<Engine<Send>> engine;
  config.private_async_handler =
      [](const AuthenticatedConnection& authenticated, std::string_view,
         Completion completion) {
        assert(authenticated.principal_id.value() == "desk/alice");
        completion(accepted_outcome("private-complete"));
      };

  engine = std::make_unique<Engine<Send>>(std::move(config));
  engine->attach(
      authentication(9U),
      Send{[&responses, &engine](ClientId id, std::string_view response) {
        responses.emplace_back(response);
        if (response == accepted_response("private-complete")) {
          engine->receive(id, R"({"op":"ping"})");
        }
      }});
  engine->receive(9U, R"({"op":"private"})");

  assert(responses.size() == 2U);
  assert(responses[0] == accepted_response("private-complete"));
  assert(responses[1] == R"({"ok":true,"event":"pong"})");
}

void test_duplicate_completion_is_suppressed() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> completion;
  std::size_t handler_calls = 0U;
  config.private_async_handler =
      [&completion, &handler_calls](
          const AuthenticatedConnection& authenticated, std::string_view,
          Completion done) {
        assert(authenticated.principal_id.value() == "desk/alice");
        ++handler_calls;
        completion = std::move(done);
      };

  Engine<Send> engine(std::move(config));
  engine.attach(
      authentication(11U),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(11U, R"({"op":"private"})");
  assert(completion.has_value());
  assert(handler_calls == 1U);
  assert(backpressure->pending_size() == 1U);

  (*completion)(accepted_outcome("once"));
  (*completion)(accepted_outcome("twice"));
  assert(handler_calls == 1U);
  assert(responses.size() == 1U);
  assert(responses.back() == accepted_response("once"));
  assert(backpressure->pending_size() == 0U);
}

void test_completion_then_throw_still_delivers_exactly_once() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  config.private_async_handler =
      [](const AuthenticatedConnection&, std::string_view,
         Completion completion) {
        completion(accepted_outcome("committed"));
        throw std::runtime_error("bearer-secret-must-not-escape");
      };

  Engine<Send> engine(std::move(config));
  engine.attach(
      authentication(12U),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(12U, R"({"op":"private"})");

  assert(responses ==
         std::vector<std::string>({accepted_response("committed")}));
  assert(responses.front().find("bearer-secret-must-not-escape") ==
         std::string::npos);
  assert(backpressure->pending_size() == 0U);
}

void test_throwing_handler_returns_secret_free_error_once() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  config.private_async_handler =
      [](const AuthenticatedConnection&, std::string_view, Completion) {
        throw std::runtime_error("credential=private-material");
      };

  Engine<Send> engine(std::move(config));
  engine.attach(
      authentication(13U),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(13U, R"({"op":"private"})");

  assert(responses.empty());
  assert(backpressure->pending_size() == 0U);
}

void test_backpressure_slot_is_held_until_async_completion() {
  auto config = base_config();
  auto backpressure = config.backpressure;
  std::vector<std::string> responses;
  std::optional<Completion> completion;
  config.private_async_handler =
      [&completion](const AuthenticatedConnection& authenticated,
                    std::string_view, Completion done) {
        assert(authenticated.principal_id.value() == "desk/alice");
        completion = std::move(done);
      };

  Engine<Send> engine(std::move(config));
  engine.attach(
      authentication(14U),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(14U, R"({"op":"private"})");
  assert(completion.has_value());
  assert(backpressure->pending_size() == 1U);

  engine.receive(14U, R"({"op":"private"})");
  assert(responses.back() == R"({"error":"queue_full"})");
  assert(backpressure->pending_size() == 1U);

  (*completion)(accepted_outcome("first"));
  assert(backpressure->pending_size() == 0U);
}

}  // namespace

int main() {
  test_delayed_completion_owns_response_and_releases_admission();
  test_callback_reentrancy_can_receive_again();
  test_duplicate_completion_is_suppressed();
  test_completion_then_throw_still_delivers_exactly_once();
  test_throwing_handler_returns_secret_free_error_once();
  test_backpressure_slot_is_held_until_async_completion();
}
