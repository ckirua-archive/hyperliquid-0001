#include "engine.hpp"
#include <chrono>
#include <cassert>
#include <functional>
#include <string>
#include <string_view>
#include <vector>


namespace {

central::AuthenticatedConnection authentication(central::ClientId client_id) {
  auto principal = central::PrincipalId::parse("smoke/client");
  assert(principal.has_value());
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{100}};
  return {client_id, std::move(*principal), central::AuthMethod::bearer,
          "smoke-credential", authenticated_at,
          authenticated_at + std::chrono::hours{1}, true};
}

}  // namespace
int main() {
  using Sender = std::function<void(central::ClientId, std::string_view)>;

  // Authenticated admission still consumes a token, so a one-token bucket
  // rejects the second request deterministically.
  std::vector<std::string> responses;
  central::Engine<Sender> rate_limited(
      {.messages_per_second = 0.0, .burst = 1.0});
  rate_limited.attach(
      authentication(7),
      [&responses](central::ClientId, std::string_view value) {
        responses.emplace_back(value);
      });
  rate_limited.receive(7, R"({"op":"ping"})");
  assert(responses.back() == R"({"ok":true,"event":"pong"})");
  rate_limited.receive(7, R"({"op":"ping"})");
  assert(responses.back() == R"({"error":"rate_limited"})");

  // Object syntax is whitespace tolerant, including around separators.
  responses.clear();
  central::Engine<Sender> unrestricted(
      {.messages_per_second = 1000.0, .burst = 10.0});
  unrestricted.attach(
      authentication(7),
      [&responses](central::ClientId, std::string_view value) {
        responses.emplace_back(value);
      });
  unrestricted.receive(7, R"json({ "op" : "ping" })json");
  unrestricted.receive(7, R"json(
    { "op" : "private", "id" : "abc" }
  )json");
  assert(responses.size() == 2);
  assert(responses[0] == R"({"ok":true,"event":"pong"})");
  assert(responses[1] == R"({"error":"upstream_unconfigured"})");

  // Malformed requests receive the parser's explicit error, while a
  // well-formed operation name outside the public contract is classified
  // separately.
  unrestricted.receive(7, R"({ "op" : )");
  assert(responses.back() == R"({"error":"malformed_json"})");
  unrestricted.receive(7, R"({ "op" : "not-public" })");
  assert(responses.back() == R"({"error":"unknown_operation"})");

  // Attaching an existing id cannot replace its authenticated principal or
  // sender.
  std::vector<std::string> first_sender;
  std::vector<std::string> replacement_sender;
  central::Engine<Sender> replacement(
      {.messages_per_second = 1000.0, .burst = 10.0});
  replacement.attach(
      authentication(11),
      [&first_sender](central::ClientId, std::string_view value) {
        first_sender.emplace_back(value);
      });
  replacement.receive(11, R"({"op":"ping"})");
  replacement.attach(
      authentication(11),
      [&replacement_sender](central::ClientId, std::string_view value) {
        replacement_sender.emplace_back(value);
      });
  replacement.receive(11, R"({"op":"ping"})");
  assert(first_sender.size() == 2);
  assert(replacement_sender.empty());

  // Detaching a missing client is harmless and leaves no callback to invoke.
  std::vector<std::string> detached_sender;
  central::Engine<Sender> detachable(
      {.messages_per_second = 1000.0, .burst = 10.0});
  detachable.attach(
      authentication(13),
      [&detached_sender](central::ClientId, std::string_view value) {
        detached_sender.emplace_back(value);
      });
  detachable.detach(13);
  detachable.detach(13);
  detachable.receive(13, R"({"op":"ping"})");
  assert(detached_sender.empty());

  // Oversize input is rejected before normal request processing.
  std::vector<std::string> oversized_responses;
  central::Engine<Sender> size_limited(
      {.messages_per_second = 1000.0, .burst = 10.0});
  size_limited.attach(
      authentication(17),
      [&oversized_responses](central::ClientId, std::string_view value) {
        oversized_responses.emplace_back(value);
      });
  size_limited.receive(17, std::string(64 * 1024 + 1, 'x'));
  assert(oversized_responses.size() == 1);
  assert(oversized_responses[0] == R"({"error":"message_too_large"})");

  // A sender may synchronously call back into the engine.  The nested receive
  // is delivered, then detach removes the client for subsequent requests.
  std::vector<std::string> reentrant_responses;
  bool reentered = false;
  bool detached = false;
  central::Engine<Sender> reentrant(
      {.messages_per_second = 1000.0, .burst = 10.0});
  reentrant.attach(
      authentication(19), [&](central::ClientId id, std::string_view value) {
        reentrant_responses.emplace_back(value);
        if (!reentered) {
          reentered = true;
          reentrant.receive(id, R"({"op":"ping"})");
          reentrant.detach(id);
          detached = true;
        }
      });
  reentrant.receive(19, R"({"op":"ping"})");
  assert(detached);
  assert(reentrant_responses.size() == 2);
  assert(reentrant_responses[0] == R"({"ok":true,"event":"pong"})");
  assert(reentrant_responses[1] == R"({"ok":true,"event":"pong"})");
  reentrant.receive(19, R"({"op":"ping"})");
  assert(reentrant_responses.size() == 2);
}
