#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketLifecycle;
using hyperliquid::WebSocketResponseStatus;

WebSocketConfig retry_config() {
  WebSocketConfig config;
  // A malformed hostname makes resolver failure local and deterministic;
  // no DNS or exchange connection is needed to exercise the retry seam.
  config.endpoint.host = "[";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  config.first_request_id = 41U;
  config.max_pending_requests = 4U;
  config.automatic_reconnect = true;
  config.max_reconnect_attempts = 2U;
  config.reconnect_initial_backoff = std::chrono::hours{1};
  config.reconnect_max_backoff = std::chrono::hours{1};
  return config;
}
void test_snapshot_retry_seam_retains_pending_requests() {
  boost::asio::io_context io;
  std::vector<SubmitResult> results;
  HyperliquidWebSocketGateway gateway(io, retry_config());

  const auto initial = gateway.lifecycle_snapshot();
  assert(initial.status == WebSocketLifecycle::idle);
  assert(initial.reconnect_attempts == 0U);
  assert(!initial.retry_scheduled);

  gateway.submit("{}", "signature", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });
  assert(gateway.pending_size() == 1U);
  const auto resolving = gateway.lifecycle_snapshot();
  assert(resolving.status == WebSocketLifecycle::reconnecting);
  assert(resolving.reconnect_attempts == 0U);
  assert(!resolving.retry_scheduled);
  assert(!gateway.process_scheduled_retry());

  gateway.close();
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(!results.front().ok());
}

void test_pending_response_correlation_survives_retry_and_suppresses_duplicate() {
  boost::asio::io_context io;
  std::vector<SubmitResult> results;
  HyperliquidWebSocketGateway gateway(io, retry_config());
  gateway.submit("{}", "signature", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });

  const auto delivered = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(delivered.status == WebSocketResponseStatus::delivered);
  assert(delivered.id == 41U);
  assert(delivered.result.ok());
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().ok());

  const auto duplicate = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(duplicate.id == 41U);
  assert(results.size() == 1U);
}


}  // namespace

int main() {
  test_snapshot_retry_seam_retains_pending_requests();
  test_pending_response_correlation_survives_retry_and_suppresses_duplicate();
}
