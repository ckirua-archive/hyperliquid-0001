#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using boost::asio::ip::tcp;
using hyperliquid::FailureCategory;
using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;

void assert_failure(const SubmitResult& result, FailureCategory category,
                    std::string_view message) {
  assert(!result.ok());
  assert(result.category == category);
  assert(result.error.has_value());
  assert(result.error->category == category);
  assert(result.error->message == message);
}

WebSocketConfig no_network_config() {
  WebSocketConfig config;
  config.endpoint.host = "localhost";
  config.endpoint.port = "wave5-resolver-failure";
  config.endpoint.target = "/failure-contract";
  config.request_timeout = std::chrono::seconds{1};
  return config;
}

void test_failure_category_names_are_stable() {
  const std::vector<std::pair<FailureCategory, std::string_view>> names{
      {FailureCategory::validation, "validation"},
      {FailureCategory::signing, "signing"},
      {FailureCategory::timeout, "timeout"},
      {FailureCategory::dns, "dns"},
      {FailureCategory::tcp, "tcp"},
      {FailureCategory::tls, "tls"},
      {FailureCategory::websocket, "websocket"},
      {FailureCategory::exchange_rejection, "exchange_rejection"},
      {FailureCategory::malformed_response, "malformed_response"},
      {FailureCategory::shutdown, "shutdown"},
      {FailureCategory::capacity, "capacity"},
      {FailureCategory::unknown, "unknown"},
  };
  for (const auto [category, name] : names) {
    assert(hyperliquid::to_string(category) == name);
  }

  const hyperliquid::Error legacy_error{hyperliquid::ErrorCode::invalid_asset,
                                        "legacy"};
  assert(legacy_error.category == FailureCategory::unknown);
  const SubmitResult legacy_result{false, std::nullopt};
  assert(legacy_result.category == FailureCategory::unknown);
}

void test_timeout_completes_once_cleans_pending_and_allows_retry() {
  boost::asio::io_context io;
  tcp::acceptor acceptor(io, tcp::endpoint(tcp::v4(), 0));
  const auto port = acceptor.local_endpoint().port();
  auto peer = std::make_shared<tcp::socket>(io);
  acceptor.async_accept(*peer, [peer](const boost::system::error_code&) {});

  WebSocketConfig config;
  config.endpoint.host = "127.0.0.1";
  config.endpoint.port = std::to_string(port);
  config.endpoint.target = "/timeout-contract";
  config.max_pending_requests = 1U;
  config.first_request_id = 901U;
  config.request_timeout = std::chrono::milliseconds{1};

  HyperliquidWebSocketGateway gateway(io, config);
  std::vector<SubmitResult> results;
  gateway.submit("{}", "signature", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });
  assert(gateway.pending_size() == 1U);

  io.run_for(std::chrono::milliseconds{100});
  assert(results.size() == 1U);
  assert_failure(results.front(), FailureCategory::timeout,
                 "websocket request timeout");
  assert(gateway.pending_size() == 0U);

  // A late response cannot replay a timed-out callback.
  const auto late = gateway.handle_response(R"({"id":901,"status":"ok"})");
  assert(late.status == WebSocketResponseStatus::unknown_id ||
         late.status == WebSocketResponseStatus::duplicate_id);
  assert(results.size() == 1U);

  // Timeout releases capacity; the next request is admitted rather than
  // synchronously rejected as a full queue.
  io.restart();
  gateway.submit("{}", "retry-signature", [&results](SubmitResult result) {
    results.push_back(std::move(result));
  });
  assert(gateway.pending_size() == 1U);
  assert(results.size() == 1U);
  gateway.close();
  assert(results.size() == 2U);
  assert_failure(results.back(), FailureCategory::shutdown,
                 "websocket gateway closed");
}

void test_close_completes_every_pending_once_and_rejects_retry() {
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 2U;
  config.first_request_id = 120U;
  HyperliquidWebSocketGateway gateway(io, config);
  std::vector<SubmitResult> results;
  const auto callback = [&results](SubmitResult result) {
    results.push_back(std::move(result));
  };

  gateway.submit("{}", "signature-a", callback);
  gateway.submit("{}", "signature-b", callback);
  assert(gateway.pending_size() == 2U);

  gateway.close();
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 2U);
  assert_failure(results[0], FailureCategory::shutdown,
                 "websocket gateway closed");
  assert_failure(results[1], FailureCategory::shutdown,
                 "websocket gateway closed");

  // close() is idempotent and cannot duplicate callbacks.  A post-close
  // submission is rejected immediately with the same shutdown category.
  gateway.close();
  assert(results.size() == 2U);
  gateway.submit("{}", "after-close", callback);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 3U);
  assert_failure(results.back(), FailureCategory::shutdown,
                 "websocket gateway closed");

  const auto late = gateway.handle_response(R"({"id":120,"status":"ok"})");
  assert(late.status == WebSocketResponseStatus::unknown_id ||
         late.status == WebSocketResponseStatus::duplicate_id);
  assert(results.size() == 3U);
}

void test_capacity_failure_has_capacity_category_and_keeps_pending() {
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 1U;
  config.first_request_id = 77U;
  HyperliquidWebSocketGateway gateway(io, config);
  std::vector<SubmitResult> results;
  const auto callback = [&results](SubmitResult result) {
    results.push_back(std::move(result));
  };

  gateway.submit("{}", "first", callback);
  gateway.submit("{}", "overflow", callback);
  assert(gateway.pending_size() == 1U);
  assert(results.size() == 1U);
  assert_failure(results.front(), FailureCategory::capacity,
                 "pending websocket request limit reached");
  gateway.close();
  assert(results.size() == 2U);
  assert_failure(results.back(), FailureCategory::shutdown,
                 "websocket gateway closed");
}

void test_malformed_response_and_exchange_rejection_categories() {
  {
    boost::asio::io_context io;
    auto config = no_network_config();
    config.first_request_id = 311U;
    HyperliquidWebSocketGateway gateway(io, config);
    std::vector<SubmitResult> results;
    gateway.submit("{}", "signature", [&results](SubmitResult result) {
      results.push_back(std::move(result));
    });

    const auto handling =
        gateway.handle_response(R"({"id":311,"status":{"bad":true}})");
    assert(handling.status == WebSocketResponseStatus::delivered);
    assert_failure(handling.result, FailureCategory::malformed_response,
                   "unrecognized Hyperliquid post response");
    assert(results.size() == 1U);
    assert_failure(results.front(), FailureCategory::malformed_response,
                   "unrecognized Hyperliquid post response");
    assert(gateway.pending_size() == 0U);
  }

  {
    boost::asio::io_context io;
    auto config = no_network_config();
    config.first_request_id = 312U;
    HyperliquidWebSocketGateway gateway(io, config);
    std::optional<SubmitResult> result;
    gateway.submit("{}", "signature", [&result](SubmitResult value) {
      result = std::move(value);
    });

    const auto handling =
        gateway.handle_response(R"({"id":312,"status":"err"})");
    assert(handling.status == WebSocketResponseStatus::delivered);
    assert_failure(handling.result, FailureCategory::exchange_rejection,
                   "Hyperliquid rejected post request");
    assert(result.has_value());
    assert_failure(*result, FailureCategory::exchange_rejection,
                   "Hyperliquid rejected post request");
    assert(gateway.pending_size() == 0U);
  }
}

void test_resolver_and_tcp_failures_are_classified_without_external_network() {
  {
    boost::asio::io_context io;
    auto config = no_network_config();
    config.first_request_id = 401U;
    HyperliquidWebSocketGateway gateway(io, config);
    std::optional<SubmitResult> result;
    gateway.submit("{}", "signature", [&result](SubmitResult value) {
      result = std::move(value);
    });
    io.run_for(std::chrono::milliseconds{100});
    assert(result.has_value());
    assert(result->category == FailureCategory::dns);
    assert(result->error.has_value());
    assert(result->error->category == FailureCategory::dns);
    assert(result->error->message.starts_with("websocket resolve failed: "));
    assert(gateway.pending_size() == 0U);
  }

  boost::asio::io_context io;
  tcp::acceptor closed(io, tcp::endpoint(tcp::v4(), 0));
  const auto port = closed.local_endpoint().port();
  boost::system::error_code close_error;
  closed.close(close_error);

  WebSocketConfig config;
  config.endpoint.host = "127.0.0.1";
  config.endpoint.port = std::to_string(port);
  config.endpoint.target = "/tcp-contract";
  config.first_request_id = 402U;
  config.request_timeout = std::chrono::seconds{1};
  HyperliquidWebSocketGateway gateway(io, config);
  std::optional<SubmitResult> result;
  gateway.submit("{}", "signature", [&result](SubmitResult value) {
    result = std::move(value);
  });
  io.run_for(std::chrono::milliseconds{100});
  assert(result.has_value());
  assert(result->category == FailureCategory::tcp);
  assert(result->error.has_value());
  assert(result->error->category == FailureCategory::tcp);
  assert(result->error->message.starts_with("websocket connect failed: "));
  assert(gateway.pending_size() == 0U);
}

}  // namespace

int main() {
  test_failure_category_names_are_stable();
  test_timeout_completes_once_cleans_pending_and_allows_retry();
  test_close_completes_every_pending_once_and_rejects_retry();
  test_capacity_failure_has_capacity_category_and_keeps_pending();
  test_malformed_response_and_exchange_rejection_categories();
  test_resolver_and_tcp_failures_are_classified_without_external_network();
}
