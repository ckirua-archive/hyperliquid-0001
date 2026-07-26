#pragma once

#include "hyperliquid_http.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace hyperliquid::transport {

// A signed exchange request and the identifier used to correlate its result.
// The gateway treats signed_json as opaque and never logs or modifies it.
struct ExchangeRequest {
  std::string id;
  std::string signed_json;
};

enum class ExchangeErrorCategory {
  none,
  invalid_request,
  upstream_http_error,
  transport_failure,

  // Descriptive aliases retained as part of the stable category vocabulary.
  accepted = none,
  invalid = invalid_request,
  upstream_error = upstream_http_error,
  transport_error = transport_failure,
};

// The result of one synchronous exchange submission. id is copied from the
// request even when validation or transport fails, so callers can correlate
// every result without inspecting the signed payload.
struct ExchangeResponse {
  std::string id;
  int http_status{0};
  bool accepted{false};
  std::string body;
  ExchangeErrorCategory error_category{ExchangeErrorCategory::none};
  std::string error;

  [[nodiscard]] bool ok() const noexcept {
    return accepted && error_category == ExchangeErrorCategory::none;
  }

  [[nodiscard]] std::string_view exchange_body() const noexcept { return body; }
  [[nodiscard]] ExchangeErrorCategory category() const noexcept {
    return error_category;
  }
};

using ExchangeErrorCode = ExchangeErrorCategory;

// Synchronous /exchange wrapper. It performs exactly one HttpTransport call;
// retries and payload logging are intentionally outside this boundary.
class ExchangeGateway final {
 public:
  ExchangeGateway() : transport_(HttpConfig{}) {}
  explicit ExchangeGateway(HttpTransport transport)
      : transport_(std::move(transport)) {}
  explicit ExchangeGateway(HttpConfig config)
      : transport_(std::move(config)) {}

  [[nodiscard]] ExchangeResponse submit(const ExchangeRequest& request) const;

  [[nodiscard]] const HttpTransport& transport() const noexcept {
    return transport_;
  }

 private:
  HttpTransport transport_;
};

}  // namespace hyperliquid::transport
