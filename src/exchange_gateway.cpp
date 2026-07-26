#include "exchange_gateway.hpp"

#include <cctype>
#include <string_view>
#include <utility>

namespace hyperliquid::transport {
namespace {

[[nodiscard]] bool blank(std::string_view value) noexcept {
  for (const unsigned char character : value) {
    if (std::isspace(character) == 0) return false;
  }
  return true;
}

[[nodiscard]] ExchangeErrorCategory category_for(const HttpResult& result) noexcept {
  if (result.error_code == HttpErrorCode::invalid_request) {
    return ExchangeErrorCategory::invalid_request;
  }
  if (result.error_code == HttpErrorCode::http_status) {
    return ExchangeErrorCategory::upstream_http_error;
  }
  if (result.error_code != HttpErrorCode::none) {
    return ExchangeErrorCategory::transport_failure;
  }
  if (result.status >= 200 && result.status < 300) {
    return ExchangeErrorCategory::none;
  }
  return ExchangeErrorCategory::upstream_http_error;
}

[[nodiscard]] ExchangeResponse invalid_response(const ExchangeRequest& request,
                                                std::string message) {
  ExchangeResponse response;
  response.id = request.id;
  response.error_category = ExchangeErrorCategory::invalid_request;
  response.error = std::move(message);
  return response;
}

}  // namespace

ExchangeResponse ExchangeGateway::submit(const ExchangeRequest& request) const {
  // Validate only metadata locally. The signed payload remains opaque and is
  // passed byte-for-byte to HttpTransport, which owns the exchange guard.
  if (blank(request.id)) {
    return invalid_response(request, "exchange request id must not be blank");
  }
  if (blank(request.signed_json)) {
    return invalid_response(request, "signed exchange JSON must not be blank");
  }

  const HttpResult result = transport_.exchange(request.signed_json);
  ExchangeResponse response;
  response.id = request.id;
  response.http_status = result.status;
  response.accepted = result.ok();
  response.body = result.body;
  response.error_category = category_for(result);
  response.error = result.error;
  return response;
}

}  // namespace hyperliquid::transport
