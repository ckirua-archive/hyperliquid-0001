#include "hyperliquid.hpp"

#include <utility>

namespace hyperliquid {
namespace {

[[nodiscard]] FailureCategory category_for(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::invalid_asset:
    case ErrorCode::missing_price:
    case ErrorCode::invalid_price:
    case ErrorCode::missing_size:
    case ErrorCode::invalid_size:
    case ErrorCode::invalid_time_in_force:
    case ErrorCode::invalid_order_id:
    case ErrorCode::empty_batch:
    case ErrorCode::invalid_batch:
      return FailureCategory::validation;
    case ErrorCode::signer_unavailable:
    case ErrorCode::signing_failed:
      return FailureCategory::signing;
    case ErrorCode::gateway_unavailable:
    case ErrorCode::callback_unavailable:
      return FailureCategory::unknown;
  }
  return FailureCategory::unknown;
}

[[nodiscard]] Error make_error(ErrorCode code, std::string message) {
  return Error{code, std::move(message), category_for(code)};
}

[[nodiscard]] SubmitResult submit_failure(std::optional<Error> error) {
  SubmitResult result;
  result.error = std::move(error);
  if (result.error.has_value()) result.category = result.error->category;
  return result;
}

// Hyperliquid requires decimal quantities and prices in string form.  Deliberately
// accept only ordinary base-10 decimal notation: this avoids locale, exponent,
// NaN, infinity, and floating-point formatting differences in signed payloads.
[[nodiscard]] bool positive_decimal(std::string_view value) noexcept {
  if (value.empty()) return false;

  bool before_digit = false;
  bool after_digit = false;
  bool nonzero = false;
  bool dot = false;
  for (const unsigned char character : value) {
    if (character == '.') {
      if (dot) return false;
      dot = true;
      continue;
    }
    if (character < '0' || character > '9') return false;
    if (dot) {
      after_digit = true;
    } else {
      before_digit = true;
    }
    if (character != '0') nonzero = true;
  }
  return before_digit && (!dot || after_digit) && nonzero;
}

[[nodiscard]] bool valid_time_in_force(std::string_view value) noexcept {
  return value == "Gtc" || value == "Ioc" || value == "Alo";
}

}  // namespace

std::string_view to_string(FailureCategory category) noexcept {
  switch (category) {
    case FailureCategory::validation: return "validation";
    case FailureCategory::signing: return "signing";
    case FailureCategory::timeout: return "timeout";
    case FailureCategory::dns: return "dns";
    case FailureCategory::tcp: return "tcp";
    case FailureCategory::tls: return "tls";
    case FailureCategory::websocket: return "websocket";
    case FailureCategory::exchange_rejection: return "exchange_rejection";
    case FailureCategory::malformed_response: return "malformed_response";
    case FailureCategory::shutdown: return "shutdown";
    case FailureCategory::capacity: return "capacity";
    case FailureCategory::unknown: return "unknown";
  }
  return "unknown";
}

bool operator==(const Error& left, const Error& right) noexcept {
  return left.code == right.code && left.message == right.message;
}

std::optional<Error> validate(const OrderRequest& request) {
  if (request.asset < 0) {
    return make_error(ErrorCode::invalid_asset, "asset must be non-negative");
  }
  if (request.price.empty()) {
    return make_error(ErrorCode::missing_price, "price is required");
  }
  if (!positive_decimal(request.price)) {
    return make_error(ErrorCode::invalid_price,
                      "price must be a positive decimal string");
  }
  if (request.size.empty()) {
    return make_error(ErrorCode::missing_size, "size is required");
  }
  if (!positive_decimal(request.size)) {
    return make_error(ErrorCode::invalid_size,
                      "size must be a positive decimal string");
  }
  if (!valid_time_in_force(request.time_in_force)) {
    return make_error(ErrorCode::invalid_time_in_force,
                      "time_in_force must be Gtc, Ioc, or Alo");
  }
  return std::nullopt;
}

std::optional<Error> validate(const CancelRequest& request) {
  if (request.asset < 0) {
    return make_error(ErrorCode::invalid_asset, "asset must be non-negative");
  }
  if (request.order_id == 0) {
    return make_error(ErrorCode::invalid_order_id,
                      "order_id must be greater than zero");
  }
  return std::nullopt;
}

std::optional<Error> validate(const AmendRequest& request) {
  if (request.order_id == 0) {
    return make_error(ErrorCode::invalid_order_id,
                      "order_id must be greater than zero");
  }
  return validate(request.order);
}

std::optional<Error> validate(const BatchOrderRequest& request) {
  if (request.orders.empty()) {
    return make_error(ErrorCode::empty_batch, "orders must not be empty");
  }
  for (const auto& order : request.orders) {
    if (const auto error = validate(order); error.has_value()) {
      return make_error(ErrorCode::invalid_batch, error->message);
    }
  }
  return std::nullopt;
}

std::optional<Error> validate(const BatchCancelRequest& request) {
  if (request.cancels.empty()) {
    return make_error(ErrorCode::empty_batch, "cancels must not be empty");
  }
  for (const auto& cancel : request.cancels) {
    if (const auto error = validate(cancel); error.has_value()) {
      return make_error(ErrorCode::invalid_batch, error->message);
    }
  }
  return std::nullopt;
}

std::string escape_json_string(std::string_view value) {
  std::string escaped;
  escaped.reserve(value.size());
  constexpr char hex[] = "0123456789abcdef";
  for (const unsigned char character : value) {
    switch (character) {
      case '"':
        escaped += "\\\"";
        break;
      case '\\':
        escaped += "\\\\";
        break;
      case '\b':
        escaped += "\\b";
        break;
      case '\f':
        escaped += "\\f";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        if (character < 0x20U) {
          escaped += "\\u00";
          escaped.push_back(hex[(character >> 4U) & 0x0fU]);
          escaped.push_back(hex[character & 0x0fU]);
        } else {
          escaped.push_back(static_cast<char>(character));
        }
        break;
    }
  }
  return escaped;
}

namespace {

void append_order_json(std::string& payload, const OrderRequest& request) {
  payload += R"({"a":)";
  payload += std::to_string(request.asset);
  payload += R"(,"b":)";
  payload += request.is_buy ? "true" : "false";
  payload += R"(,"p":")";
  payload += escape_json_string(request.price);
  payload += R"(","s":")";
  payload += escape_json_string(request.size);
  payload += R"(","r":)";
  payload += request.reduce_only ? "true" : "false";
  payload += R"(,"t":{"limit":{"tif":")";
  payload += escape_json_string(request.time_in_force);
  payload += R"("}}})";
}

}  // namespace

std::optional<Error> order_payload(const OrderRequest& request,
                                   std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload.reserve(128U + request.price.size() + request.size.size());
  payload += R"({"action":"order","orders":[)";
  append_order_json(payload, request);
  payload += R"(],"grouping":"na"})";
  return std::nullopt;
}

std::optional<Error> cancel_payload(const CancelRequest& request,
                                    std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload.reserve(64U);
  payload += R"({"action":"cancel","cancels":[{"a":)";
  payload += std::to_string(request.asset);
  payload += R"(,"o":)";
  payload += std::to_string(request.order_id);
  payload += R"(}]})";
  return std::nullopt;
}

std::optional<Error> amend_payload(const AmendRequest& request,
                                   std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload.reserve(160U + request.order.price.size() + request.order.size.size());
  payload += R"({"action":"batchModify","modifies":[{"oid":)";
  payload += std::to_string(request.order_id);
  payload += R"(,"order":)";
  append_order_json(payload, request.order);
  payload += R"(}]})";
  return std::nullopt;
}

std::optional<Error> batch_order_payload(const BatchOrderRequest& request,
                                         std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload += R"({"action":"order","orders":[)";
  for (std::size_t index = 0; index < request.orders.size(); ++index) {
    if (index != 0) payload.push_back(',');
    append_order_json(payload, request.orders[index]);
  }
  payload += R"(],"grouping":"na"})";
  return std::nullopt;
}

std::optional<Error> batch_cancel_payload(const BatchCancelRequest& request,
                                           std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload += R"({"action":"cancel","cancels":[)";
  for (std::size_t index = 0; index < request.cancels.size(); ++index) {
    if (index != 0) payload.push_back(',');
    payload += R"({"a":)";
    payload += std::to_string(request.cancels[index].asset);
    payload += R"(,"o":)";
    payload += std::to_string(request.cancels[index].order_id);
    payload += "}";
  }
  payload += R"(]})";
  return std::nullopt;
}

std::optional<Error> modify_payload(const ModifyRequest& request,
                                    std::string& payload) {
  return amend_payload(request, payload);
}

std::optional<Error> batch_place_payload(const BatchPlaceRequest& request,
                                         std::string& payload) {
  return batch_order_payload(request, payload);
}

PrivateActionBoundary::PrivateActionBoundary(Signer* signer,
                                             ExchangeGateway* gateway) noexcept
    : signer_(signer), gateway_(gateway) {}

void PrivateActionBoundary::submit_order(const OrderRequest& request,
                                         SubmitCallback callback) const {
  std::string payload;
  if (const auto error = order_payload(request, payload); error.has_value()) {
    if (callback) callback(submit_failure(error));
    return;
  }
  submit_payload(std::move(payload), std::move(callback));
}

void PrivateActionBoundary::submit_cancel(const CancelRequest& request,
                                          SubmitCallback callback) const {
  std::string payload;
  if (const auto error = cancel_payload(request, payload); error.has_value()) {
    if (callback) callback(submit_failure(error));
    return;
  }
  submit_payload(std::move(payload), std::move(callback));
}

void PrivateActionBoundary::submit_payload(std::string payload,
                                           SubmitCallback callback) const {
  if (!callback) return;
  if (signer_ == nullptr) {
    callback(submit_failure(make_error(ErrorCode::signer_unavailable,
                                       "a signer is required")));
    return;
  }
  if (gateway_ == nullptr) {
    callback(submit_failure(make_error(ErrorCode::gateway_unavailable,
                                       "an exchange gateway is required")));
    return;
  }

  SignResult signed_payload = signer_->sign(payload);
  if (signed_payload.error.has_value()) {
    signed_payload.error->category = FailureCategory::signing;
    callback(submit_failure(std::move(signed_payload.error)));
    return;
  }
  if (signed_payload.signature.empty()) {
    callback(submit_failure(make_error(ErrorCode::signing_failed,
                                       "signer returned an empty signature")));
    return;
  }

  gateway_->submit(std::move(payload), std::move(signed_payload.signature),
                   std::move(callback));
}

}  // namespace hyperliquid
