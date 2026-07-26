#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using hyperliquid::HyperliquidNetwork;
using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;

WebSocketConfig no_network_config() {
  WebSocketConfig config;
  // The io_context is deliberately never run in these tests.  This endpoint is
  // also non-routable by construction, so the contract suite cannot reach an
  // exchange even if a future implementation starts work eagerly.
  config.endpoint.host = "websocket-contract.invalid";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  return config;
}

void test_endpoint_selection() {
  const auto mainnet = hyperliquid::websocket_endpoint(HyperliquidNetwork::mainnet);
  assert(mainnet.host == "api.hyperliquid.xyz");
  assert(mainnet.port == "443");
  assert(mainnet.target == "/ws");

  const auto testnet = hyperliquid::websocket_endpoint(HyperliquidNetwork::testnet);
  assert(testnet.host == "api.hyperliquid-testnet.xyz");
  assert(testnet.port == "443");
  assert(testnet.target == "/ws");
}

void test_config_defaults_and_zero_bounds_are_normalized() {
  boost::asio::io_context io;
  WebSocketConfig default_options = no_network_config();
  HyperliquidWebSocketGateway defaults(io, std::move(default_options));
  const auto& default_config = defaults.config();
  assert(default_config.max_pending_requests == 128U);
  assert(default_config.first_request_id == 1U);
  assert(default_config.max_reconnect_attempts == 3U);
  assert(default_config.reconnect_initial_backoff == std::chrono::milliseconds{100});
  assert(default_config.reconnect_max_backoff == std::chrono::milliseconds{5000});
  assert(default_config.automatic_reconnect == false);

  WebSocketConfig zero = no_network_config();
  zero.max_pending_requests = 0U;
  zero.max_reconnect_attempts = 0U;
  zero.reconnect_initial_backoff = std::chrono::milliseconds{0};
  zero.reconnect_max_backoff = std::chrono::milliseconds{0};
  HyperliquidWebSocketGateway normalized(io, std::move(zero));
  const auto& config = normalized.config();
  assert(config.max_pending_requests >= 1U);
  assert(config.max_reconnect_attempts == 0U);
  assert(config.reconnect_initial_backoff == std::chrono::milliseconds{1});
  assert(config.reconnect_max_backoff >= config.reconnect_initial_backoff);
}

void test_post_envelope_keeps_payload_raw_and_escapes_signature() {
  const std::string signature = "quote\" slash\\ line\n\t" + std::string(1, '\x01');
  const auto envelope = hyperliquid::make_post_envelope(
      42U, R"({"action":{"type":"noop"}})", signature);

  const std::string expected =
      R"({"method":"post","id":42,"request":{"type":"action","payload":{"action":{"type":"noop"}},"signature":"quote\" slash\\ line\n\t\u0001"}})";
  assert(envelope == expected);
}

void test_pending_outbox_is_bounded_without_running_io() {
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 2U;
  config.first_request_id = 700U;

  std::vector<SubmitResult> results;
  HyperliquidWebSocketGateway gateway(io, std::move(config));
  const auto callback = [&results](SubmitResult result) {
    results.push_back(std::move(result));
  };
  gateway.submit("{}", "sig-1", callback);
  gateway.submit("{}", "sig-2", callback);
  assert(gateway.pending_size() == 2U);

  gateway.submit("{}", "sig-overflow", callback);
  assert(gateway.pending_size() == 2U);
  assert(results.size() == 1U);
  assert(!results.front().accepted);
  assert(results.front().error.has_value());
  assert(results.front().error->message == "pending websocket request limit reached");
}

void test_unknown_and_duplicate_response_ids_are_explicit() {
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 4U;
  config.first_request_id = 17U;
  HyperliquidWebSocketGateway gateway(io, std::move(config));

  std::vector<SubmitResult> results;
  gateway.submit("{}", "sig", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });
  assert(gateway.pending_size() == 1U);

  const auto unknown = gateway.handle_response(R"({"id":999,"status":"ok"})");
  assert(unknown.status == WebSocketResponseStatus::unknown_id);
  assert(unknown.id == 999U);
  assert(gateway.pending_size() == 1U);
  assert(results.empty());

  const auto delivered = gateway.handle_response(R"({"id":17,"status":"ok"})");
  assert(delivered.status == WebSocketResponseStatus::delivered);
  assert(delivered.id == 17U);
  assert(delivered.result.ok());
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().ok());

  const auto duplicate = gateway.handle_response(R"({"id":17,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(duplicate.id == 17U);
  assert(results.size() == 1U);
}

void test_malformed_responses_never_invoke_unrelated_callbacks() {
  boost::asio::io_context io;
  auto config = no_network_config();
  config.first_request_id = 31U;
  HyperliquidWebSocketGateway gateway(io, std::move(config));

  std::vector<SubmitResult> results;
  gateway.submit("{}", "sig", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });

  const auto missing_id = gateway.handle_response("not-json");
  assert(missing_id.status == WebSocketResponseStatus::malformed);
  assert(missing_id.id == 0U);
  assert(gateway.pending_size() == 1U);
  assert(results.empty());

  const auto malformed_known =
      gateway.handle_response(R"({"id":31,"status":{"unexpected":true}})");
  assert(malformed_known.status == WebSocketResponseStatus::delivered);
  assert(malformed_known.id == 31U);
  assert(!malformed_known.result.ok());
  assert(malformed_known.result.error.has_value());
  assert(malformed_known.result.error->message ==
         "unrecognized Hyperliquid post response");
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(!results.front().ok());
}

}  // namespace

int main() {
  test_endpoint_selection();
  test_config_defaults_and_zero_bounds_are_normalized();
  test_post_envelope_keeps_payload_raw_and_escapes_signature();
  test_pending_outbox_is_bounded_without_running_io();
  test_unknown_and_duplicate_response_ids_are_explicit();
  test_malformed_responses_never_invoke_unrelated_callbacks();
}
