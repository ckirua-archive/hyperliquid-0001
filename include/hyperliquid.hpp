#pragma once
#include "authenticated_connection.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyperliquid {

// Hyperliquid's action wire format uses decimal numbers encoded as strings.  Keeping
// them as strings avoids a lossy binary floating-point round trip before signing.
struct OrderRequest {
  std::int64_t asset{-1};
  bool is_buy{false};
  std::string price;
  std::string size;
  bool reduce_only{false};
  std::string time_in_force{"Gtc"};
};

struct CancelRequest {
  std::int64_t asset{-1};
  std::uint64_t order_id{0};
};

// A modify/amend action identifies the existing order and supplies a complete
// replacement limit order.  Partial updates are intentionally not represented.
struct AmendRequest {
  std::uint64_t order_id{0};
  OrderRequest order;
};

using ModifyRequest = AmendRequest;

struct BatchOrderRequest {
  std::vector<OrderRequest> orders;
};

using BatchPlaceRequest = BatchOrderRequest;

struct BatchCancelRequest {
  std::vector<CancelRequest> cancels;
};

enum class ErrorCode {
  invalid_asset,
  missing_price,
  invalid_price,
  missing_size,
  invalid_size,
  invalid_time_in_force,
  invalid_order_id,
  empty_batch,
  invalid_batch,
  signer_unavailable,
  signing_failed,
  gateway_unavailable,
  callback_unavailable,
};

// Stable categories describe the failure boundary independently of the
// legacy ErrorCode taxonomy.
enum class FailureCategory {
  validation,
  signing,
  timeout,
  dns,
  tcp,
  tls,
  websocket,
  exchange_rejection,
  malformed_response,
  shutdown,
  capacity,
  unknown,
};

[[nodiscard]] std::string_view to_string(FailureCategory category) noexcept;

enum class CanonicalOrderOutcome : std::uint8_t {
  accepted,
  open,
  partially_filled,
  filled,
  canceled,
  rejected,
  indeterminate,
};

enum class OutcomeSource : std::uint8_t {
  exchange_response,
  local_pre_submit,
  transport_failure,
  timeout,
  simulation,
  reconciliation,
};

enum class SubmissionPhase : std::uint8_t {
  reserved,
  queued,
  write_started,
  awaiting_reply,
};

enum class OutcomeFailureCategory : std::uint8_t {
  none,
  validation,
  identity,
  reservation,
  risk,
  signing,
  capacity,
  dns,
  tcp,
  tls,
  websocket,
  timeout,
  shutdown,
  exchange_rejection,
  malformed_response,
  correlation,
  persistence,
  reconciliation,
  internal,
};

enum class OutcomeReason : std::uint16_t {
  none,
  acknowledged,
  resting,
  partial_fill,
  full_fill,
  canceled_by_exchange,
  exchange_rejected,
  invalid_request,
  unauthorized_principal,
  duplicate_request,
  ownership_conflict,
  risk_rejected,
  signer_unavailable,
  signing_failed,
  gateway_capacity,
  gateway_shutdown,
  dns_failure,
  tcp_failure,
  tls_failure,
  websocket_failure,
  response_timeout,
  malformed_json,
  missing_transport_id,
  unknown_transport_id,
  correlation_mismatch,
  unsupported_status,
  invalid_identifier,
  invalid_quantity,
  quantity_status_conflict,
  invalid_sequence,
  stale_sequence,
  conflicting_terminal_state,
  persistence_unavailable,
  reconciliation_unresolved,
  internal_error,
};

[[nodiscard]] constexpr std::string_view to_string(
    CanonicalOrderOutcome outcome) noexcept {
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
      return "accepted";
    case CanonicalOrderOutcome::open:
      return "open";
    case CanonicalOrderOutcome::partially_filled:
      return "partially_filled";
    case CanonicalOrderOutcome::filled:
      return "filled";
    case CanonicalOrderOutcome::canceled:
      return "canceled";
    case CanonicalOrderOutcome::rejected:
      return "rejected";
    case CanonicalOrderOutcome::indeterminate:
      return "indeterminate";
  }
  return "indeterminate";
}

[[nodiscard]] constexpr std::string_view to_string(
    OutcomeSource source) noexcept {
  switch (source) {
    case OutcomeSource::exchange_response:
      return "exchange_response";
    case OutcomeSource::local_pre_submit:
      return "local_pre_submit";
    case OutcomeSource::transport_failure:
      return "transport_failure";
    case OutcomeSource::timeout:
      return "timeout";
    case OutcomeSource::simulation:
      return "simulation";
    case OutcomeSource::reconciliation:
      return "reconciliation";
  }
  return "reconciliation";
}

[[nodiscard]] constexpr std::string_view to_string(
    SubmissionPhase phase) noexcept {
  switch (phase) {
    case SubmissionPhase::reserved:
      return "reserved";
    case SubmissionPhase::queued:
      return "queued";
    case SubmissionPhase::write_started:
      return "write_started";
    case SubmissionPhase::awaiting_reply:
      return "awaiting_reply";
  }
  return "reserved";
}

[[nodiscard]] constexpr std::string_view to_string(
    OutcomeFailureCategory category) noexcept {
  switch (category) {
    case OutcomeFailureCategory::none:
      return "none";
    case OutcomeFailureCategory::validation:
      return "validation";
    case OutcomeFailureCategory::identity:
      return "identity";
    case OutcomeFailureCategory::reservation:
      return "reservation";
    case OutcomeFailureCategory::risk:
      return "risk";
    case OutcomeFailureCategory::signing:
      return "signing";
    case OutcomeFailureCategory::capacity:
      return "capacity";
    case OutcomeFailureCategory::dns:
      return "dns";
    case OutcomeFailureCategory::tcp:
      return "tcp";
    case OutcomeFailureCategory::tls:
      return "tls";
    case OutcomeFailureCategory::websocket:
      return "websocket";
    case OutcomeFailureCategory::timeout:
      return "timeout";
    case OutcomeFailureCategory::shutdown:
      return "shutdown";
    case OutcomeFailureCategory::exchange_rejection:
      return "exchange_rejection";
    case OutcomeFailureCategory::malformed_response:
      return "malformed_response";
    case OutcomeFailureCategory::correlation:
      return "correlation";
    case OutcomeFailureCategory::persistence:
      return "persistence";
    case OutcomeFailureCategory::reconciliation:
      return "reconciliation";
    case OutcomeFailureCategory::internal:
      return "internal";
  }
  return "internal";
}

[[nodiscard]] constexpr std::string_view to_string(
    OutcomeReason reason) noexcept {
  switch (reason) {
    case OutcomeReason::none:
      return "none";
    case OutcomeReason::acknowledged:
      return "acknowledged";
    case OutcomeReason::resting:
      return "resting";
    case OutcomeReason::partial_fill:
      return "partial_fill";
    case OutcomeReason::full_fill:
      return "full_fill";
    case OutcomeReason::canceled_by_exchange:
      return "canceled_by_exchange";
    case OutcomeReason::exchange_rejected:
      return "exchange_rejected";
    case OutcomeReason::invalid_request:
      return "invalid_request";
    case OutcomeReason::unauthorized_principal:
      return "unauthorized_principal";
    case OutcomeReason::duplicate_request:
      return "duplicate_request";
    case OutcomeReason::ownership_conflict:
      return "ownership_conflict";
    case OutcomeReason::risk_rejected:
      return "risk_rejected";
    case OutcomeReason::signer_unavailable:
      return "signer_unavailable";
    case OutcomeReason::signing_failed:
      return "signing_failed";
    case OutcomeReason::gateway_capacity:
      return "gateway_capacity";
    case OutcomeReason::gateway_shutdown:
      return "gateway_shutdown";
    case OutcomeReason::dns_failure:
      return "dns_failure";
    case OutcomeReason::tcp_failure:
      return "tcp_failure";
    case OutcomeReason::tls_failure:
      return "tls_failure";
    case OutcomeReason::websocket_failure:
      return "websocket_failure";
    case OutcomeReason::response_timeout:
      return "response_timeout";
    case OutcomeReason::malformed_json:
      return "malformed_json";
    case OutcomeReason::missing_transport_id:
      return "missing_transport_id";
    case OutcomeReason::unknown_transport_id:
      return "unknown_transport_id";
    case OutcomeReason::correlation_mismatch:
      return "correlation_mismatch";
    case OutcomeReason::unsupported_status:
      return "unsupported_status";
    case OutcomeReason::invalid_identifier:
      return "invalid_identifier";
    case OutcomeReason::invalid_quantity:
      return "invalid_quantity";
    case OutcomeReason::quantity_status_conflict:
      return "quantity_status_conflict";
    case OutcomeReason::invalid_sequence:
      return "invalid_sequence";
    case OutcomeReason::stale_sequence:
      return "stale_sequence";
    case OutcomeReason::conflicting_terminal_state:
      return "conflicting_terminal_state";
    case OutcomeReason::persistence_unavailable:
      return "persistence_unavailable";
    case OutcomeReason::reconciliation_unresolved:
      return "reconciliation_unresolved";
    case OutcomeReason::internal_error:
      return "internal_error";
  }
  return "internal_error";
}

// Exact normalized base-asset decimal. Canonical values are at most 64 bytes
// and never contain an exponent, sign, redundant leading zero, trailing
// fractional zero, or negative zero.
struct DecimalQuantity {
  static constexpr std::size_t max_size = 64;
  std::string value;
  friend bool operator==(const DecimalQuantity&, const DecimalQuantity&) =
      default;
};

[[nodiscard]] inline std::expected<DecimalQuantity, OutcomeReason>
parse_decimal_quantity(std::string_view value) {
  if (value.empty() || value.size() > DecimalQuantity::max_size) {
    return std::unexpected(OutcomeReason::invalid_quantity);
  }

  std::size_t decimal_point = value.size();
  for (std::size_t index = 0; index < value.size(); ++index) {
    const char character = value[index];
    if (character == '.') {
      if (decimal_point != value.size() || index == 0 ||
          index + 1 == value.size()) {
        return std::unexpected(OutcomeReason::invalid_quantity);
      }
      decimal_point = index;
      continue;
    }
    if (character < '0' || character > '9') {
      return std::unexpected(OutcomeReason::invalid_quantity);
    }
  }

  const std::size_t integer_end =
      decimal_point == value.size() ? value.size() : decimal_point;
  std::size_t integer_begin = 0;
  while (integer_begin + 1 < integer_end &&
         value[integer_begin] == '0') {
    ++integer_begin;
  }

  std::size_t fraction_end = value.size();
  if (decimal_point != value.size()) {
    while (fraction_end > decimal_point + 1 &&
           value[fraction_end - 1] == '0') {
      --fraction_end;
    }
    if (fraction_end == decimal_point + 1) {
      fraction_end = decimal_point;
    }
  }

  std::string canonical;
  canonical.reserve(fraction_end - integer_begin);
  canonical.append(value.substr(integer_begin, integer_end - integer_begin));
  if (fraction_end > decimal_point) {
    canonical.push_back('.');
    canonical.append(
        value.substr(decimal_point + 1, fraction_end - decimal_point - 1));
  }
  return DecimalQuantity{std::move(canonical)};
}

struct OutcomeCorrelation {
  central::PrincipalId principal_id;
  std::string request_id;
  std::string client_order_id;
  std::optional<std::string> exchange_order_id;
  std::uint64_t transport_id;
  friend bool operator==(const OutcomeCorrelation&, const OutcomeCorrelation&) =
      default;
};

struct OutcomeQuantities {
  std::optional<DecimalQuantity> quantity;
  std::optional<DecimalQuantity> filled;
  std::optional<DecimalQuantity> remaining;
  friend bool operator==(const OutcomeQuantities&, const OutcomeQuantities&) =
      default;
};

struct NormalizedOrderOutcome {
  CanonicalOrderOutcome outcome;
  OutcomeSource source;
  OutcomeFailureCategory failure_category;
  OutcomeReason reason;
  OutcomeCorrelation correlation;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
  SubmissionPhase submission_phase;
  bool retryable;
  bool reconciliation_required;
  bool simulated;
  friend bool operator==(const NormalizedOrderOutcome&,
                         const NormalizedOrderOutcome&) = default;
};

struct PersistedOrderOutcome {
  NormalizedOrderOutcome normalized;
  std::uint64_t durable_sequence;
  std::string response_json;
  friend bool operator==(const PersistedOrderOutcome&,
                         const PersistedOrderOutcome&) = default;
};

using NormalizedOutcomeCallback =
    std::function<void(NormalizedOrderOutcome)>;


struct Error {
  ErrorCode code;
  std::string message;
  FailureCategory category{FailureCategory::unknown};
};

[[nodiscard]] bool operator==(const Error&, const Error&) noexcept;

// Returns no value when valid and a stable, machine-readable error otherwise.
[[nodiscard]] std::optional<Error> validate(const OrderRequest& request);
[[nodiscard]] std::optional<Error> validate(const CancelRequest& request);

[[nodiscard]] std::optional<Error> validate(const AmendRequest& request);
[[nodiscard]] std::optional<Error> validate(const BatchOrderRequest& request);
[[nodiscard]] std::optional<Error> validate(const BatchCancelRequest& request);
// Escapes a UTF-8 string according to JSON string rules.  The input is not
// otherwise interpreted or normalized.
[[nodiscard]] std::string escape_json_string(std::string_view value);

// Deterministic Hyperliquid exchange action payloads.  They contain no nonce,
// signature, or transport-specific fields; those belong to the injected boundary.
[[nodiscard]] std::optional<Error> order_payload(const OrderRequest& request,
                                                 std::string& payload);
[[nodiscard]] std::optional<Error> cancel_payload(const CancelRequest& request,
                                                  std::string& payload);
[[nodiscard]] std::optional<Error> amend_payload(const AmendRequest& request,
                                                 std::string& payload);
[[nodiscard]] std::optional<Error> batch_order_payload(
    const BatchOrderRequest& request, std::string& payload);
[[nodiscard]] std::optional<Error> batch_cancel_payload(
    const BatchCancelRequest& request, std::string& payload);

// Descriptive aliases retained for callers that use the command terminology.
[[nodiscard]] std::optional<Error> modify_payload(const ModifyRequest& request,
                                                  std::string& payload);
[[nodiscard]] std::optional<Error> batch_place_payload(
    const BatchPlaceRequest& request, std::string& payload);

struct SignResult {
  std::string signature;
  std::optional<Error> error;
  [[nodiscard]] bool ok() const noexcept { return !error.has_value(); }
};

// Signing is deliberately an injected concern.  This interface does not make
// cryptographic claims and has no dependency on a particular signing library.
class Signer {
 public:
  virtual ~Signer() = default;
  [[nodiscard]] virtual SignResult sign(std::string_view payload) = 0;
};

struct SubmitResult {
  bool accepted{false};
  std::optional<Error> error;

  // Correlation and order identifiers; empty when the response omits them.
  std::string request_id;
  std::string exchange_order_id;
  std::string client_order_id;
  // Bounded, redacted textual metadata only; raw responses and credentials are
  // never retained in this result.
  std::string status;
  std::string reason;
  // Quantities are base-asset units; zero means the response omitted the value.
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  // Exchange sequence number; zero means unavailable.
  std::uint64_t sequence{0};
  FailureCategory category{FailureCategory::unknown};

  [[nodiscard]] bool ok() const noexcept { return accepted && !error.has_value(); }
};

using SubmitCallback = std::function<void(SubmitResult)>;

// A gateway owns transport and exchange response handling.  Implementations must
// call callback when the submission receives a definitive result; this boundary
// never performs network I/O itself.
class ExchangeGateway {
 public:
  virtual ~ExchangeGateway() = default;
  virtual void submit(std::string payload, std::string signature,
                      SubmitCallback callback) = 0;
};

// Validates, serializes, signs, and delegates an action.  A successful return
// from submit_* means only that the gateway was invoked; acceptance is reported
// exclusively through SubmitCallback.
class PrivateActionBoundary {
 public:
  PrivateActionBoundary(Signer* signer, ExchangeGateway* gateway) noexcept;

  // The callback is required even for immediate failures, so callers never infer
  // acceptance from a missing callback or from a void return.
  void submit_order(const OrderRequest& request, SubmitCallback callback) const;
  void submit_cancel(const CancelRequest& request, SubmitCallback callback) const;

 private:
  void submit_payload(std::string payload, SubmitCallback callback) const;

  Signer* signer_;
  ExchangeGateway* gateway_;
};

}  // namespace hyperliquid
