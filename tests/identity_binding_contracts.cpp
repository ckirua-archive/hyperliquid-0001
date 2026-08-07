#include "engine.hpp"
#include "evm_signer.hpp"

#include <cassert>
#include <chrono>
#include <cctype>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <type_traits>
#include <vector>

namespace {

using central::AuthenticatedConnection;
using central::AuthMethod;
using central::ClientId;
using central::Engine;
using central::EngineConfig;
using central::PrincipalId;
using hyperliquid::Secp256k1ActionSigner;
using hyperliquid::Secp256k1Network;

using Send = std::function<void(ClientId, std::string_view)>;
static_assert(
    !std::is_assignable_v<AuthenticatedConnection&,
                          const AuthenticatedConnection&>);
static_assert(!std::is_convertible_v<ClientId, PrincipalId>);


constexpr std::string_view kPrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr std::string_view kExpectedAddress =
    "0x14791697260e4c9a71f18484c9f997b308e59325";
constexpr std::string_view kConfiguredAddress =
    "0X14791697260E4C9A71F18484C9F997B308E59325";

[[nodiscard]] bool equal_case_insensitive(std::string_view left,
                                          std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t index = 0; index < left.size(); ++index) {
    const auto left_character = static_cast<unsigned char>(left[index]);
    const auto right_character = static_cast<unsigned char>(right[index]);
    if (std::tolower(left_character) != std::tolower(right_character)) {
      return false;
    }
  }
  return true;
}

AuthenticatedConnection authenticated_connection(
    ClientId connection_id, std::string_view principal,
    bool can_submit_orders = true,
    AuthMethod method = AuthMethod::proxy_mtls) {
  auto parsed = PrincipalId::parse(principal);
  assert(parsed.has_value());
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{100}};
  return AuthenticatedConnection(
      connection_id, std::move(parsed.value()), method, "credential-1",
      authenticated_at, authenticated_at + std::chrono::hours{1},
      can_submit_orders);
}

hyperliquid::PersistedOrderOutcome accepted_outcome() {
  auto principal = PrincipalId::parse("desk/alice");
  assert(principal.has_value());
  return {
      {
          hyperliquid::CanonicalOrderOutcome::accepted,
          hyperliquid::OutcomeSource::exchange_response,
          hyperliquid::OutcomeFailureCategory::none,
          hyperliquid::OutcomeReason::acknowledged,
          {std::move(*principal), "request-1", "client-order-1", {}, 1U},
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

std::string accepted_response() {
  return serialize_client_outcome(accepted_outcome());
}

EngineConfig principal_config(
    std::vector<std::string>* observed_principals,
    std::vector<ClientId>* observed_connection_ids,
    std::size_t* handler_calls = nullptr) {
  EngineConfig config;
  config.messages_per_second = 1000.0;
  config.burst = 100.0;
  config.private_async_handler =
      [observed_principals, observed_connection_ids, handler_calls](
          const AuthenticatedConnection& authentication,
          std::string_view request, EngineConfig::PrivateCompletion complete) {
        assert(request == R"({"op":"private"})");
        if (handler_calls != nullptr) ++*handler_calls;
        observed_principals->emplace_back(
            authentication.principal_id.value());
        observed_connection_ids->push_back(authentication.connection_id);
        complete(accepted_outcome());
      };
  return config;
}

void test_private_key_binds_to_canonical_agent_address() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);

  const std::string derived_address = signer.address();
  assert(derived_address == kExpectedAddress);
  assert(derived_address.size() == 42U);
  assert(derived_address[0] == '0');
  assert(derived_address[1] == 'x');
}

void test_configured_address_comparison_is_case_insensitive() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);

  const std::string derived_address = signer.address();
  assert(equal_case_insensitive(derived_address, kConfiguredAddress));
  assert(equal_case_insensitive(kConfiguredAddress, derived_address));
  assert(!equal_case_insensitive(
      derived_address,
      "0X14791697260E4C9A71F18484C9F997B308E59324"));
}

void test_reconnect_keeps_principal_ownership_not_connection_identity() {
  std::vector<std::string> observed_principals;
  std::vector<ClientId> observed_connection_ids;
  Engine<Send> engine(
      principal_config(&observed_principals, &observed_connection_ids));
  std::vector<ClientId> routed_connection_ids;

  engine.attach(
      authenticated_connection(101U, "desk/alice"),
      Send{[&routed_connection_ids](ClientId connection_id,
                                      std::string_view response) {
        assert(response == accepted_response());
        routed_connection_ids.push_back(connection_id);
      }});
  engine.attach(
      authenticated_connection(202U, "desk/alice"),
      Send{[&routed_connection_ids](ClientId connection_id,
                                      std::string_view response) {
        assert(response == accepted_response());
        routed_connection_ids.push_back(connection_id);
      }});

  engine.receive(101U, R"({"op":"private"})");
  engine.receive(202U, R"({"op":"private"})");

  assert(observed_principals.size() == 2U);
  assert(observed_principals[0] == "desk/alice");
  assert(observed_principals[1] == observed_principals[0]);
  assert(observed_connection_ids == std::vector<ClientId>({101U, 202U}));
  assert(routed_connection_ids == observed_connection_ids);
}

void test_attach_and_auth_message_cannot_take_over_principal() {
  std::vector<std::string> observed_principals;
  std::vector<ClientId> observed_connection_ids;
  auto config =
      principal_config(&observed_principals, &observed_connection_ids);
  Engine<Send> engine(std::move(config));
  std::vector<std::string> original_responses;
  std::vector<std::string> replacement_responses;

  engine.attach(
      authenticated_connection(7U, "desk/alice"),
      Send{[&original_responses](ClientId, std::string_view response) {
        original_responses.emplace_back(response);
      }});
  engine.attach(
      authenticated_connection(7U, "desk/mallory"),
      Send{[&replacement_responses](ClientId, std::string_view response) {
        replacement_responses.emplace_back(response);
      }});

  engine.receive(
      7U, R"({"op":"auth","token":"legacy-super-secret"})");
  assert(original_responses.size() == 1U);
  assert(original_responses.back() == R"({"error":"unknown_operation"})");
  assert(original_responses.back().find("legacy-super-secret") ==
         std::string::npos);
  assert(replacement_responses.empty());

  engine.receive(7U, R"({"op":"private"})");
  assert(observed_principals == std::vector<std::string>({"desk/alice"}));
  assert(observed_connection_ids == std::vector<ClientId>({7U}));
  assert(original_responses.back() == accepted_response());
  assert(replacement_responses.empty());
}

void test_legacy_authenticated_session_is_read_only() {
  std::vector<std::string> observed_principals;
  std::vector<ClientId> observed_connection_ids;
  std::size_t handler_calls = 0U;
  auto config = principal_config(
      &observed_principals, &observed_connection_ids, &handler_calls);
  Engine<Send> engine(std::move(config));
  std::vector<std::string> responses;

  engine.attach(
      authenticated_connection(
          55U, "legacy/principal", false, AuthMethod::legacy_read_only),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(55U, R"({"op":"private"})");
  assert(responses.back() == R"({"error":"forbidden"})");
  assert(handler_calls == 0U);
  assert(observed_principals.empty());
  assert(observed_connection_ids.empty());
}

void test_legacy_authenticated_context_cannot_submit_even_with_flag() {
  std::vector<std::string> observed_principals;
  std::vector<ClientId> observed_connection_ids;
  std::size_t handler_calls = 0U;
  Engine<Send> engine(principal_config(
      &observed_principals, &observed_connection_ids, &handler_calls));
  std::vector<std::string> responses;

  engine.attach(
      authenticated_connection(
          56U, "legacy/principal", true, AuthMethod::legacy_read_only),
      Send{[&responses](ClientId, std::string_view response) {
        responses.emplace_back(response);
      }});
  engine.receive(56U, R"({"op":"private"})");

  assert(responses ==
         std::vector<std::string>({R"({"error":"forbidden"})"}));
  assert(handler_calls == 0U);
  assert(observed_principals.empty());
  assert(observed_connection_ids.empty());
}

}  // namespace

int main() {
  test_private_key_binds_to_canonical_agent_address();
  test_configured_address_comparison_is_case_insensitive();
  test_reconnect_keeps_principal_ownership_not_connection_identity();
  test_attach_and_auth_message_cannot_take_over_principal();
  test_legacy_authenticated_session_is_read_only();
  test_legacy_authenticated_context_cannot_submit_even_with_flag();
}
