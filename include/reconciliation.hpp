#pragma once

#include "order_gateway_adapter.hpp"
#include "order_state.hpp"

#include <expected>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyperliquid {

// Parsing errors intentionally expose only a stable category and bounded
// diagnostic text. The source response body is never retained.
enum class OpenOrderSnapshotErrorCode {
  malformed_json,
  invalid_root,
  callback_unavailable,
  callback_failure,
  missing_field,
  invalid_identity,
  invalid_quantity,
  invalid_status,
  duplicate_identity,
  oversized_response,

  // Compatibility spellings for callers that use the shorter categories.
  malformed = malformed_json,
  invalid_number = invalid_quantity,
  missing_identity = invalid_identity,
  duplicate_identity_conflict = duplicate_identity,
};

struct OpenOrderSnapshotError {
  OpenOrderSnapshotErrorCode code{OpenOrderSnapshotErrorCode::malformed_json};
  std::string message;
};

using OpenOrderSnapshotRecord = OpenOrderRecord;
using OpenOrderSnapshot = std::vector<OpenOrderRecord>;
using OpenOrderSnapshotParseResult =
    std::expected<OpenOrderSnapshot, OpenOrderSnapshotError>;
using OpenOrdersSnapshotResult = OpenOrderSnapshotParseResult;

// Parses a complete frontendOpenOrders response. The account is supplied by
// the authenticated caller rather than trusted from response data.
[[nodiscard]] OpenOrderSnapshotParseResult parse_open_orders_snapshot(
    std::string_view body, std::string_view account);

class ReconciliationCoordinator final {
 public:
  using InfoPost = std::function<std::string(std::string)>;

  ReconciliationCoordinator(OrderStateModel& model, InfoPost info_post);
  ReconciliationCoordinator(InfoPost info_post, OrderStateModel& model)
      : ReconciliationCoordinator(model, std::move(info_post)) {}

  // Fetches and validates a complete snapshot before mutating the model. A
  // missing callback, callback exception, malformed response, or invalid
  // snapshot yields std::nullopt and leaves the model unchanged.
  [[nodiscard]] std::optional<ReconciliationResult> reconcile(
      std::string_view account) const;
  [[nodiscard]] std::optional<ReconciliationResult> reconcile_open_orders(
      std::string_view account) const {
    return reconcile(account);
  }
  [[nodiscard]] std::optional<ReconciliationResult> fetch_and_reconcile(
      std::string_view account) const {
    return reconcile(account);
  }

  [[nodiscard]] const std::optional<OpenOrderSnapshotError>& last_error()
      const noexcept {
    return last_error_;
  }

 private:
  OrderStateModel& model_;
  InfoPost info_post_;
  mutable std::optional<OpenOrderSnapshotError> last_error_;
};

}  // namespace hyperliquid

