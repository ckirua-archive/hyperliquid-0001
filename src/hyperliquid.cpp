#include "hyperliquid.hpp"

#include <utility>

namespace hyperliquid {
namespace {

[[nodiscard]] Error make_error(ErrorCode code, std::string message) {
  return Error{code, std::move(message)};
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

std::optional<Error> order_payload(const OrderRequest& request,
                                   std::string& payload) {
  if (const auto error = validate(request); error.has_value()) return error;

  payload.clear();
  payload.reserve(128U + request.price.size() + request.size.size());
  payload += R"({"action":"order","orders":[{"a":)";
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
  payload += R"("}}}],"grouping":"na"})";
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

PrivateActionBoundary::PrivateActionBoundary(Signer* signer,
                                             ExchangeGateway* gateway) noexcept
    : signer_(signer), gateway_(gateway) {}

void PrivateActionBoundary::submit_order(const OrderRequest& request,
                                         SubmitCallback callback) const {
  std::string payload;
  if (const auto error = order_payload(request, payload); error.has_value()) {
    if (callback) callback(SubmitResult{false, error});
    return;
  }
  submit_payload(std::move(payload), std::move(callback));
}

void PrivateActionBoundary::submit_cancel(const CancelRequest& request,
                                          SubmitCallback callback) const {
  std::string payload;
  if (const auto error = cancel_payload(request, payload); error.has_value()) {
    if (callback) callback(SubmitResult{false, error});
    return;
  }
  submit_payload(std::move(payload), std::move(callback));
}

void PrivateActionBoundary::submit_payload(std::string payload,
                                           SubmitCallback callback) const {
  if (!callback) return;
  if (signer_ == nullptr) {
    callback(SubmitResult{false,
                          make_error(ErrorCode::signer_unavailable,
                                     "a signer is required")});
    return;
  }
  if (gateway_ == nullptr) {
    callback(SubmitResult{false,
                          make_error(ErrorCode::gateway_unavailable,
                                     "an exchange gateway is required")});
    return;
  }

  SignResult signed_payload = signer_->sign(payload);
  if (signed_payload.error.has_value()) {
    callback(SubmitResult{false, std::move(signed_payload.error)});
    return;
  }
  if (signed_payload.signature.empty()) {
    callback(SubmitResult{false,
                          make_error(ErrorCode::signing_failed,
                                     "signer returned an empty signature")});
    return;
  }

  gateway_->submit(std::move(payload), std::move(signed_payload.signature),
                   std::move(callback));
}

}  // namespace hyperliquid
