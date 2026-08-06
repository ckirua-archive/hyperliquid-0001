#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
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

void test_only_proven_prewrite_work_replays_after_generation_change() {
  boost::asio::io_context io;
  std::vector<std::uint64_t> writes;
  std::vector<std::pair<std::string, SubmitResult>> results;
  HyperliquidWebSocketGateway* active_gateway = nullptr;
  auto config = retry_config();
  config.first_request_id = 51U;
  config.write_observer =
      [&writes, &results, &active_gateway](std::uint64_t id,
                                           std::string_view) {
        writes.push_back(id);
        if (id != 51U) return;
        active_gateway->submit("{}", "queued", [&results](SubmitResult result) {
          results.emplace_back("queued", std::move(result));
        });
        active_gateway->simulate_transport_failure(
            hyperliquid::FailureCategory::websocket);
      };
  HyperliquidWebSocketGateway gateway(io, std::move(config));
  active_gateway = &gateway;

  gateway.submit("{}", "started", [&results](SubmitResult result) {
    results.emplace_back("started", std::move(result));
  });
  io.poll();
  io.restart();

  // Failure occurs reentrantly while id 51 is write_started and id 52 is
  // queued. Only the request proven not written survives for replay.
  assert(results.size() == 1U);
  assert(results.front().first == "started");
  assert(!results.front().second.ok());
  assert(gateway.pending_size() == 1U);
  assert(gateway.lifecycle_snapshot().retry_scheduled);

  assert(gateway.process_scheduled_retry());
  io.poll();
  assert(writes == (std::vector<std::uint64_t>{51U, 52U}));
  assert(gateway.submission_phase(52U) ==
         hyperliquid::SubmissionPhase::awaiting_reply);

  const auto old_generation_response =
      gateway.handle_response(R"({"id":51,"status":"ok"})");
  assert(old_generation_response.status !=
         WebSocketResponseStatus::delivered);
  assert(gateway.pending_size() == 1U);
  assert(results.size() == 1U);

  const auto current =
      gateway.handle_response(R"({"id":52,"status":"ok"})");
  assert(current.status == WebSocketResponseStatus::delivered);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 2U);
  assert(results.back().first == "queued");
  assert(results.back().second.ok());

  gateway.simulate_transport_failure(
      hyperliquid::FailureCategory::websocket);
  io.restart();
  io.poll();
  assert(writes == (std::vector<std::uint64_t>{51U, 52U}));
  assert(results.size() == 2U);
}

void test_close_cancels_retry_and_drains_pending_once() {
  boost::asio::io_context io;
  std::vector<SubmitResult> results;
  HyperliquidWebSocketGateway* active_gateway = nullptr;
  auto config = retry_config();
  config.write_observer =
      [&results, &active_gateway](std::uint64_t id, std::string_view) {
        if (id != 41U) return;
        active_gateway->submit("{}", "queued", [&results](SubmitResult result) {
          results.push_back(std::move(result));
        });
        active_gateway->simulate_transport_failure(
            hyperliquid::FailureCategory::websocket);
      };
  HyperliquidWebSocketGateway gateway(io, std::move(config));
  active_gateway = &gateway;

  gateway.submit("{}", "started", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });
  io.poll();
  io.restart();
  assert(gateway.lifecycle_snapshot().retry_scheduled);
  assert(gateway.pending_size() == 1U);
  gateway.close();
  gateway.close();
  io.poll();

  assert(gateway.lifecycle_snapshot().status ==
         WebSocketLifecycle::closing);
  assert(!gateway.lifecycle_snapshot().retry_scheduled);
  assert(gateway.pending_size() == 0U);
  assert(gateway.pending_write_size() == 0U);
  assert(results.size() == 2U);
  assert(!results.front().ok());
  assert(!results.back().ok());
}


}  // namespace

int main() {
  test_snapshot_retry_seam_retains_pending_requests();
  test_pending_response_correlation_survives_retry_and_suppresses_duplicate();
  test_only_proven_prewrite_work_replays_after_generation_change();
  test_close_cancels_retry_and_drains_pending_once();
}
