#include "order_gateway_adapter.hpp"

#include <algorithm>
#include <array>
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

constexpr std::size_t max_identifier_bytes = 128U;
constexpr std::size_t max_status_bytes = 64U;

struct DispositionMapping {
  std::string_view token;
  CanonicalOrderOutcome outcome;
  OutcomeReason reason;
};

constexpr std::array disposition_mappings{
    DispositionMapping{"accepted", CanonicalOrderOutcome::accepted,
                       OutcomeReason::acknowledged},
    DispositionMapping{"acknowledged", CanonicalOrderOutcome::accepted,
                       OutcomeReason::acknowledged},
    DispositionMapping{"open", CanonicalOrderOutcome::open,
                       OutcomeReason::resting},
    DispositionMapping{"resting", CanonicalOrderOutcome::open,
                       OutcomeReason::resting},
    DispositionMapping{"partial", CanonicalOrderOutcome::partially_filled,
                       OutcomeReason::partial_fill},
    DispositionMapping{"partially_filled",
                       CanonicalOrderOutcome::partially_filled,
                       OutcomeReason::partial_fill},
    DispositionMapping{"filled", CanonicalOrderOutcome::filled,
                       OutcomeReason::full_fill},
    DispositionMapping{"canceled", CanonicalOrderOutcome::canceled,
                       OutcomeReason::canceled_by_exchange},
};

[[nodiscard]] const DispositionMapping* disposition_mapping(
    std::string_view token) noexcept {
  const auto iterator = std::ranges::find(
      disposition_mappings, token, &DispositionMapping::token);
  return iterator == disposition_mappings.end() ? nullptr : &*iterator;
}

[[nodiscard]] bool valid_utf8_identifier(std::string_view value,
                                         std::size_t max_bytes) noexcept {
  if (value.empty() || value.size() > max_bytes) return false;
  std::size_t index = 0;
  while (index < value.size()) {
    const auto first = static_cast<unsigned char>(value[index]);
    if (first < 0x20U || first == 0x7fU) return false;
    if (first < 0x80U) {
      ++index;
      continue;
    }

    std::size_t continuation_count = 0;
    std::uint32_t code_point = 0;
    if (first >= 0xc2U && first <= 0xdfU) {
      continuation_count = 1;
      code_point = first & 0x1fU;
    } else if (first >= 0xe0U && first <= 0xefU) {
      continuation_count = 2;
      code_point = first & 0x0fU;
    } else if (first >= 0xf0U && first <= 0xf4U) {
      continuation_count = 3;
      code_point = first & 0x07U;
    } else {
      return false;
    }
    if (index + continuation_count >= value.size()) return false;
    for (std::size_t offset = 1; offset <= continuation_count; ++offset) {
      const auto continuation =
          static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U) return false;
      code_point = (code_point << 6U) | (continuation & 0x3fU);
    }
    if (code_point >= 0x80U && code_point <= 0x9fU) return false;
    if ((continuation_count == 2 &&
         (code_point < 0x800U ||
          (code_point >= 0xd800U && code_point <= 0xdfffU))) ||
        (continuation_count == 3 &&
         (code_point < 0x10000U || code_point > 0x10ffffU))) {
      return false;
    }
    index += continuation_count + 1;
  }
  return true;
}

[[nodiscard]] bool valid_exchange_code(std::string_view value) noexcept {
  if (value.empty() || value.size() > max_status_bytes) return false;
  return std::ranges::all_of(value, [](const char character) {
    const auto byte = static_cast<unsigned char>(character);
    return (byte >= 'a' && byte <= 'z') ||
           (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || character == '_' ||
           character == '-' || character == '.' || character == ':';
  });
}

[[nodiscard]] bool canonicalize_quantities(OutcomeQuantities& quantities) {
  const auto canonicalize = [](std::optional<DecimalQuantity>& quantity) {
    if (!quantity) return true;
    auto parsed = parse_decimal_quantity(quantity->value);
    if (!parsed) return false;
    quantity = std::move(*parsed);
    return true;
  };
  return canonicalize(quantities.quantity) &&
         canonicalize(quantities.filled) &&
         canonicalize(quantities.remaining);
}

[[nodiscard]] std::size_t decimal_scale(
    const DecimalQuantity& quantity) noexcept {
  const auto point = quantity.value.find('.');
  return point == std::string::npos ? 0U : quantity.value.size() - point - 1U;
}

constexpr std::size_t max_aligned_decimal_digits =
    DecimalQuantity::max_size * 2U + 2U;
using DecimalDigits =
    std::array<unsigned char, max_aligned_decimal_digits>;

void aligned_coefficient(const DecimalQuantity& quantity,
                         std::size_t target_scale,
                         DecimalDigits& output) noexcept {
  std::size_t output_index = target_scale - decimal_scale(quantity);
  for (auto iterator = quantity.value.rbegin();
       iterator != quantity.value.rend(); ++iterator) {
    if (*iterator == '.') continue;
    output[output_index++] =
        static_cast<unsigned char>(*iterator - '0');
  }
}

[[nodiscard]] bool sum_equals(const DecimalQuantity& left,
                              const DecimalQuantity& right,
                              const DecimalQuantity& expected) noexcept {
  const std::size_t target_scale =
      std::max({decimal_scale(left), decimal_scale(right),
                decimal_scale(expected)});
  DecimalDigits left_digits{};
  DecimalDigits right_digits{};
  DecimalDigits expected_digits{};
  aligned_coefficient(left, target_scale, left_digits);
  aligned_coefficient(right, target_scale, right_digits);
  aligned_coefficient(expected, target_scale, expected_digits);

  unsigned int carry = 0;
  for (std::size_t index = 0; index < max_aligned_decimal_digits; ++index) {
    const unsigned int sum =
        left_digits[index] + right_digits[index] + carry;
    if (static_cast<unsigned char>(sum % 10U) != expected_digits[index]) {
      return false;
    }
    carry = sum / 10U;
  }
  return carry == 0U;
}

[[nodiscard]] bool less_than_or_equal(
    const DecimalQuantity& left,
    const DecimalQuantity& right) noexcept {
  const std::size_t target_scale =
      std::max(decimal_scale(left), decimal_scale(right));
  DecimalDigits left_digits{};
  DecimalDigits right_digits{};
  aligned_coefficient(left, target_scale, left_digits);
  aligned_coefficient(right, target_scale, right_digits);
  for (std::size_t index = max_aligned_decimal_digits; index > 0; --index) {
    if (left_digits[index - 1] != right_digits[index - 1]) {
      return left_digits[index - 1] < right_digits[index - 1];
    }
  }
  return true;
}

[[nodiscard]] bool is_zero(
    const std::optional<DecimalQuantity>& quantity) noexcept {
  return quantity && quantity->value == "0";
}

[[nodiscard]] bool is_positive(
    const std::optional<DecimalQuantity>& quantity) noexcept {
  return quantity && quantity->value != "0";
}

[[nodiscard]] bool totals_match(const OutcomeQuantities& quantities) noexcept {
  if (quantities.quantity && quantities.filled &&
      !less_than_or_equal(*quantities.filled, *quantities.quantity)) {
    return false;
  }
  if (quantities.quantity && quantities.remaining &&
      !less_than_or_equal(*quantities.remaining, *quantities.quantity)) {
    return false;
  }
  return !quantities.quantity || !quantities.filled ||
         !quantities.remaining ||
         sum_equals(*quantities.filled, *quantities.remaining,
                    *quantities.quantity);
}

[[nodiscard]] bool quantities_match_outcome(
    CanonicalOrderOutcome outcome,
    const OutcomeQuantities& quantities) noexcept {
  if (!totals_match(quantities)) return false;
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
      return true;
    case CanonicalOrderOutcome::open:
      return (!quantities.filled || is_zero(quantities.filled)) &&
             (!quantities.quantity || !quantities.remaining ||
              quantities.quantity == quantities.remaining);
    case CanonicalOrderOutcome::partially_filled:
      return is_positive(quantities.filled) &&
             is_positive(quantities.remaining);
    case CanonicalOrderOutcome::filled:
      return is_positive(quantities.filled) &&
             (!quantities.remaining || is_zero(quantities.remaining)) &&
             (!quantities.quantity ||
              quantities.quantity == quantities.filled);
    case CanonicalOrderOutcome::canceled:
      return true;
    case CanonicalOrderOutcome::rejected:
    case CanonicalOrderOutcome::indeterminate:
      return true;
  }
  return false;
}

[[nodiscard]] std::optional<OutcomeReason> context_error(
    const SubmissionContext& context) {
  const auto canonical = [](const std::optional<DecimalQuantity>& quantity) {
    if (!quantity) return true;
    const auto parsed = parse_decimal_quantity(quantity->value);
    return parsed && *parsed == *quantity;
  };
  if (!valid_utf8_identifier(context.correlation.request_id,
                             max_identifier_bytes) ||
      !valid_utf8_identifier(context.correlation.client_order_id,
                             max_identifier_bytes) ||
      (context.correlation.exchange_order_id &&
       !valid_utf8_identifier(*context.correlation.exchange_order_id,
                              max_identifier_bytes))) {
    return OutcomeReason::invalid_identifier;
  }
  if (!canonical(context.requested_quantities.quantity) ||
      !canonical(context.requested_quantities.filled) ||
      !canonical(context.requested_quantities.remaining)) {
    return OutcomeReason::invalid_quantity;
  }
  if (!totals_match(context.requested_quantities)) {
    return OutcomeReason::quantity_status_conflict;
  }
  if (context.last_exchange_sequence &&
      *context.last_exchange_sequence == 0U) {
    return OutcomeReason::invalid_sequence;
  }
  return std::nullopt;
}

[[nodiscard]] bool context_is_valid(
    const SubmissionContext& context) {
  return !context_error(context);
}

[[nodiscard]] NormalizedOrderOutcome make_outcome(
    const SubmissionContext& context, CanonicalOrderOutcome outcome,
    OutcomeSource source, OutcomeFailureCategory category,
    OutcomeReason reason, OutcomeQuantities quantities = {},
    std::optional<std::uint64_t> exchange_sequence = std::nullopt,
    std::optional<std::string> exchange_order_id = std::nullopt) {
  OutcomeCorrelation correlation = context.correlation;
  if (exchange_order_id) correlation.exchange_order_id = std::move(exchange_order_id);
  const bool indeterminate =
      outcome == CanonicalOrderOutcome::indeterminate;
  const bool acknowledged = outcome == CanonicalOrderOutcome::accepted;
  return NormalizedOrderOutcome{
      outcome,
      source,
      category,
      reason,
      std::move(correlation),
      std::move(quantities),
      exchange_sequence,
      context.phase,
      false,
      indeterminate || acknowledged,
      source == OutcomeSource::simulation,
  };
}

[[nodiscard]] bool same_sequence_semantics(
    const NormalizedOrderOutcome& committed,
    const NormalizedOrderOutcome& candidate) noexcept {
  const auto& committed_correlation = committed.correlation;
  const auto& candidate_correlation = candidate.correlation;
  return committed.outcome == candidate.outcome &&
         committed.failure_category == candidate.failure_category &&
         committed.reason == candidate.reason &&
         committed_correlation.principal_id ==
             candidate_correlation.principal_id &&
         committed_correlation.request_id == candidate_correlation.request_id &&
         committed_correlation.client_order_id ==
             candidate_correlation.client_order_id &&
         committed_correlation.exchange_order_id ==
             candidate_correlation.exchange_order_id &&
         committed.quantities == candidate.quantities &&
         committed.exchange_sequence == candidate.exchange_sequence &&
         committed.retryable == candidate.retryable &&
         committed.reconciliation_required ==
             candidate.reconciliation_required &&
         committed.simulated == candidate.simulated;
}

[[nodiscard]] NormalizedOrderOutcome resolve_equal_exchange_sequence(
    const SubmissionContext& context, NormalizedOrderOutcome candidate,
    std::optional<std::uint64_t> observed_sequence) {
  if (!observed_sequence || !context.last_exchange_sequence ||
      *observed_sequence != *context.last_exchange_sequence) {
    return candidate;
  }
  if (context.last_committed_outcome &&
      same_sequence_semantics(*context.last_committed_outcome, candidate)) {
    return *context.last_committed_outcome;
  }

  const OutcomeSource source = candidate.source;
  const auto exchange_sequence = observed_sequence;
  auto exchange_order_id = candidate.correlation.exchange_order_id;
  return make_outcome(
      context, CanonicalOrderOutcome::indeterminate, source,
      OutcomeFailureCategory::reconciliation,
      OutcomeReason::conflicting_terminal_state,
      std::move(candidate.quantities), exchange_sequence,
      std::move(exchange_order_id));
}

[[nodiscard]] NormalizedOrderOutcome malformed_outcome(
    const SubmissionContext& context, OutcomeFailureCategory category,
    OutcomeReason reason) {
  return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                      OutcomeSource::exchange_response, category, reason);
}

[[nodiscard]] OutcomeFailureCategory canonical_category(
    FailureCategory category) noexcept {
  switch (category) {
    case FailureCategory::validation:
      return OutcomeFailureCategory::validation;
    case FailureCategory::signing:
      return OutcomeFailureCategory::signing;
    case FailureCategory::timeout:
      return OutcomeFailureCategory::timeout;
    case FailureCategory::dns:
      return OutcomeFailureCategory::dns;
    case FailureCategory::tcp:
      return OutcomeFailureCategory::tcp;
    case FailureCategory::tls:
      return OutcomeFailureCategory::tls;
    case FailureCategory::websocket:
      return OutcomeFailureCategory::websocket;
    case FailureCategory::exchange_rejection:
      return OutcomeFailureCategory::exchange_rejection;
    case FailureCategory::malformed_response:
      return OutcomeFailureCategory::malformed_response;
    case FailureCategory::shutdown:
      return OutcomeFailureCategory::shutdown;
    case FailureCategory::capacity:
      return OutcomeFailureCategory::capacity;
    case FailureCategory::unknown:
      return OutcomeFailureCategory::internal;
  }
  return OutcomeFailureCategory::internal;
}

[[nodiscard]] bool valid_transport_pair(FailureCategory category,
                                        OutcomeReason reason) noexcept {
  switch (category) {
    case FailureCategory::timeout:
      return reason == OutcomeReason::response_timeout;
    case FailureCategory::dns:
      return reason == OutcomeReason::dns_failure;
    case FailureCategory::tcp:
      return reason == OutcomeReason::tcp_failure;
    case FailureCategory::tls:
      return reason == OutcomeReason::tls_failure;
    case FailureCategory::websocket:
      return reason == OutcomeReason::websocket_failure;
    case FailureCategory::shutdown:
      return reason == OutcomeReason::gateway_shutdown;
    case FailureCategory::capacity:
      return reason == OutcomeReason::gateway_capacity;
    default:
      return false;
  }
}

[[nodiscard]] bool valid_local_pair(OutcomeFailureCategory category,
                                    OutcomeReason reason) noexcept {
  switch (category) {
    case OutcomeFailureCategory::validation:
      return reason == OutcomeReason::invalid_request;
    case OutcomeFailureCategory::identity:
      return reason == OutcomeReason::unauthorized_principal;
    case OutcomeFailureCategory::reservation:
      return reason == OutcomeReason::duplicate_request ||
             reason == OutcomeReason::ownership_conflict;
    case OutcomeFailureCategory::risk:
      return reason == OutcomeReason::risk_rejected;
    case OutcomeFailureCategory::signing:
      return reason == OutcomeReason::signer_unavailable ||
             reason == OutcomeReason::signing_failed;
    case OutcomeFailureCategory::capacity:
      return reason == OutcomeReason::gateway_capacity;
    case OutcomeFailureCategory::shutdown:
      return reason == OutcomeReason::gateway_shutdown;
    case OutcomeFailureCategory::internal:
      return reason == OutcomeReason::internal_error;
    default:
      return false;
  }
}




}  // namespace

std::expected<NormalizedOrderOutcome, NormalizationInvariantError>
OrderGatewayAdapter::normalize_exchange(
    const SubmissionContext& context,
    const ParsedExchangeResponse& response) {
  if (const auto error = context_error(context)) {
    return std::unexpected(NormalizationInvariantError{*error});
  }
  if (context.correlation.transport_id == 0U) {
    return std::unexpected(
        NormalizationInvariantError{OutcomeReason::missing_transport_id});
  }
  if (response.transport_id == 0U) {
    return malformed_outcome(context, OutcomeFailureCategory::correlation,
                             OutcomeReason::missing_transport_id);
  }
  if (response.transport_id != context.correlation.transport_id) {
    return malformed_outcome(context, OutcomeFailureCategory::correlation,
                             OutcomeReason::correlation_mismatch);
  }

  const auto invalid_optional_identifier =
      [](const std::optional<std::string>& identifier) {
        return identifier &&
               !valid_utf8_identifier(*identifier, max_identifier_bytes);
      };
  if (invalid_optional_identifier(response.body_request_id) ||
      invalid_optional_identifier(response.body_client_order_id) ||
      invalid_optional_identifier(response.exchange_order_id)) {
    return malformed_outcome(context,
                             OutcomeFailureCategory::malformed_response,
                             OutcomeReason::invalid_identifier);
  }
  if ((response.body_request_id &&
       *response.body_request_id != context.correlation.request_id) ||
      (response.body_client_order_id &&
       *response.body_client_order_id !=
           context.correlation.client_order_id) ||
      (response.exchange_order_id &&
       context.correlation.exchange_order_id &&
       *response.exchange_order_id !=
           *context.correlation.exchange_order_id)) {
    return malformed_outcome(context, OutcomeFailureCategory::correlation,
                             OutcomeReason::correlation_mismatch);
  }

  if (response.exchange_sequence && *response.exchange_sequence == 0U) {
    return malformed_outcome(context,
                             OutcomeFailureCategory::malformed_response,
                             OutcomeReason::invalid_sequence);
  }
  if (response.exchange_sequence && context.last_exchange_sequence &&
      *response.exchange_sequence < *context.last_exchange_sequence) {
    return malformed_outcome(context,
                             OutcomeFailureCategory::malformed_response,
                             OutcomeReason::stale_sequence);
  }
  const auto resolve_sequence = [&](NormalizedOrderOutcome candidate) {
    return resolve_equal_exchange_sequence(
        context, std::move(candidate), response.exchange_sequence);
  };

  if (response.exchange_error_code &&
      !valid_exchange_code(*response.exchange_error_code)) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::unsupported_status));
  }
  if (response.disposition &&
      (response.disposition->empty() ||
       response.disposition->size() > max_status_bytes)) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::unsupported_status));
  }
  if (response.exchange_error_code && !response.explicit_rejection) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::unsupported_status));
  }

  OutcomeQuantities quantities = response.quantities;
  if (!canonicalize_quantities(quantities)) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::invalid_quantity));
  }
  if (!totals_match(quantities)) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::quantity_status_conflict));
  }

  if (response.explicit_rejection && response.disposition) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::unsupported_status));
  }

  const std::optional<std::string> exchange_order_id =
      response.exchange_order_id
          ? response.exchange_order_id
          : context.correlation.exchange_order_id;
  if (response.explicit_rejection) {
    return resolve_sequence(make_outcome(
        context, CanonicalOrderOutcome::rejected,
        OutcomeSource::exchange_response,
        OutcomeFailureCategory::exchange_rejection,
        OutcomeReason::exchange_rejected, std::move(quantities),
        response.exchange_sequence, exchange_order_id));
  }

  CanonicalOrderOutcome outcome = CanonicalOrderOutcome::accepted;
  OutcomeReason reason = OutcomeReason::acknowledged;
  if (response.disposition) {
    const auto* mapping = disposition_mapping(*response.disposition);
    if (mapping == nullptr) {
      return resolve_sequence(malformed_outcome(
          context, OutcomeFailureCategory::malformed_response,
          OutcomeReason::unsupported_status));
    }
    outcome = mapping->outcome;
    reason = mapping->reason;
  }

  if (!quantities_match_outcome(outcome, quantities)) {
    return resolve_sequence(malformed_outcome(
        context, OutcomeFailureCategory::malformed_response,
        OutcomeReason::quantity_status_conflict));
  }
  return resolve_sequence(make_outcome(
      context, outcome, OutcomeSource::exchange_response,
      OutcomeFailureCategory::none, reason, std::move(quantities),
      response.exchange_sequence, exchange_order_id));
}

NormalizedOrderOutcome OrderGatewayAdapter::normalize_wire_failure(
    const SubmissionContext& context, const WireParseFailure& failure) {
  if (!context_is_valid(context)) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::exchange_response,
                        OutcomeFailureCategory::internal,
                        OutcomeReason::internal_error);
  }
  if (!failure.transport_id || *failure.transport_id == 0U) {
    return malformed_outcome(context, OutcomeFailureCategory::correlation,
                             OutcomeReason::missing_transport_id);
  }
  if (*failure.transport_id != context.correlation.transport_id) {
    return malformed_outcome(context, OutcomeFailureCategory::correlation,
                             OutcomeReason::correlation_mismatch);
  }

  OutcomeFailureCategory category =
      OutcomeFailureCategory::malformed_response;
  OutcomeReason reason = failure.reason;
  if (reason == OutcomeReason::missing_transport_id ||
      reason == OutcomeReason::unknown_transport_id ||
      reason == OutcomeReason::correlation_mismatch) {
    category = OutcomeFailureCategory::correlation;
  } else if (reason != OutcomeReason::malformed_json &&
             reason != OutcomeReason::unsupported_status &&
             reason != OutcomeReason::invalid_identifier &&
             reason != OutcomeReason::invalid_quantity &&
             reason != OutcomeReason::quantity_status_conflict &&
             reason != OutcomeReason::invalid_sequence) {
    reason = OutcomeReason::malformed_json;
  }
  return malformed_outcome(context, category, reason);
}

NormalizedOrderOutcome OrderGatewayAdapter::normalize_transport_failure(
    const SubmissionContext& context, FailureCategory category,
    OutcomeReason reason) {
  OutcomeFailureCategory normalized_category = canonical_category(category);
  if (!context_is_valid(context) || !valid_transport_pair(category, reason)) {
    normalized_category = OutcomeFailureCategory::internal;
    reason = OutcomeReason::internal_error;
  }

  const bool may_have_written =
      context.phase == SubmissionPhase::write_started ||
      context.phase == SubmissionPhase::awaiting_reply;
  const CanonicalOrderOutcome outcome =
      may_have_written ? CanonicalOrderOutcome::indeterminate
                       : CanonicalOrderOutcome::rejected;
  const OutcomeSource source =
      normalized_category == OutcomeFailureCategory::timeout
          ? OutcomeSource::timeout
          : OutcomeSource::transport_failure;
  NormalizedOrderOutcome result =
      make_outcome(context, outcome, source, normalized_category, reason);
  result.retryable = !may_have_written;
  return result;
}

NormalizedOrderOutcome OrderGatewayAdapter::normalize_local_rejection(
    const SubmissionContext& context, OutcomeFailureCategory category,
    OutcomeReason reason) {
  const bool may_have_written =
      context.phase == SubmissionPhase::write_started ||
      context.phase == SubmissionPhase::awaiting_reply;
  if (!context_is_valid(context) || !valid_local_pair(category, reason)) {
    category = OutcomeFailureCategory::internal;
    reason = OutcomeReason::internal_error;
  }
  if (may_have_written) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::local_pre_submit,
                        OutcomeFailureCategory::internal,
                        OutcomeReason::internal_error);
  }
  return make_outcome(context, CanonicalOrderOutcome::rejected,
                      OutcomeSource::local_pre_submit, category, reason);
}

std::expected<NormalizedOrderOutcome, NormalizationInvariantError>
OrderGatewayAdapter::normalize_reconciliation(
    const SubmissionContext& context,
    const ReconciliationObservation& observation) {
  if (const auto error = context_error(context)) {
    return std::unexpected(NormalizationInvariantError{*error});
  }
  if (observation.exchange_order_id &&
      (!valid_utf8_identifier(*observation.exchange_order_id,
                              max_identifier_bytes) ||
       (context.correlation.exchange_order_id &&
        *observation.exchange_order_id !=
            *context.correlation.exchange_order_id))) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::reconciliation,
                        OutcomeFailureCategory::correlation,
                        OutcomeReason::correlation_mismatch);
  }

  OutcomeQuantities quantities = observation.quantities;
  if (!canonicalize_quantities(quantities)) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::reconciliation,
                        OutcomeFailureCategory::reconciliation,
                        OutcomeReason::reconciliation_unresolved);
  }
  if (observation.exchange_sequence &&
      *observation.exchange_sequence == 0U) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::reconciliation,
                        OutcomeFailureCategory::reconciliation,
                        OutcomeReason::invalid_sequence);
  }
  if (observation.exchange_sequence && context.last_exchange_sequence &&
      *observation.exchange_sequence < *context.last_exchange_sequence) {
    return make_outcome(context, CanonicalOrderOutcome::indeterminate,
                        OutcomeSource::reconciliation,
                        OutcomeFailureCategory::reconciliation,
                        OutcomeReason::stale_sequence);
  }
  const auto resolve_sequence = [&](NormalizedOrderOutcome candidate) {
    return resolve_equal_exchange_sequence(
        context, std::move(candidate), observation.exchange_sequence);
  };


  const std::optional<std::string> exchange_order_id =
      observation.exchange_order_id
          ? observation.exchange_order_id
          : context.correlation.exchange_order_id;
  if (!observation.authoritative || !observation.outcome ||
      *observation.outcome == CanonicalOrderOutcome::indeterminate) {
    return resolve_sequence(make_outcome(
        context, CanonicalOrderOutcome::indeterminate,
        OutcomeSource::reconciliation,
        OutcomeFailureCategory::reconciliation,
        OutcomeReason::reconciliation_unresolved, std::move(quantities),
        observation.exchange_sequence, exchange_order_id));
  }

  const CanonicalOrderOutcome outcome = *observation.outcome;
  if (!quantities_match_outcome(outcome, quantities)) {
    return resolve_sequence(make_outcome(
        context, CanonicalOrderOutcome::indeterminate,
        OutcomeSource::reconciliation,
        OutcomeFailureCategory::reconciliation,
        OutcomeReason::reconciliation_unresolved, std::move(quantities),
        observation.exchange_sequence, exchange_order_id));
  }
  if (outcome == CanonicalOrderOutcome::rejected) {
    return resolve_sequence(make_outcome(
        context, outcome, OutcomeSource::reconciliation,
        OutcomeFailureCategory::exchange_rejection,
        OutcomeReason::exchange_rejected, std::move(quantities),
        observation.exchange_sequence, exchange_order_id));
  }

  OutcomeReason reason = OutcomeReason::acknowledged;
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
      reason = OutcomeReason::acknowledged;
      break;
    case CanonicalOrderOutcome::open:
      reason = OutcomeReason::resting;
      break;
    case CanonicalOrderOutcome::partially_filled:
      reason = OutcomeReason::partial_fill;
      break;
    case CanonicalOrderOutcome::filled:
      reason = OutcomeReason::full_fill;
      break;
    case CanonicalOrderOutcome::canceled:
      reason = OutcomeReason::canceled_by_exchange;
      break;
    case CanonicalOrderOutcome::rejected:
    case CanonicalOrderOutcome::indeterminate:
      break;
  }
  return resolve_sequence(make_outcome(
      context, outcome, OutcomeSource::reconciliation,
      OutcomeFailureCategory::none, reason, std::move(quantities),
      observation.exchange_sequence, exchange_order_id));
}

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
