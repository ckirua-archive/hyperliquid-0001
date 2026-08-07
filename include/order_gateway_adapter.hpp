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

// Closed action kind used by canonical normalization. It carries no request
// body, signature, credential, key material, or transport response buffer.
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


struct SubmissionContext {
  OutcomeCorrelation correlation;
  OrderGatewayEventKind kind;
  SubmissionPhase phase;
  OutcomeQuantities requested_quantities;
  std::optional<std::uint64_t> last_exchange_sequence;
  std::optional<NormalizedOrderOutcome> last_committed_outcome;
};

struct ParsedExchangeResponse {
  std::uint64_t transport_id;
  std::optional<std::string> disposition;
  bool explicit_rejection;
  std::optional<std::string> exchange_error_code;
  std::optional<std::string> body_request_id;
  std::optional<std::string> body_client_order_id;
  std::optional<std::string> exchange_order_id;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
};

struct WireParseFailure {
  OutcomeReason reason;
  std::optional<std::uint64_t> transport_id;
};

struct ReconciliationObservation {
  std::optional<CanonicalOrderOutcome> outcome;
  std::optional<std::string> exchange_order_id;
  OutcomeQuantities quantities;
  std::optional<std::uint64_t> exchange_sequence;
  bool authoritative;
};

struct NormalizationInvariantError {
  OutcomeReason reason;
  friend bool operator==(const NormalizationInvariantError&,
                         const NormalizationInvariantError&) = default;
};

// Pure conversion boundary from bounded parser and reconciliation facts to the
// sole canonical outcome model. It performs no I/O and retains no inputs.
class OrderGatewayAdapter final {
 public:
  [[nodiscard]] static std::expected<NormalizedOrderOutcome,
                                     NormalizationInvariantError>
  normalize_exchange(const SubmissionContext& context,
                     const ParsedExchangeResponse& response);

  [[nodiscard]] static NormalizedOrderOutcome normalize_wire_failure(
      const SubmissionContext& context, const WireParseFailure& failure);

  [[nodiscard]] static NormalizedOrderOutcome normalize_transport_failure(
      const SubmissionContext& context, FailureCategory category,
      OutcomeReason reason);

  [[nodiscard]] static NormalizedOrderOutcome normalize_local_rejection(
      const SubmissionContext& context, OutcomeFailureCategory category,
      OutcomeReason reason);

  [[nodiscard]] static std::expected<NormalizedOrderOutcome,
                                     NormalizationInvariantError>
  normalize_reconciliation(const SubmissionContext& context,
                           const ReconciliationObservation& observation);

};

}  // namespace hyperliquid
