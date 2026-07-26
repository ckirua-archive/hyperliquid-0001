#include "hyperliquid.hpp"

#include <cassert>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>

namespace {

std::string json_string(std::string_view value) {
  std::string escaped;
  escaped.reserve(value.size() + 2U);
  escaped.push_back('"');
  for (const char character : value) {
    if (character == '"' || character == '\\') {
      escaped.push_back('\\');
    }
    escaped.push_back(character);
  }
  escaped.push_back('"');
  return escaped;
}

std::string error_category(const hyperliquid::ErrorCode code) {
  switch (code) {
    case hyperliquid::ErrorCode::invalid_asset:
      return "invalid_asset";
    case hyperliquid::ErrorCode::missing_price:
      return "missing_price";
    case hyperliquid::ErrorCode::invalid_price:
      return "invalid_price";
    case hyperliquid::ErrorCode::missing_size:
      return "missing_size";
    case hyperliquid::ErrorCode::invalid_size:
      return "invalid_size";
    case hyperliquid::ErrorCode::invalid_time_in_force:
      return "invalid_time_in_force";
    case hyperliquid::ErrorCode::invalid_order_id:
      return "invalid_order_id";
    case hyperliquid::ErrorCode::empty_batch:
      return "empty_batch";
    case hyperliquid::ErrorCode::invalid_batch:
      return "invalid_batch";
    case hyperliquid::ErrorCode::signer_unavailable:
      return "signer_unavailable";
    case hyperliquid::ErrorCode::signing_failed:
      return "signing_failed";
    case hyperliquid::ErrorCode::gateway_unavailable:
      return "gateway_unavailable";
    case hyperliquid::ErrorCode::callback_unavailable:
      return "callback_unavailable";
  }
  return "unknown";
}

// This intentionally models only the bounded client-visible contract.  It is
// not a production serializer and has no input for signatures or raw responses.
std::string serialize_client_result(const hyperliquid::SubmitResult& result) {
  std::ostringstream output;
  output << std::setprecision(20);
  bool first = true;
  output << '{';

  const auto append_separator = [&output, &first]() {
    if (!first) {
      output << ',';
    }
    first = false;
  };
  const auto append_string = [&output, &append_separator](
                                std::string_view key, std::string_view value) {
    append_separator();
    output << json_string(key) << ':' << json_string(value);
  };
  const auto append_number = [&output, &append_separator](std::string_view key,
                                                            long double value) {
    append_separator();
    output << json_string(key) << ':' << value;
  };

  append_separator();
  output << "\"accepted\":" << (result.accepted ? "true" : "false");
  if (!result.request_id.empty()) {
    append_string("request_id", result.request_id);
  }
  if (!result.exchange_order_id.empty()) {
    append_string("exchange_order_id", result.exchange_order_id);
  }
  if (!result.client_order_id.empty()) {
    append_string("client_order_id", result.client_order_id);
  }
  if (!result.status.empty()) {
    append_string("status", result.status);
  }
  if (!result.reason.empty()) {
    append_string("reason", result.reason);
  }
  if (result.quantity != 0.0L) {
    append_number("quantity", result.quantity);
  }
  if (result.filled_quantity != 0.0L) {
    append_number("filled_quantity", result.filled_quantity);
  }
  if (result.remaining_quantity != 0.0L) {
    append_number("remaining_quantity", result.remaining_quantity);
  }
  if (result.sequence != 0U) {
    append_separator();
    output << "\"sequence\":" << result.sequence;
  }
  if (result.error.has_value()) {
    append_string("error_category", error_category(result.error->code));
  }
  output << '}';
  return output.str();
}

void test_accepted_metadata_serializes_stably() {
  hyperliquid::SubmitResult result{true, std::nullopt};
  result.request_id = "req-42";
  result.exchange_order_id = "ex-9001";
  result.client_order_id = "cli-7";
  result.status = "open";
  result.reason = "accepted";
  result.quantity = 12.5L;
  result.filled_quantity = 2.5L;
  result.remaining_quantity = 10.0L;
  result.sequence = 77U;

  assert(result.ok());
  assert(serialize_client_result(result) ==
         "{\"accepted\":true,\"request_id\":\"req-42\","
         "\"exchange_order_id\":\"ex-9001\",\"client_order_id\":\"cli-7\","
         "\"status\":\"open\",\"reason\":\"accepted\",\"quantity\":12.5,"
         "\"filled_quantity\":2.5,\"remaining_quantity\":10,\"sequence\":77}");
}

void test_rejected_metadata_keeps_reason_and_category_only() {
  hyperliquid::SubmitResult result{
      false, hyperliquid::Error{hyperliquid::ErrorCode::gateway_unavailable,
                               "internal transport detail"}};
  result.request_id = "req-43";
  result.client_order_id = "cli-8";
  result.status = "rejected";
  result.reason = "risk limit";
  result.quantity = 3.0L;
  result.filled_quantity = 0.0L;
  result.remaining_quantity = 0.0L;
  result.sequence = 78U;

  assert(!result.ok());
  const auto serialized = serialize_client_result(result);
  assert(serialized ==
         "{\"accepted\":false,\"request_id\":\"req-43\","
         "\"client_order_id\":\"cli-8\",\"status\":\"rejected\","
         "\"reason\":\"risk limit\",\"quantity\":3,\"sequence\":78,"
         "\"error_category\":\"gateway_unavailable\"}");
  assert(serialized.find("internal transport detail") == std::string::npos);
  assert(serialized.find("signature") == std::string::npos);
  assert(serialized.find("private_key") == std::string::npos);
  assert(serialized.find("signed_payload") == std::string::npos);
}

void test_legacy_result_has_bounded_defaults() {
  const hyperliquid::SubmitResult legacy{false, std::nullopt};
  assert(!legacy.ok());
  assert(legacy.request_id.empty());
  assert(legacy.exchange_order_id.empty());
  assert(legacy.client_order_id.empty());
  assert(legacy.status.empty());
  assert(legacy.reason.empty());
  assert(legacy.quantity == 0.0L);
  assert(legacy.filled_quantity == 0.0L);
  assert(legacy.remaining_quantity == 0.0L);
  assert(legacy.sequence == 0U);
  assert(serialize_client_result(legacy) == "{\"accepted\":false}");
}

}  // namespace

int main() {
  test_accepted_metadata_serializes_stably();
  test_rejected_metadata_keeps_reason_and_category_only();
  test_legacy_result_has_bounded_defaults();
}
