#include "client_outcome_serializer.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

constexpr std::size_t kIdentifierMaximum = 128U;
constexpr std::size_t kResponseMaximum = 4096U;
constexpr char kHex[] = "0123456789abcdef";
constexpr std::string_view kInternalErrorResponse =
    R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"exchange_response","error":"internal_error","failure":{"category":"internal","reason":"internal_error","retryable":false},"quantities":{},"sequences":{},"reconciliation_required":true,"simulated":false})";

[[nodiscard]] bool is_success(
    const hyperliquid::CanonicalOrderOutcome outcome) noexcept {
  switch (outcome) {
    case hyperliquid::CanonicalOrderOutcome::accepted:
    case hyperliquid::CanonicalOrderOutcome::open:
    case hyperliquid::CanonicalOrderOutcome::partially_filled:
    case hyperliquid::CanonicalOrderOutcome::filled:
    case hyperliquid::CanonicalOrderOutcome::canceled:
      return true;
    case hyperliquid::CanonicalOrderOutcome::rejected:
    case hyperliquid::CanonicalOrderOutcome::indeterminate:
      return false;
  }
  return false;
}

[[nodiscard]] bool valid_identifier(std::string_view value) noexcept {
  if (value.empty() || value.size() > kIdentifierMaximum) return false;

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


void append_json_string(std::string& output, std::string_view value) {
  output.push_back('"');
  for (const unsigned char character : value) {
    switch (character) {
      case '"': output += "\\\""; break;
      case '\\': output += "\\\\"; break;
      case '\b': output += "\\b"; break;
      case '\f': output += "\\f"; break;
      case '\n': output += "\\n"; break;
      case '\r': output += "\\r"; break;
      case '\t': output += "\\t"; break;
      default:
        if (character < 0x20U) {
          output += "\\u00";
          output.push_back(kHex[character >> 4U]);
          output.push_back(kHex[character & 0x0FU]);
        } else {
          output.push_back(static_cast<char>(character));
        }
    }
  }
  output.push_back('"');
}

void append_unsigned(std::string& output, std::uint64_t value) {
  std::array<char, 20U> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                    value);
  output.append(buffer.data(), result.ptr);
}

void append_named_string(std::string& output, std::string_view name,
                         std::string_view value) {
  append_json_string(output, name);
  output.push_back(':');
  append_json_string(output, value);
}

[[nodiscard]] bool valid_success_reason(
    hyperliquid::CanonicalOrderOutcome outcome,
    hyperliquid::OutcomeReason reason) noexcept {
  using Outcome = hyperliquid::CanonicalOrderOutcome;
  using Reason = hyperliquid::OutcomeReason;
  switch (outcome) {
    case Outcome::accepted:
      return reason == Reason::acknowledged;
    case Outcome::open:
      return reason == Reason::resting;
    case Outcome::partially_filled:
      return reason == Reason::partial_fill;
    case Outcome::filled:
      return reason == Reason::full_fill;
    case Outcome::canceled:
      return reason == Reason::canceled_by_exchange;
    case Outcome::rejected:
    case Outcome::indeterminate:
      return false;
  }
  return false;
}

[[nodiscard]] bool valid_local_pair(
    hyperliquid::OutcomeFailureCategory category,
    hyperliquid::OutcomeReason reason) noexcept {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;
  switch (category) {
    case Category::validation:
      return reason == Reason::invalid_request;
    case Category::identity:
      return reason == Reason::unauthorized_principal;
    case Category::reservation:
      return reason == Reason::duplicate_request ||
             reason == Reason::ownership_conflict;
    case Category::risk:
      return reason == Reason::risk_rejected;
    case Category::signing:
      return reason == Reason::signer_unavailable ||
             reason == Reason::signing_failed;
    case Category::capacity:
      return reason == Reason::gateway_capacity;
    case Category::shutdown:
      return reason == Reason::gateway_shutdown;
    case Category::internal:
      return reason == Reason::internal_error;
    default:
      return false;
  }
}

[[nodiscard]] bool valid_transport_pair(
    hyperliquid::OutcomeFailureCategory category,
    hyperliquid::OutcomeReason reason) noexcept {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;
  switch (category) {
    case Category::capacity:
      return reason == Reason::gateway_capacity;
    case Category::dns:
      return reason == Reason::dns_failure;
    case Category::tcp:
      return reason == Reason::tcp_failure;
    case Category::tls:
      return reason == Reason::tls_failure;
    case Category::websocket:
      return reason == Reason::websocket_failure;
    case Category::shutdown:
      return reason == Reason::gateway_shutdown;
    case Category::internal:
      return reason == Reason::internal_error;
    default:
      return false;
  }
}

[[nodiscard]] bool valid_exchange_ambiguity_pair(
    hyperliquid::OutcomeFailureCategory category,
    hyperliquid::OutcomeReason reason) noexcept {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;
  switch (category) {
    case Category::malformed_response:
      return reason == Reason::malformed_json ||
             reason == Reason::unsupported_status ||
             reason == Reason::invalid_identifier ||
             reason == Reason::invalid_quantity ||
             reason == Reason::quantity_status_conflict ||
             reason == Reason::invalid_sequence ||
             reason == Reason::stale_sequence;
    case Category::correlation:
      return reason == Reason::missing_transport_id ||
             reason == Reason::unknown_transport_id ||
             reason == Reason::correlation_mismatch;
    case Category::internal:
      return reason == Reason::internal_error;
    default:
      return false;
  }
}

[[nodiscard]] bool valid_reconciliation_ambiguity_pair(
    hyperliquid::OutcomeFailureCategory category,
    hyperliquid::OutcomeReason reason) noexcept {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;
  if (category == Category::correlation) {
    return reason == Reason::correlation_mismatch;
  }
  if (category == Category::internal) {
    return reason == Reason::internal_error;
  }
  return category == Category::reconciliation &&
         (reason == Reason::reconciliation_unresolved ||
          reason == Reason::invalid_sequence ||
          reason == Reason::stale_sequence ||
          reason == Reason::conflicting_terminal_state);
}

[[nodiscard]] bool valid_outcome_tuple(
    const hyperliquid::NormalizedOrderOutcome& normalized) noexcept {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Outcome = hyperliquid::CanonicalOrderOutcome;
  using Reason = hyperliquid::OutcomeReason;
  using Source = hyperliquid::OutcomeSource;

  const bool simulation_source = normalized.source == Source::simulation;
  if (simulation_source != normalized.simulated) return false;

  if (is_success(normalized.outcome)) {
    if (normalized.failure_category != Category::none ||
        !valid_success_reason(normalized.outcome, normalized.reason)) {
      return false;
    }
    if (simulation_source) {
      return normalized.outcome == Outcome::accepted &&
             !normalized.reconciliation_required;
    }
    if (normalized.source != Source::exchange_response &&
        normalized.source != Source::reconciliation) {
      return false;
    }
    return normalized.reconciliation_required ==
           (normalized.outcome == Outcome::accepted);
  }

  if (normalized.outcome == Outcome::rejected) {
    if (normalized.reconciliation_required ||
        normalized.failure_category == Category::none) {
      return false;
    }
    switch (normalized.source) {
      case Source::local_pre_submit:
        return valid_local_pair(normalized.failure_category,
                                normalized.reason);
      case Source::transport_failure:
        return valid_transport_pair(normalized.failure_category,
                                    normalized.reason);
      case Source::timeout:
        return normalized.failure_category == Category::timeout &&
               normalized.reason == Reason::response_timeout;
      case Source::exchange_response:
      case Source::reconciliation:
        return normalized.failure_category == Category::exchange_rejection &&
               normalized.reason == Reason::exchange_rejected;
      case Source::simulation:
        return false;
    }
    return false;
  }

  if (normalized.outcome != Outcome::indeterminate || normalized.retryable ||
      !normalized.reconciliation_required ||
      normalized.failure_category == Category::none) {
    return false;
  }
  switch (normalized.source) {
    case Source::exchange_response:
      return valid_exchange_ambiguity_pair(normalized.failure_category,
                                           normalized.reason);
    case Source::local_pre_submit:
      return normalized.failure_category == Category::internal &&
             normalized.reason == Reason::internal_error;
    case Source::transport_failure:
      return valid_transport_pair(normalized.failure_category,
                                  normalized.reason);
    case Source::timeout:
      return normalized.failure_category == Category::timeout &&
             normalized.reason == Reason::response_timeout;
    case Source::reconciliation:
      return valid_reconciliation_ambiguity_pair(normalized.failure_category,
                                                 normalized.reason);
    case Source::simulation:
      return false;
  }
  return false;
}

[[nodiscard]] bool validate_normalized(
    const hyperliquid::NormalizedOrderOutcome& normalized) {
  // Local pre-submit rejects never reach the gateway, so transport_id stays 0.
  const bool allow_zero_transport =
      normalized.source == hyperliquid::OutcomeSource::local_pre_submit &&
      normalized.outcome == hyperliquid::CanonicalOrderOutcome::rejected;
  if ((!allow_zero_transport &&
       normalized.correlation.transport_id == 0U) ||
      (normalized.exchange_sequence.has_value() &&
       *normalized.exchange_sequence == 0U) ||
      !valid_identifier(normalized.correlation.request_id) ||
      !valid_identifier(normalized.correlation.client_order_id) ||
      (normalized.correlation.exchange_order_id.has_value() &&
       !valid_identifier(*normalized.correlation.exchange_order_id))) {
    return false;
  }

  const auto valid_quantity = [](const auto& quantity) {
    if (!quantity.has_value()) return true;
    const auto parsed = hyperliquid::parse_decimal_quantity(quantity->value);
    return parsed.has_value() && parsed->value == quantity->value;
  };
  return valid_quantity(normalized.quantities.quantity) &&
         valid_quantity(normalized.quantities.filled) &&
         valid_quantity(normalized.quantities.remaining) &&
         valid_outcome_tuple(normalized);
}

}  // namespace

std::string serialize_client_outcome(
    const hyperliquid::PersistedOrderOutcome& persisted) {
  const auto& normalized = persisted.normalized;
  if (persisted.durable_sequence == 0U || !validate_normalized(normalized)) {
    return std::string{kInternalErrorResponse};
  }
  const bool successful = is_success(normalized.outcome);

  std::string output;
  output.reserve(512U);
  output += "{\"schema_version\":2,\"ok\":";
  output += successful ? "true" : "false";
  output += ",\"accepted\":";
  output += successful ? "true" : "false";
  output += ",\"outcome\":";
  append_json_string(output, hyperliquid::to_string(normalized.outcome));
  output += ",\"source\":";
  append_json_string(output, hyperliquid::to_string(normalized.source));
  output += ",\"request_id\":";
  append_json_string(output, normalized.correlation.request_id);
  output += ",\"client_order_id\":";
  append_json_string(output, normalized.correlation.client_order_id);

  if (normalized.correlation.exchange_order_id.has_value()) {
    output += ",\"exchange_order_id\":";
    append_json_string(output, *normalized.correlation.exchange_order_id);
  }

  if (!successful) {
    output += ",\"error\":";
    append_json_string(output, hyperliquid::to_string(normalized.reason));
  }

  output += ",\"failure\":";
  if (successful) {
    output += "null";
  } else {
    output.push_back('{');
    append_named_string(output, "category",
                        hyperliquid::to_string(normalized.failure_category));
    output += ",";
    append_named_string(output, "reason",
                        hyperliquid::to_string(normalized.reason));
    output += ",\"retryable\":";
    output += normalized.retryable ? "true" : "false";
    output.push_back('}');
  }

  output += ",\"quantities\":{";
  bool has_quantity = false;
  const auto append_quantity = [&output, &has_quantity](
                                   std::string_view name,
                                   const auto& quantity) {
    if (!quantity.has_value()) return;
    if (has_quantity) output.push_back(',');
    append_named_string(output, name, quantity->value);
    has_quantity = true;
  };
  append_quantity("quantity", normalized.quantities.quantity);
  append_quantity("filled", normalized.quantities.filled);
  append_quantity("remaining", normalized.quantities.remaining);
  output += "},\"sequences\":{";
  if (normalized.exchange_sequence.has_value()) {
    output += "\"exchange\":";
    append_unsigned(output, *normalized.exchange_sequence);
    output.push_back(',');
  }
  output += "\"durable\":";
  append_unsigned(output, persisted.durable_sequence);
  output += ",\"transport\":";
  append_unsigned(output, normalized.correlation.transport_id);
  output += "},\"reconciliation_required\":";
  output += normalized.reconciliation_required ? "true" : "false";
  output += ",\"simulated\":";
  output += normalized.simulated ? "true" : "false";
  output.push_back('}');

  if (output.size() > kResponseMaximum) {
    throw std::length_error("serialized client response exceeds bound");
  }

  if (!persisted.response_json.empty()) {
    if (persisted.response_json.size() > kResponseMaximum) {
      throw std::length_error("persisted client response exceeds bound");
    }
    if (persisted.response_json != output) {
      return std::string{kInternalErrorResponse};
    }
    return persisted.response_json;
  }
  return output;
}
