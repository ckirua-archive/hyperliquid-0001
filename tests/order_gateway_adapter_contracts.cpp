#include "order_gateway_adapter.hpp"

#include <cassert>
#include <string>

namespace {

using hyperliquid::OrderGatewayAdapter;
using hyperliquid::OrderGatewayEventKind;
using hyperliquid::OrderGatewayRequestMetadata;
using hyperliquid::OrderEventResult;
using hyperliquid::OrderStateModel;
using hyperliquid::OrderStatus;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeResponse;

ExchangeResponse accepted_response(const char* request_id) {
  ExchangeResponse response;
  response.id = request_id;
  response.accepted = true;
  response.error_category = ExchangeErrorCategory::none;
  response.decision.kind =
      hyperliquid::transport::ExchangeDecision::Kind::accepted;
  return response;
}

ExchangeResponse rejected_response(const char* request_id) {
  ExchangeResponse response;
  response.id = request_id;
  response.accepted = false;
  response.error_category = ExchangeErrorCategory::none;
  response.decision.kind =
      hyperliquid::transport::ExchangeDecision::Kind::rejected;
  return response;
}

OrderGatewayRequestMetadata base_metadata() {
  OrderGatewayRequestMetadata metadata;
  metadata.account = "account-1";
  metadata.client_order_id = "client-1";
  metadata.exchange_order_id = "exchange-1";
  return metadata;
}

void test_placement_maps_to_open() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::placement;
  metadata.sequence = 4U;

  const auto event = OrderGatewayAdapter::to_event(
      accepted_response("request-7"), metadata);
  assert(event.status == OrderStatus::open);
  assert(event.event_id == "gateway:request-7:placement:seq=4:accepted");
}

void test_fill_maps_to_partial_and_full() {
  auto partial_metadata = base_metadata();
  partial_metadata.kind = OrderGatewayEventKind::fill;
  partial_metadata.quantity = 10.0L;
  partial_metadata.filled_quantity = 3.0L;
  partial_metadata.remaining_quantity = 7.0L;
  partial_metadata.sequence = 5U;
  const auto partial = OrderGatewayAdapter::to_event(
      accepted_response("request-8"), partial_metadata);
  assert(partial.status == OrderStatus::partially_filled);
  assert(partial.event_id == "gateway:request-8:fill:seq=5:accepted");

  auto full_metadata = partial_metadata;
  full_metadata.filled_quantity = 10.0L;
  full_metadata.remaining_quantity = 0.0L;
  full_metadata.sequence = 6U;
  const auto full = OrderGatewayAdapter::to_event(
      accepted_response("request-8"), full_metadata);
  assert(full.status == OrderStatus::filled);
  assert(full.event_id == "gateway:request-8:fill:seq=6:accepted");
}

void test_cancel_maps_to_canceled() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::cancel;
  metadata.sequence = 9U;

  const auto event = OrderGatewayAdapter::to_event(
      accepted_response("request-9"), metadata);
  assert(event.status == OrderStatus::canceled);
  assert(event.event_id == "gateway:request-9:cancel:seq=9:accepted");
}

void test_rejection_preserves_rejected_mapping() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::fill;
  metadata.quantity = 10.0L;
  metadata.filled_quantity = 10.0L;
  metadata.sequence = 10U;

  const auto event = OrderGatewayAdapter::to_event(
      rejected_response("request-10"), metadata);
  assert(event.status == OrderStatus::rejected);
  assert(event.event_id == "gateway:request-10:fill:seq=10:rejected");
}

void test_event_ids_are_deterministic_and_model_deduplicates() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::placement;
  metadata.sequence = 11U;
  const auto response = accepted_response("request-11");
  const auto first = OrderGatewayAdapter::to_event(response, metadata);
  const auto second = OrderGatewayAdapter::to_event(response, metadata);
  assert(first.event_id == second.event_id);

  OrderStateModel model;
  assert(model.apply(first) == OrderEventResult::applied);
  assert(model.apply(second) == OrderEventResult::duplicate);

  auto next_metadata = metadata;
  next_metadata.sequence = 12U;
  const auto next = OrderGatewayAdapter::to_event(response, next_metadata);
  assert(next.event_id != first.event_id);
}

}  // namespace

int main() {
  test_placement_maps_to_open();
  test_fill_maps_to_partial_and_full();
  test_cancel_maps_to_canceled();
  test_rejection_preserves_rejected_mapping();
  test_event_ids_are_deterministic_and_model_deduplicates();
}
