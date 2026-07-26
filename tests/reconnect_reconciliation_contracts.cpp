#include "hyperliquid_ws.hpp"
#include "order_state.hpp"
#include "reconciliation.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::OpenOrderRecord;
using hyperliquid::OrderEvent;
using hyperliquid::OrderStatus;
using hyperliquid::OrderStateModel;
using hyperliquid::ReconnectPendingRequest;
using hyperliquid::ReconciliationCoordinator;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;
using hyperliquid::parse_open_orders_snapshot;

constexpr std::string_view kAccount = "0xabc";

std::string order_json(std::string_view client_id = "cloid-a",
                       std::string_view exchange_id = "1001",
                       std::string_view orig = "2.5",
                       std::string_view remaining = "1.5",
                       std::string_view filled = "1.0",
                       std::string_view status = "open") {
  return "[{\"coin\":\"BTC\",\"oid\":" + std::string(exchange_id) +
         ",\"cloid\":\"" + std::string(client_id) + "\",\"origSz\":\"" +
         std::string(orig) + "\",\"sz\":\"" + std::string(remaining) +
         "\",\"filledSz\":\"" + std::string(filled) + "\",\"status\":\"" +
         std::string(status) + "\"}]";
}

void assert_parse_rejected(std::string_view body) {
  const auto parsed = parse_open_orders_snapshot(body, kAccount);
  assert(!parsed.has_value());
}

void test_parser_accepts_hyperliquid_aliases_and_wrapper() {
  const auto parsed = parse_open_orders_snapshot(order_json(), kAccount);
  assert(parsed.has_value());
  assert(parsed->size() == 1U);
  const auto& record = parsed->front();
  assert(record.account == kAccount);
  assert(record.client_order_id == "cloid-a");
  assert(record.exchange_order_id == "1001");
  assert(record.quantity == 2.5L);
  assert(record.filled_quantity == 1.0L);
  assert(record.remaining_quantity == 1.5L);
  assert(record.status == OrderStatus::open);

  const std::string wrapper =
      "{\"ok\":true,\"open_orders\":" + order_json("wrapped", "1002") + "}";
  const auto wrapped = parse_open_orders_snapshot(wrapper, kAccount);
  assert(wrapped.has_value());
  assert(wrapped->size() == 1U);
  assert(wrapped->front().client_order_id == "wrapped");
  assert(wrapped->front().exchange_order_id == "1002");
  const std::string frontend_wrapper =
      "{\"ok\":true,\"frontendOpenOrders\":" +
      order_json("frontend", "1003") + "}";
  const auto frontend = parse_open_orders_snapshot(frontend_wrapper, kAccount);
  assert(frontend.has_value());
  assert(frontend->size() == 1U);
  assert(frontend->front().client_order_id == "frontend");
  assert(frontend->front().exchange_order_id == "1003");

}

void test_parser_accepts_typed_snake_case_and_derives_filled() {
  const auto parsed = parse_open_orders_snapshot(
      R"([{"client_order_id":"snake","exchange_order_id":"42","quantity":8,"remaining_quantity":5,"status":"partially_filled"}])",
      kAccount);
  assert(parsed.has_value());
  assert(parsed->size() == 1U);
  const auto& record = parsed->front();
  assert(record.client_order_id == "snake");
  assert(record.exchange_order_id == "42");
  assert(record.quantity == 8.0L);
  assert(record.remaining_quantity == 5.0L);
  assert(record.filled_quantity == 3.0L);
  assert(record.status == OrderStatus::partially_filled);
}

void test_parser_rejects_malformed_and_missing_identity() {
  assert_parse_rejected("not-json");
  assert_parse_rejected("{}");
  assert_parse_rejected("{\"ok\":false,\"open_orders\":[]}");
  assert_parse_rejected("[{\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"\",\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"x\",\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"},{\"cloid\":\"x\",\"oid\":2,\"origSz\":\"2\",\"sz\":\"2\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"a\",\"oid\":7,\"origSz\":1,\"sz\":1,\"status\":\"open\"},{\"cloid\":\"b\",\"oid\":7,\"origSz\":1,\"sz\":1,\"status\":\"open\"}]");
}

void test_parser_rejects_unknown_terminal_status_and_bad_quantities() {
  assert_parse_rejected(order_json("unknown", "1", "1", "1", "0", "mystery"));
  assert_parse_rejected(order_json("filled", "2", "1", "0", "1", "filled"));
  assert_parse_rejected(order_json("cancelled", "3", "1", "1", "0", "canceled"));
  assert_parse_rejected(order_json("negative", "4", "-1", "1", "0"));
  assert_parse_rejected(order_json("negative-remaining", "5", "1", "-1", "0"));
  assert_parse_rejected(order_json("nan", "6", "NaN", "1", "0"));
  assert_parse_rejected(order_json("infinite", "7", "1", "inf", "0"));
  assert_parse_rejected(order_json("overfilled", "8", "1", "1", "2"));
  assert_parse_rejected(order_json("inconsistent", "9", "1", "0.5", "0.25"));
  assert_parse_rejected("[{\"cloid\":\"bad-oid\",\"oid\":{},\"origSz\":1,\"sz\":1,\"status\":\"open\"}]");
}

OrderEvent seed_event(std::string account, std::string client, OrderStatus status,
                      std::string exchange_id, long double quantity,
                      long double filled, long double remaining,
                      std::string event_id) {
  OrderEvent event{std::move(account), std::move(client), status,
                   std::move(event_id)};
  event.exchange_order_id = std::move(exchange_id);
  event.quantity = quantity;
  event.filled_quantity = filled;
  event.remaining_quantity = remaining;
  return event;
}

void test_coordinator_invalid_snapshot_is_atomic() {
  OrderStateModel model;
  assert(model.apply(seed_event(std::string(kAccount), "keep", OrderStatus::open,
                                "10", 2.0L, 0.0L, 2.0L, "seed")) ==
         hyperliquid::OrderEventResult::applied);
  const auto before = model.snapshot();
  ReconciliationCoordinator coordinator(
      model, [](std::string) { return std::string("[{\"cloid\":\"broken\"}]"); });
  const auto result = coordinator.reconcile_open_orders(std::string(kAccount));
  assert(!result.has_value());
  assert(model.snapshot() == before);
}

void test_coordinator_adds_updates_and_removes_valid_snapshot() {
  OrderStateModel model;
  assert(model.apply(seed_event(std::string(kAccount), "keep", OrderStatus::open,
                                "10", 2.0L, 0.0L, 2.0L, "seed-keep")) ==
         hyperliquid::OrderEventResult::applied);
  assert(model.apply(seed_event(std::string(kAccount), "remove", OrderStatus::open,
                                "11", 1.0L, 0.0L, 1.0L, "seed-remove")) ==
         hyperliquid::OrderEventResult::applied);

  const std::string body =
      "[{\"cloid\":\"keep\",\"oid\":\"10\",\"origSz\":\"2\",\"sz\":\"1\",\"filledSz\":\"1\",\"status\":\"partially_filled\"},"
      "{\"clientOrderId\":\"add\",\"oid\":12,\"origSz\":3,\"sz\":3,\"status\":\"open\"}]";
  ReconciliationCoordinator coordinator(model, [body](std::string) { return body; });
  const auto result = coordinator.reconcile(std::string(kAccount));
  assert(result.has_value());
  assert(result->added.size() == 1U);
  assert(result->added.front().client_order_id == "add");
  assert(result->updated.size() == 1U);
  assert(result->updated.front().after.client_order_id == "keep");
  assert(result->updated.front().after.filled_quantity == 1.0L);
  assert(result->removed.size() == 1U);
  assert(result->removed.front().client_order_id == "remove");
  assert(model.size() == 2U);
  assert(model.contains(kAccount, "keep"));
  assert(model.contains(kAccount, "add"));
  assert(!model.contains(kAccount, "remove"));
}

WebSocketConfig malformed_retry_config() {
  WebSocketConfig config;
  config.endpoint.host = "[";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  config.first_request_id = 41U;
  config.max_pending_requests = 8U;
  config.automatic_reconnect = true;
  config.max_reconnect_attempts = 1U;
  config.reconnect_initial_backoff = std::chrono::hours{1};
  config.reconnect_max_backoff = std::chrono::hours{1};
  return config;
}

void test_gateway_public_reconnect_descriptor_and_duplicate_seams() {
  boost::asio::io_context io;
  std::vector<ReconnectPendingRequest> observed;
  WebSocketConfig config = malformed_retry_config();
  config.reconnect_reconciler =
      [&observed](std::span<const ReconnectPendingRequest> pending) {
        observed.assign(pending.begin(), pending.end());
        std::vector<std::uint64_t> dropped;
        for (const auto& request : pending) {
          if (request.client_order_id == "drop") dropped.push_back(request.id);
        }
        return dropped;
      };
  HyperliquidWebSocketGateway gateway(io, config);
  std::vector<SubmitResult> results;
  std::vector<ReconnectPendingRequest> metadata{
      {0U, std::string(kAccount), "keep", "100"},
      {0U, std::string(kAccount), "drop", "101"},
      {0U, std::string(kAccount), "last", "102"},
  };
  for (const auto& request : metadata) {
    gateway.submit("{}", "signature", request,
                   [&results](SubmitResult result) {
                     results.push_back(std::move(result));
                   });
  }
  assert(gateway.pending_size() == metadata.size());
  assert(observed.empty());

  const auto first = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(first.status == WebSocketResponseStatus::delivered);
  assert(results.size() == 1U);
  const auto duplicate = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(results.size() == 1U);

  gateway.close();
  assert(results.size() == metadata.size());
  assert(gateway.pending_size() == 0U);
}

}  // namespace

int main() {
  test_parser_accepts_hyperliquid_aliases_and_wrapper();
  test_parser_accepts_typed_snake_case_and_derives_filled();
  test_parser_rejects_malformed_and_missing_identity();
  test_parser_rejects_unknown_terminal_status_and_bad_quantities();
  test_coordinator_invalid_snapshot_is_atomic();
  test_coordinator_adds_updates_and_removes_valid_snapshot();
  test_gateway_public_reconnect_descriptor_and_duplicate_seams();
}
