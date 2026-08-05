#include "order_gateway_adapter.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>

namespace hyperliquid {
namespace {

using transport::ExchangeDecision;
using transport::ExchangeErrorCategory;
using transport::ExchangeResponse;

[[nodiscard]] bool contains_marker(std::string_view value,
                                   std::string_view marker) noexcept {
  if (marker.empty() || marker.size() > value.size()) return false;
  for (std::size_t offset = 0U; offset + marker.size() <= value.size(); ++offset) {
    bool equal = true;
    for (std::size_t index = 0U; index < marker.size(); ++index) {
      const auto left = static_cast<unsigned char>(value[offset + index]);
      const auto right = static_cast<unsigned char>(marker[index]);
      if (std::tolower(left) != std::tolower(right)) {
        equal = false;
        break;
      }
    }
    if (equal) return true;
  }
  return false;
}

[[nodiscard]] bool appears_secret(std::string_view value) noexcept {
  // The adapter accepts response text only. Refuse common credential and
  // signing fields anyway so diagnostic retention cannot become a secret sink.
  constexpr std::string_view markers[] = {"private_key", "privatekey", "secret",
                                           "signed_json", "signature", "api_key",
                                           "apikey"};
  return std::ranges::any_of(markers, [&](const std::string_view marker) {
    return contains_marker(value, marker);
  });
}

enum class Outcome { accepted, rejected, parse_error, transport_error };
[[nodiscard]] Outcome outcome_for(const ExchangeResponse& response) noexcept {
  if (response.error_category == ExchangeErrorCategory::transport_failure)
    return Outcome::transport_error;
  if (response.error_category == ExchangeErrorCategory::response_parse_error ||
      response.decision.kind == ExchangeDecision::Kind::malformed)
    return Outcome::parse_error;
  if (response.ok()) return Outcome::accepted;
  return Outcome::rejected;
}

[[nodiscard]] std::string_view outcome_name(Outcome outcome) noexcept {
  switch (outcome) {
    case Outcome::accepted:
      return "accepted";
    case Outcome::rejected:
      return "rejected";
    case Outcome::parse_error:
      return "parse-error";
    case Outcome::transport_error:
      return "transport-error";
  }
  return "rejected";
}

[[nodiscard]] OrderStatus status_for(
    Outcome outcome, const OrderGatewayRequestMetadata& metadata) noexcept {
  if (outcome != Outcome::accepted) return OrderStatus::rejected;

  switch (metadata.kind) {
    case OrderGatewayEventKind::placement:
      return OrderStatus::open;
    case OrderGatewayEventKind::cancel:
      return OrderStatus::canceled;
    case OrderGatewayEventKind::fill:
      // A fill with complete quantities is terminal. If only a positive
      // partial quantity is available, retain the active partial state; zero
      // quantities preserve the placement-compatible open state.
      if (metadata.quantity > 0.0L &&
          (metadata.filled_quantity >= metadata.quantity ||
           metadata.remaining_quantity <= 0.0L)) {
        return OrderStatus::filled;
      }
      if (metadata.filled_quantity > 0.0L ||
          (metadata.quantity > 0.0L &&
           metadata.remaining_quantity < metadata.quantity)) {
        return OrderStatus::partially_filled;
      }
      return OrderStatus::open;
  }
  return OrderStatus::rejected;
}

[[nodiscard]] std::string make_event_id(
    const ExchangeResponse& response,
    const OrderGatewayRequestMetadata& metadata,
    Outcome outcome) {
  std::string id;
  id.reserve(response.id.size() + metadata.account.size() +
             metadata.client_order_id.size() + 64U);
  id = "gateway:";
  if (!response.id.empty()) {
    id += response.id;
  } else {
    id += "missing:";
    id += metadata.account;
    id += ':';
    id += metadata.client_order_id;
  }
  id += ':';
  id += to_string(metadata.kind);
  id += ":seq=";
  id += std::to_string(metadata.sequence);
  id += ':';
  id += outcome_name(outcome);
  return id;
}
[[nodiscard]] long double result_or_metadata(long double result_value,
                                              long double metadata_value) noexcept {
  return result_value != 0.0L ? result_value : metadata_value;
}

[[nodiscard]] std::string result_or_metadata(const std::string& result_value,
                                             const std::string& metadata_value) {
  return result_value.empty() ? metadata_value : result_value;
}

[[nodiscard]] OrderStatus status_for(
    const SubmitResult& result, const OrderGatewayRequestMetadata& metadata,
    long double quantity, long double filled_quantity,
    long double remaining_quantity) noexcept {
  if (!result.ok()) return OrderStatus::rejected;

  const bool canceled = metadata.kind == OrderGatewayEventKind::cancel ||
                        contains_marker(result.status, "cancel");
  if (canceled) return OrderStatus::canceled;

  const bool explicitly_filled = contains_marker(result.status, "filled") ||
                                 contains_marker(result.status, "full");
  const bool explicitly_partial = contains_marker(result.status, "partial");
  const bool has_complete_quantities =
      (quantity > 0.0L && filled_quantity >= quantity) ||
      (quantity > 0.0L && remaining_quantity <= 0.0L);
  const bool has_partial_quantities =
      (filled_quantity > 0.0L && remaining_quantity > 0.0L) ||
      (quantity > 0.0L && filled_quantity > 0.0L &&
       filled_quantity < quantity) ||
      (quantity > 0.0L && remaining_quantity > 0.0L &&
       remaining_quantity < quantity);

  if (explicitly_filled || has_complete_quantities)
    return OrderStatus::filled;
  if (explicitly_partial || has_partial_quantities)
    return OrderStatus::partially_filled;
  return OrderStatus::open;
}

[[nodiscard]] std::string submit_event_id(
    const SubmitResult& result, const OrderGatewayRequestMetadata& metadata,
    std::string_view client_order_id, std::string_view exchange_order_id,
    std::uint64_t sequence) {
  std::string id{"gateway:"};
  if (!result.request_id.empty()) {
    id += result.request_id;
  } else {
    id += "missing:";
    id += metadata.account;
    id += ':';
    id += client_order_id;
    id += ':';
    id += exchange_order_id;
  }
  id += ':';
  id += to_string(metadata.kind);
  id += ":seq=";
  id += std::to_string(sequence);
  id += result.ok() ? ":accepted" : ":rejected";
  return id;
}




}  // namespace

OrderRecord OpenOrderRecord::to_order_record() const {
  OrderRecord result;
  result.account = account;
  result.client_order_id = client_order_id;
  result.status = status;
  result.exchange_order_id = exchange_order_id;
  result.quantity = quantity;
  result.filled_quantity = filled_quantity;
  result.remaining_quantity = remaining_quantity;
  result.sequence = sequence;
  return result;
}

OrderEvent OrderGatewayAdapter::to_event(
    const transport::ExchangeResponse& response,
    const OrderGatewayRequestMetadata& metadata) {
  const Outcome outcome = outcome_for(response);
  OrderEvent event(metadata.account, metadata.client_order_id,
                   status_for(outcome, metadata),
                   make_event_id(response, metadata, outcome));
  event.exchange_order_id = metadata.exchange_order_id;
  event.quantity = metadata.quantity;
  event.filled_quantity = metadata.filled_quantity;
  event.remaining_quantity = metadata.remaining_quantity;
  event.sequence = metadata.sequence;
  return event;
}
OrderEvent OrderGatewayAdapter::to_event(
    const SubmitResult& result, const OrderGatewayRequestMetadata& metadata) {
  const std::string client_order_id =
      result_or_metadata(result.client_order_id, metadata.client_order_id);
  const std::string exchange_order_id =
      result_or_metadata(result.exchange_order_id, metadata.exchange_order_id);
  const long double quantity =
      result_or_metadata(result.quantity, metadata.quantity);
  const long double filled_quantity =
      result_or_metadata(result.filled_quantity, metadata.filled_quantity);
  const long double remaining_quantity =
      result_or_metadata(result.remaining_quantity, metadata.remaining_quantity);
  const std::uint64_t sequence =
      result.sequence != 0U ? result.sequence : metadata.sequence;

  OrderEvent event(
      metadata.account, client_order_id,
      status_for(result, metadata, quantity, filled_quantity, remaining_quantity),
      submit_event_id(result, metadata, client_order_id, exchange_order_id,
                      sequence));
  event.exchange_order_id = exchange_order_id;
  event.quantity = quantity;
  event.filled_quantity = filled_quantity;
  event.remaining_quantity = remaining_quantity;
  event.sequence = sequence;
  return event;
}


std::optional<std::string> OrderGatewayAdapter::bounded_raw_response(
    std::string_view raw_response, std::size_t max_bytes) {
  if (raw_response.empty() || raw_response.size() > max_bytes ||
      appears_secret(raw_response))
    return std::nullopt;
  return std::string(raw_response);
}

std::optional<std::string> OrderGatewayAdapter::bounded_raw_response(
    const transport::ExchangeResponse& response) {
  return bounded_raw_response(response.exchange_body(), max_raw_response_bytes);
}

std::vector<OrderRecord> OrderGatewayAdapter::reconciliation_input(
    const std::vector<OpenOrderRecord>& open_orders) {
  std::vector<OrderRecord> result;
  result.reserve(open_orders.size());
  for (const auto& open_order : open_orders)
    result.push_back(open_order.to_order_record());
  return result;
}

ReconciliationResult OrderGatewayAdapter::reconcile(
    OrderStateModel& model, const std::vector<OpenOrderRecord>& open_orders) {
  const auto records = reconciliation_input(open_orders);
  return model.reconcile(records);
}

}  // namespace hyperliquid
