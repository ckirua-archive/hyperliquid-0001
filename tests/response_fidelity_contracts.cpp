#include "hyperliquid_ws.hpp"
#include "order_gateway_adapter.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <optional>
#include <string>
#include <utility>
#include <string_view>

namespace {

using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::OrderGatewayAdapter;
using hyperliquid::OrderGatewayEventKind;
using hyperliquid::OrderGatewayRequestMetadata;
using hyperliquid::OrderStatus;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;
using hyperliquid::transport::ExchangeDecision;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeResponse;

void test_submit_result_defaults_and_aggregate_compatibility() {
  const SubmitResult legacy{true, std::nullopt};
  assert(legacy.ok());
  assert(legacy.request_id.empty());
  assert(legacy.exchange_order_id.empty());
  assert(legacy.client_order_id.empty());
  assert(legacy.status.empty());
  assert(legacy.reason.empty());
  assert(legacy.quantity == 0.0L);
  assert(legacy.filled_quantity == 0.0L);
  assert(legacy.remaining_quantity == 0.0L);
  assert(legacy.sequence == 0U);

  const SubmitResult defaults{};
  assert(!defaults.ok());
  assert(defaults.request_id.empty());
  assert(defaults.exchange_order_id.empty());
  assert(defaults.client_order_id.empty());
  assert(defaults.status.empty());
  assert(defaults.reason.empty());
  assert(defaults.quantity == 0.0L);
  assert(defaults.filled_quantity == 0.0L);
  assert(defaults.remaining_quantity == 0.0L);
  assert(defaults.sequence == 0U);
}

void test_websocket_parser_propagates_top_level_metadata() {
  boost::asio::io_context io;
  WebSocketConfig config;
  config.first_request_id = 41U;
  HyperliquidWebSocketGateway gateway(io, config);

  SubmitResult callback_result;
  bool callback_called = false;
  gateway.submit("{}", "opaque-signature", [&](SubmitResult result) {
    callback_called = true;
    callback_result = std::move(result);
  });

  const auto handling = gateway.handle_response(
      R"({"id":41,"status":"ok","request_id":"corr-41","exchange_order_id":"ex-41","client_order_id":"cl-41","reason":"accepted","quantity":10,"filled_quantity":3,"remaining_quantity":7,"sequence":9})");
  assert(handling.status == WebSocketResponseStatus::delivered);
  assert(handling.id == 41U);
  assert(handling.result.ok());
  assert(callback_called);
  assert(handling.result.request_id == "corr-41");
  assert(handling.result.exchange_order_id == "ex-41");
  assert(handling.result.client_order_id == "cl-41");
  assert(handling.result.status == "ok");
  assert(handling.result.reason == "accepted");
  assert(handling.result.quantity == 10.0L);
  assert(handling.result.filled_quantity == 3.0L);
  assert(handling.result.remaining_quantity == 7.0L);
  assert(handling.result.sequence == 9U);
  assert(callback_result.request_id == handling.result.request_id);
  assert(callback_result.exchange_order_id == handling.result.exchange_order_id);
  assert(callback_result.client_order_id == handling.result.client_order_id);
  assert(callback_result.quantity == handling.result.quantity);
  assert(callback_result.filled_quantity == handling.result.filled_quantity);
  assert(callback_result.remaining_quantity == handling.result.remaining_quantity);
  assert(callback_result.sequence == handling.result.sequence);
}

void test_websocket_parser_preserves_missing_metadata_defaults() {
  boost::asio::io_context io;
  WebSocketConfig config;
  config.first_request_id = 42U;
  HyperliquidWebSocketGateway gateway(io, config);
  gateway.submit("{}", "opaque-signature", [](SubmitResult) {});

  const auto handling = gateway.handle_response(R"({"id":42,"status":"ok"})");
  assert(handling.status == WebSocketResponseStatus::delivered);
  assert(handling.result.ok());
  assert(handling.result.request_id.empty());
  assert(handling.result.exchange_order_id.empty());
  assert(handling.result.client_order_id.empty());
  assert(handling.result.status == "ok");
  assert(handling.result.reason.empty());
  assert(handling.result.quantity == 0.0L);
  assert(handling.result.filled_quantity == 0.0L);
  assert(handling.result.remaining_quantity == 0.0L);
  assert(handling.result.sequence == 0U);
}

void test_websocket_parser_rejection_reason_and_malformed_response() {
  boost::asio::io_context io;
  WebSocketConfig config;
  config.first_request_id = 43U;
  HyperliquidWebSocketGateway gateway(io, config);
  gateway.submit("{}", "opaque-signature", [](SubmitResult) {});

  const auto rejected = gateway.handle_response(
      R"({"id":43,"status":"err","request_id":"corr-43","client_order_id":"cl-43","reason":"risk limit","category":"invalid_request"})");
  assert(rejected.status == WebSocketResponseStatus::delivered);
  assert(!rejected.result.ok());
  assert(rejected.result.request_id == "corr-43");
  assert(rejected.result.client_order_id == "cl-43");
  assert(rejected.result.status == "err");
  assert(rejected.result.reason == "risk limit");
  assert(rejected.result.error.has_value());

  gateway.submit("{}", "opaque-signature", [](SubmitResult) {});
  const auto categorized = gateway.handle_response(
      R"({"id":44,"status":"err","category":"invalid_request"})");
  assert(categorized.status == WebSocketResponseStatus::delivered);
  assert(!categorized.result.ok());
  assert(categorized.result.status == "err");
  assert(categorized.result.reason == "invalid_request");
  assert(categorized.result.error.has_value());

  WebSocketConfig malformed_config;
  malformed_config.first_request_id = 45U;
  HyperliquidWebSocketGateway malformed_gateway(io, malformed_config);
  malformed_gateway.submit("{}", "opaque-signature", [](SubmitResult) {});
  const auto malformed = malformed_gateway.handle_response("not-json");
  assert(malformed.status == WebSocketResponseStatus::malformed);
  assert(malformed.id == 0U);
  assert(malformed_gateway.pending_size() == 1U);
  malformed_gateway.close();
}

ExchangeResponse accepted_response(std::string id) {
  ExchangeResponse response;
  response.id = std::move(id);
  response.accepted = true;
  response.error_category = ExchangeErrorCategory::none;
  response.decision.kind = ExchangeDecision::Kind::accepted;
  response.decision.status = "ok";
  return response;
}

ExchangeResponse rejected_response(std::string id, std::string reason) {
  ExchangeResponse response;
  response.id = std::move(id);
  response.decision.kind = ExchangeDecision::Kind::rejected;
  response.decision.status = "err";
  response.decision.reason = std::move(reason);
  response.error_category = ExchangeErrorCategory::upstream_http_error;
  response.error = "exchange rejected request";
  return response;
}

ExchangeResponse malformed_response(std::string id) {
  ExchangeResponse response;
  response.id = std::move(id);
  response.decision.kind = ExchangeDecision::Kind::malformed;
  response.decision.status = "malformed";
  response.decision.reason = "response body is malformed";
  response.error_category = ExchangeErrorCategory::response_parse_error;
  response.error = "malformed response";
  return response;
}

OrderGatewayRequestMetadata metadata(OrderGatewayEventKind kind) {
  OrderGatewayRequestMetadata value;
  value.account = "account-1";
  value.client_order_id = "client-1";
  value.exchange_order_id = "exchange-1";
  value.kind = kind;
  return value;
}

void test_adapter_maps_accepted_placement_and_fills() {
  auto placement_metadata = metadata(OrderGatewayEventKind::placement);
  placement_metadata.quantity = 10.0L;
  placement_metadata.sequence = 4U;
  const auto placement = OrderGatewayAdapter::to_event(
      accepted_response("corr-place"), placement_metadata);
  assert(placement.status == OrderStatus::open);
  assert(placement.event_id == "gateway:corr-place:placement:seq=4:accepted");
  assert(placement.quantity == 10.0L);
  assert(placement.filled_quantity == 0.0L);
  assert(placement.remaining_quantity == 0.0L);

  auto partial_metadata = metadata(OrderGatewayEventKind::fill);
  partial_metadata.quantity = 10.0L;
  partial_metadata.filled_quantity = 3.0L;
  partial_metadata.remaining_quantity = 7.0L;
  partial_metadata.sequence = 5U;
  const auto partial = OrderGatewayAdapter::to_event(
      accepted_response("corr-fill"), partial_metadata);
  assert(partial.status == OrderStatus::partially_filled);
  assert(partial.event_id == "gateway:corr-fill:fill:seq=5:accepted");

  auto full_metadata = partial_metadata;
  full_metadata.filled_quantity = 10.0L;
  full_metadata.remaining_quantity = 0.0L;
  full_metadata.sequence = 6U;
  const auto full = OrderGatewayAdapter::to_event(
      accepted_response("corr-fill"), full_metadata);
  assert(full.status == OrderStatus::filled);
  assert(full.event_id == "gateway:corr-fill:fill:seq=6:accepted");
}

void test_adapter_maps_cancel_rejection_and_malformed_response() {
  auto cancel_metadata = metadata(OrderGatewayEventKind::cancel);
  cancel_metadata.sequence = 7U;
  const auto canceled = OrderGatewayAdapter::to_event(
      accepted_response("corr-cancel"), cancel_metadata);
  assert(canceled.status == OrderStatus::canceled);
  assert(canceled.event_id == "gateway:corr-cancel:cancel:seq=7:accepted");

  auto rejected_metadata = metadata(OrderGatewayEventKind::placement);
  rejected_metadata.sequence = 8U;
  const auto rejected = OrderGatewayAdapter::to_event(
      rejected_response("corr-reject", "insufficient margin"),
      rejected_metadata);
  assert(rejected.status == OrderStatus::rejected);
  assert(rejected.event_id == "gateway:corr-reject:placement:seq=8:rejected");

  auto malformed_metadata = metadata(OrderGatewayEventKind::placement);
  malformed_metadata.sequence = 9U;
  const auto malformed = OrderGatewayAdapter::to_event(
      malformed_response("corr-malformed"), malformed_metadata);
  assert(malformed.status == OrderStatus::rejected);
  assert(malformed.event_id ==
         "gateway:corr-malformed:placement:seq=9:parse-error");
}

void test_event_ids_are_stable_and_raw_response_is_bounded_redacted() {
  const auto response = accepted_response("corr-stable");
  auto value = metadata(OrderGatewayEventKind::placement);
  value.sequence = 10U;
  const auto first = OrderGatewayAdapter::to_event(response, value);
  const auto second = OrderGatewayAdapter::to_event(response, value);
  assert(first.event_id == second.event_id);

  value.sequence = 11U;
  const auto next = OrderGatewayAdapter::to_event(response, value);
  assert(next.event_id != first.event_id);

  const auto safe = OrderGatewayAdapter::bounded_raw_response("short body", 32U);
  assert(safe.has_value());
  assert(*safe == "short body");
  assert(!OrderGatewayAdapter::bounded_raw_response("", 32U).has_value());
  assert(!OrderGatewayAdapter::bounded_raw_response("0123456789", 5U).has_value());
  assert(!OrderGatewayAdapter::bounded_raw_response(
                     R"({"private_key":"do-not-retain"})", 4096U)
                .has_value());
  assert(!OrderGatewayAdapter::bounded_raw_response(
                     R"({"signature":"do-not-retain"})", 4096U)
                .has_value());
}

hyperliquid::SubmissionContext fidelity_context(
    hyperliquid::SubmissionPhase phase =
        hyperliquid::SubmissionPhase::awaiting_reply) {
  auto principal = central::PrincipalId::parse("principal-fidelity");
  assert(principal);
  return hyperliquid::SubmissionContext{
      hyperliquid::OutcomeCorrelation{
          std::move(*principal), "request-fidelity", "client-fidelity",
          std::nullopt, 77U},
      OrderGatewayEventKind::placement,
      phase,
      {},
      std::nullopt,
  };
}

void test_decimal_quantity_is_bounded_exact_and_canonical() {
  using hyperliquid::OutcomeReason;
  using hyperliquid::parse_decimal_quantity;

  const auto zero = parse_decimal_quantity("0");
  assert(zero);
  assert(zero->value == "0");
  const auto normalized = parse_decimal_quantity("00012.34000");
  assert(normalized);
  assert(normalized->value == "12.34");
  const auto max = parse_decimal_quantity(std::string(64U, '9'));
  assert(max);
  assert(max->value.size() == 64U);

  for (const std::string invalid :
       {"", "-0", "+1", ".1", "1.", "1e2", "nan", "inf", "1..0"}) {
    const auto parsed = parse_decimal_quantity(invalid);
    assert(!parsed);
    assert(parsed.error() == OutcomeReason::invalid_quantity);
  }
  const auto overlong = parse_decimal_quantity(std::string(65U, '9'));
  assert(!overlong);
  assert(overlong.error() == OutcomeReason::invalid_quantity);
}

void test_canonical_ack_preserves_absence_and_reserved_identity() {
  const hyperliquid::ParsedExchangeResponse response{
      77U,
      std::nullopt,
      false,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      {},
      std::nullopt,
  };
  const auto outcome =
      OrderGatewayAdapter::normalize_exchange(fidelity_context(), response);
  assert(outcome);
  assert(outcome->outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);
  assert(outcome->source == hyperliquid::OutcomeSource::exchange_response);
  assert(outcome->correlation.request_id == "request-fidelity");
  assert(outcome->correlation.client_order_id == "client-fidelity");
  assert(!outcome->correlation.exchange_order_id);
  assert(!outcome->quantities.quantity);
  assert(!outcome->quantities.filled);
  assert(!outcome->quantities.remaining);
  assert(!outcome->exchange_sequence);
  assert(outcome->reconciliation_required);
  assert(!outcome->simulated);
}

void test_persisted_outcome_retains_exact_committed_response() {
  auto normalized =
      OrderGatewayAdapter::normalize_local_rejection(
          fidelity_context(hyperliquid::SubmissionPhase::reserved),
          hyperliquid::OutcomeFailureCategory::validation,
          hyperliquid::OutcomeReason::invalid_request);
  const std::string committed =
      R"({"schema_version":2,"error":"invalid_request"})";
  const hyperliquid::PersistedOrderOutcome persisted{
      std::move(normalized), 123U, committed};
  assert(persisted.durable_sequence == 123U);
  assert(persisted.response_json == committed);
  assert(persisted.normalized.correlation.request_id ==
         "request-fidelity");
}

}  // namespace

int main() {
  test_submit_result_defaults_and_aggregate_compatibility();
  test_websocket_parser_propagates_top_level_metadata();
  test_websocket_parser_preserves_missing_metadata_defaults();
  test_websocket_parser_rejection_reason_and_malformed_response();
  test_adapter_maps_accepted_placement_and_fills();
  test_adapter_maps_cancel_rejection_and_malformed_response();
  test_event_ids_are_stable_and_raw_response_is_bounded_redacted();
  test_decimal_quantity_is_bounded_exact_and_canonical();
  test_canonical_ack_preserves_absence_and_reserved_identity();
  test_persisted_outcome_retains_exact_committed_response();
}
