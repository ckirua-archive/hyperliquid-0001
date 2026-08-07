#pragma once

#include "account_state.hpp"
#include "durable_order_store.hpp"
#include "order_gateway_adapter.hpp"
#include "order_state.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <span>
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

struct OpenOrderSnapshotRecord {
  std::string account;
  std::string client_order_id;
  OrderStatus status{OrderStatus::open};
  std::string exchange_order_id;
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  std::uint64_t sequence{0};
};

using OpenOrderSnapshot = std::vector<OpenOrderSnapshotRecord>;
using OpenOrderSnapshotParseResult =
    std::expected<OpenOrderSnapshot, OpenOrderSnapshotError>;
using OpenOrdersSnapshotResult = OpenOrderSnapshotParseResult;

// Parses a complete frontendOpenOrders response. The account is supplied by
// the authenticated caller rather than trusted from response data.
[[nodiscard]] OpenOrderSnapshotParseResult parse_open_orders_snapshot(
    std::string_view body, std::string_view account);

// Every upstream component is fetched in bounded pages. `complete == false`
// is valid evidence of an incomplete query, never evidence that an order is
// absent.
struct SnapshotQueryCoverage {
  std::size_t page_limit;
  std::size_t page_count;
  bool complete;
  friend bool operator==(const SnapshotQueryCoverage&,
                         const SnapshotQueryCoverage&) = default;
};

inline constexpr std::size_t reconciliation_max_page_limit = 256U;
inline constexpr std::size_t reconciliation_max_pages = 16U;
inline constexpr std::size_t reconciliation_max_records =
    reconciliation_max_page_limit * reconciliation_max_pages;

// A status/history fact is correlated only by these durable identifiers.
// `outcome == std::nullopt` records a successful authoritative lookup whose
// result did not establish an order state.
struct OrderEvidence {
  std::string account;
  ClientOrderId client_order_id;
  std::optional<ExchangeOrderId> exchange_order_id;
  std::optional<CanonicalOrderOutcome> outcome;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
  bool authoritative;
  ReconciliationEvidence durable_evidence;
  friend bool operator==(const OrderEvidence&, const OrderEvidence&) = default;
};

// Exact decimal facts captured with an authoritative open-order snapshot.
// Binary snapshot quantities below are used only for the legacy state-model
// projection; canonical reconciliation evidence always uses exact decimals.
struct OpenOrderQuantityFact {
  ClientOrderId client_order_id;
  ExchangeOrderId exchange_order_id;
  OutcomeQuantities quantities;
  friend bool operator==(const OpenOrderQuantityFact&,
                         const OpenOrderQuantityFact&) = default;
};

struct SnapshotBundle {
  std::string account;
  AccountBinding account_binding;
  std::uint64_t transport_generation;
  std::optional<std::uint64_t> exchange_watermark;
  std::chrono::steady_clock::time_point fetched_at;
  std::vector<OpenOrderSnapshotRecord> open_orders;
  std::vector<OrderEvidence> order_evidence;
  AccountStateSnapshot account_state;
  SnapshotQueryCoverage open_orders_coverage;
  SnapshotQueryCoverage order_evidence_coverage;
  std::optional<ReconciliationEvidence> open_orders_evidence;
  std::vector<OpenOrderQuantityFact> open_order_quantity_facts{};
};

// The caller supplies the current account/transport binding. This prevents a
// successfully fetched but stale callback from being prepared for commit.
struct ReconciliationBinding {
  std::string account;
  AccountBinding account_binding;
  std::uint64_t transport_generation;
  std::uint64_t snapshot_generation;
  friend bool operator==(const ReconciliationBinding&,
                         const ReconciliationBinding&) = default;
};

enum class ReconciliationErrorCode : std::uint8_t {
  invalid_binding,
  account_mismatch,
  stale_transport_generation,
  invalid_snapshot_generation,
  incomplete_snapshot,
  pagination_limit_exceeded,
  oversized_bundle,
  invalid_recovery_record,
  duplicate_recovery_record,
  invalid_snapshot_identity,
  contradictory_evidence,
  invalid_sequence,
  normalization_failure,
};

struct ReconciliationError {
  ReconciliationErrorCode code;
  std::optional<std::size_t> recovery_index;
  std::string message;
  friend bool operator==(const ReconciliationError&,
                         const ReconciliationError&) = default;
};

struct ReconciledRecoveryRecord {
  RequestKey request;
  ClientOrderKey client_order;
  ReconciliationObservation observation;
  NormalizedOrderOutcome outcome;
  std::optional<ReconciliationEvidence> durable_evidence;
  bool definitive;
  friend bool operator==(const ReconciledRecoveryRecord&,
                         const ReconciledRecoveryRecord&) = default;
};

struct InitialReconciliation {
  AccountStateSnapshot account_state;
  std::vector<ReconciledRecoveryRecord> recovered_requests;
  std::uint64_t snapshot_generation;
  bool reconciliation_complete;
};

[[nodiscard]] std::expected<InitialReconciliation, ReconciliationError>
prepare_initial_reconciliation(const SnapshotBundle& bundle,
                               std::span<const RecoveryRecord> recovery,
                               const ReconciliationBinding& expected);

// Temporary source-compatible entry point for the pre-W8/W9 composition root.
// New callers must supply ReconciliationBinding so stale callbacks are
// detectable.
[[nodiscard]] std::expected<InitialReconciliation, ReconciliationError>
prepare_initial_reconciliation(const SnapshotBundle& bundle,
                               std::span<const RecoveryRecord> recovery);

enum class ReconnectDisposition : std::uint8_t {
  record_definitive_outcome,
  hold_uncertain_no_replay,
};

struct ReconnectUncertainRequest {
  std::uint64_t transport_request_id;
  RecoveryRecord recovery;
};

struct ReconnectRecoveryDecision {
  std::uint64_t transport_request_id;
  ReconnectDisposition disposition;
  NormalizedOrderOutcome outcome;
  ReconciliationObservation observation;
  std::optional<ReconciliationEvidence> durable_evidence;
};

[[nodiscard]] std::expected<std::vector<ReconnectRecoveryDecision>,
                            ReconciliationError>
prepare_reconnect_reconciliation(
    const SnapshotBundle& bundle,
    std::span<const ReconnectUncertainRequest> uncertain,
    const ReconciliationBinding& expected);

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

