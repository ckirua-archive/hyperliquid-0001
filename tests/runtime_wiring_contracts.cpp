#include "engine.hpp"
#include "health.hpp"
#include "hyperliquid_http.hpp"
#include "hyperliquid_ws.hpp"
#include "order_gateway_adapter.hpp"
#include "runtime.hpp"
#include "runtime_wiring.hpp"

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <cassert>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

static_assert(central::message_traits<int>::name == "int");
static_assert(central::message_traits<std::string_view>::name == "text");

namespace {

using Sender = std::function<void(central::ClientId, std::string_view)>;

hyperliquid::runtime::Config operational_config() {
  hyperliquid::runtime::Config config;
  config.network = hyperliquid::runtime::Network::mainnet;
  config.endpoint_host = "127.0.0.1";
  config.endpoint_port = "9443";
  config.endpoint_target = "/operator-ws";
  config.rate_limit = 1.0e-9;
  config.rate_burst = 2.0;
  config.max_queue_depth = 1U;
  config.max_reconnect_attempts = 7U;
  config.reconnect_initial_backoff = std::chrono::milliseconds{25};
  config.reconnect_max_backoff = std::chrono::milliseconds{250};
  config.request_timeout = std::chrono::milliseconds{750};
  assert(hyperliquid::runtime::validate_config(config).has_value());
  return config;
}

void test_runtime_rate_and_burst_control_per_client_admission() {
  const auto runtime = operational_config();
  std::vector<std::string> responses;
  auto engine_config =
      hyperliquid::runtime_wiring::make_engine_admission_config(runtime);
  assert(engine_config.messages_per_second == runtime.rate_limit);
  assert(engine_config.burst == runtime.rate_burst);
  engine_config.shared_token = "token";
  central::Engine<Sender> engine(std::move(engine_config));
  engine.attach(7U, [&](central::ClientId, std::string_view response) {
    responses.emplace_back(response);
  });

  engine.receive(7U, R"({"op":"auth","token":"token"})");
  engine.receive(7U, R"({"op":"ping"})");
  engine.receive(7U, R"({"op":"ping"})");

  assert(responses.size() == 3U);
  assert(responses[0] == R"({"ok":true,"event":"authenticated"})");
  assert(responses[1] == R"({"ok":true,"event":"pong"})");
  assert(responses[2] == R"({"error":"rate_limited"})");
}

void test_runtime_queue_depth_bounds_pending_engine_work() {
  auto runtime = operational_config();
  runtime.rate_limit = 1000.0;
  runtime.rate_burst = 10.0;
  const auto backpressure_config =
      hyperliquid::runtime_wiring::make_backpressure_config(runtime);
  auto controller = std::make_shared<central::BackpressureController>(
      backpressure_config);
  assert(controller->config().global_rate == runtime.rate_limit);
  assert(controller->config().global_burst == runtime.rate_burst);
  assert(controller->config().account_rate == runtime.rate_limit);
  assert(controller->config().account_burst == runtime.rate_burst);
  assert(controller->config().max_pending == runtime.max_queue_depth);

  std::vector<std::string> responses;
  std::optional<central::EngineConfig::PrivateCompletion> pending;
  auto engine_config =
      hyperliquid::runtime_wiring::make_engine_admission_config(runtime);
  assert(engine_config.messages_per_second == runtime.rate_limit);
  assert(engine_config.burst == runtime.rate_burst);
  engine_config.shared_token = "token";
  engine_config.backpressure = controller;
  engine_config.private_async_handler =
      [&pending](central::ClientId, std::string_view,
                 central::EngineConfig::PrivateCompletion completion) {
        pending = std::move(completion);
      };
  central::Engine<Sender> engine(std::move(engine_config));
  engine.attach(11U, [&](central::ClientId, std::string_view response) {
    responses.emplace_back(response);
  });

  engine.receive(11U, R"({"op":"auth","token":"token"})");
  engine.receive(11U, R"({"op":"private"})");
  assert(pending.has_value());
  assert(controller->pending_size() == runtime.max_queue_depth);
  engine.receive(11U, R"({"op":"private"})");
  assert(responses.back() == R"({"error":"queue_full"})");

  (*pending)(R"({"ok":true})");
  assert(controller->pending_size() == 0U);
}

void test_runtime_transport_bounds_are_retained() {
  const auto runtime = operational_config();

  const auto http_config =
      hyperliquid::runtime_wiring::make_http_config(runtime);
  assert(http_config.network == hyperliquid::Network::mainnet);
  assert(http_config.base_url.empty());
  assert(http_config.timeout == runtime.request_timeout);
  hyperliquid::HttpTransport transport(http_config);
  assert(transport.config().timeout == runtime.request_timeout);

  const auto websocket_config =
      hyperliquid::runtime_wiring::make_websocket_config(runtime);
  assert(websocket_config.endpoint.host == runtime.endpoint_host);
  assert(websocket_config.endpoint.port == runtime.endpoint_port);
  assert(websocket_config.endpoint.target == runtime.endpoint_target);
  assert(websocket_config.max_pending_requests == runtime.max_queue_depth);
  assert(websocket_config.first_request_id == 1U);
  assert(websocket_config.automatic_reconnect);
  assert(websocket_config.max_reconnect_attempts ==
         runtime.max_reconnect_attempts);
  assert(websocket_config.reconnect_initial_backoff ==
         runtime.reconnect_initial_backoff);
  assert(websocket_config.reconnect_max_backoff ==
         runtime.reconnect_max_backoff);
  assert(!websocket_config.reconnect_reconciler);
  assert(websocket_config.request_timeout == runtime.request_timeout);

  boost::asio::io_context io;
  hyperliquid::HyperliquidWebSocketGateway gateway(io, websocket_config);
  assert(gateway.config().max_pending_requests == runtime.max_queue_depth);
  assert(gateway.config().max_reconnect_attempts ==
         runtime.max_reconnect_attempts);
  assert(gateway.config().reconnect_initial_backoff ==
         runtime.reconnect_initial_backoff);
  assert(gateway.config().reconnect_max_backoff ==
         runtime.reconnect_max_backoff);
  assert(gateway.config().request_timeout == runtime.request_timeout);
  assert(gateway.config().endpoint.host == runtime.endpoint_host);
  assert(gateway.config().endpoint.port == runtime.endpoint_port);
  assert(gateway.config().endpoint.target == runtime.endpoint_target);
  assert(gateway.config().first_request_id == 1U);
  assert(gateway.config().automatic_reconnect);
  assert(!gateway.config().reconnect_reconciler);
}

}  // namespace

int main() {
  test_runtime_rate_and_burst_control_per_client_admission();
  test_runtime_queue_depth_bounds_pending_engine_work();
  test_runtime_transport_bounds_are_retained();

  central::HealthState health;
  assert(health.snapshot().state == central::HealthLifecycle::starting);
  health.mark_ready();
  assert(health.ready() && health.live());
  health.mark_draining();
  assert(!health.ready() && health.live());
  health.mark_stopped();
  assert(!health.live());

  assert(hyperliquid::OrderGatewayAdapter::bounded_raw_response("safe", 16));
  assert(!hyperliquid::OrderGatewayAdapter::bounded_raw_response(
      "signature=secret", 64));
  assert(!hyperliquid::OrderGatewayAdapter::bounded_raw_response("too-long",
                                                                 3));
}
