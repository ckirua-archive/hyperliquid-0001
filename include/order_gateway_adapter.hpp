#pragma once

#include "exchange_gateway.hpp"
#include "hyperliquid.hpp"

#include "order_state.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <vector>

namespace hyperliquid {

// Metadata needed to turn a gateway result into an order event. It deliberately
// contains no request body, signature, credential, or key material.
enum class OrderGatewayEventKind {
  placement,
  fill,
  cancel,
};

[[nodiscard]] constexpr std::string_view to_string(
    OrderGatewayEventKind kind) noexcept {
  switch (kind) {
    case OrderGatewayEventKind::placement:
      return "placement";
    case OrderGatewayEventKind::fill:
      return "fill";
    case OrderGatewayEventKind::cancel:
      return "cancel";
  }
  return "placement";
}

struct OrderGatewayRequestMetadata {
  std::string account;
  std::string client_order_id;
  std::string exchange_order_id;
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  std::uint64_t sequence{0};
  OrderGatewayEventKind kind{OrderGatewayEventKind::placement};
};

// A typed open-order snapshot record. The shape mirrors the state model and
// carries identifiers and quantities only; it is never a signed exchange
// request or a network response buffer.
struct OpenOrderRecord {
  std::string account;
  std::string client_order_id;
  OrderStatus status{OrderStatus::open};
  std::string exchange_order_id;
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  std::uint64_t sequence{0};

  [[nodiscard]] OrderRecord to_order_record() const;
};

// Names used by callers that describe the same gateway-side snapshot type.
using GatewayOpenOrder = OpenOrderRecord;
using OrderGatewayOpenOrder = OpenOrderRecord;

// Pure conversion boundary between the typed exchange gateway and the order
// state model. This class performs no I/O and retains no request or response.
class OrderGatewayAdapter final {
 public:
  // Raw response text is diagnostic-only and is never included in OrderEvent.
  // The optional helper below refuses unbounded or obviously secret content.
  static constexpr std::size_t max_raw_response_bytes = 4096U;

  [[nodiscard]] static OrderEvent to_event(
      const transport::ExchangeResponse& response,
      const OrderGatewayRequestMetadata& metadata);

  [[nodiscard]] static OrderEvent to_event(
      const SubmitResult& result,
      const OrderGatewayRequestMetadata& metadata);

  [[nodiscard]] static OrderEvent event_from_response(
      const transport::ExchangeResponse& response,
      const OrderGatewayRequestMetadata& metadata) {
    return to_event(response, metadata);
  }
  [[nodiscard]] static OrderEvent event_from_response(
      const SubmitResult& result,
      const OrderGatewayRequestMetadata& metadata) {
    return to_event(result, metadata);
  }


  // Returns a bounded diagnostic copy only for response text that does not
  // contain key/signature material. No signed request payload is accepted by
  // this API, so it can never be retained by the adapter.
  [[nodiscard]] static std::optional<std::string> bounded_raw_response(
      std::string_view raw_response, std::size_t max_bytes);

  [[nodiscard]] static std::optional<std::string> bounded_raw_response(
      const transport::ExchangeResponse& response);

  [[nodiscard]] static std::vector<OrderRecord> reconciliation_input(
      const std::vector<OpenOrderRecord>& open_orders);

  [[nodiscard]] static std::vector<OrderRecord> to_reconciliation_input(
      const std::vector<OpenOrderRecord>& open_orders) {
    return reconciliation_input(open_orders);
  }

  [[nodiscard]] static ReconciliationResult reconcile(
      OrderStateModel& model,
      const std::vector<OpenOrderRecord>& open_orders);
};

}  // namespace hyperliquid
