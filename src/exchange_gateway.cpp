#include "exchange_gateway.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <string_view>
#include <utility>

namespace hyperliquid::transport {
namespace {

using Json = nlohmann::json;

[[nodiscard]] bool blank(std::string_view value) noexcept {
  for (const unsigned char character : value) {
    if (std::isspace(character) == 0) return false;
  }
  return true;
}

[[nodiscard]] std::string lowercase(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char character : value) {
    result.push_back(static_cast<char>(std::tolower(character)));
  }
  return result;
}

[[nodiscard]] bool explicitly_rejected(std::string_view status) {
  const std::string normalized = lowercase(status);
  return normalized == "err" || normalized == "error" ||
         normalized == "rejected" || normalized == "failed" ||
         normalized == "fail" || normalized == "denied";
}

struct ParsedDecision {
  ExchangeDecision decision;
  ExchangeErrorCategory category{ExchangeErrorCategory::none};
  std::string error;
};

[[nodiscard]] ParsedDecision parse_decision(std::string_view body) {
  ParsedDecision parsed;
  parsed.decision.raw_body.assign(body);

  Json object;
  try {
    object = Json::parse(body);
  } catch (const Json::exception&) {
    parsed.decision.kind = ExchangeDecision::Kind::malformed;
    parsed.category = ExchangeErrorCategory::response_parse_error;
    parsed.error = "exchange response body is malformed JSON";
    return parsed;
  }

  if (!object.is_object()) {
    parsed.decision.kind = ExchangeDecision::Kind::malformed;
    parsed.category = ExchangeErrorCategory::response_parse_error;
    parsed.error = "exchange response body must be a JSON object";
    return parsed;
  }

  const auto status = object.find("status");
  if (status != object.end()) {
    if (!status->is_string()) {
      parsed.decision.kind = ExchangeDecision::Kind::malformed;
      parsed.category = ExchangeErrorCategory::response_parse_error;
      parsed.error = "exchange response status must be a string";
      return parsed;
    }
    parsed.decision.status = status->get<std::string>();
  }

  const auto response = object.find("response");
  if (response != object.end() && response->is_string()) {
    parsed.decision.reason = response->get<std::string>();
  }
  const auto error = object.find("error");
  if (!parsed.decision.reason.has_value() && error != object.end() &&
      error->is_string()) {
    parsed.decision.reason = error->get<std::string>();
  }

  const bool rejected =
      parsed.decision.status.has_value() &&
      explicitly_rejected(*parsed.decision.status);
  const bool has_error = error != object.end() && !error->is_null();
  if (rejected || (has_error && (!parsed.decision.status.has_value() ||
                                 lowercase(*parsed.decision.status) != "ok"))) {
    parsed.decision.kind = ExchangeDecision::Kind::rejected;
  } else {
    parsed.decision.kind = ExchangeDecision::Kind::accepted;
  }
  return parsed;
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
  response.body = result.body;
  response.error_category = category_for(result);
  response.error = result.error;
  response.decision.raw_body = result.body;

  if (!result.ok()) {
    response.accepted = false;
    response.decision.kind = ExchangeDecision::Kind::rejected;
    return response;
  }

  ParsedDecision parsed = parse_decision(result.body);
  response.decision = std::move(parsed.decision);
  response.accepted = response.decision.is_accepted();
  if (parsed.category != ExchangeErrorCategory::none) {
    response.error_category = parsed.category;
    response.error = std::move(parsed.error);
  }
  return response;
}

}  // namespace hyperliquid::transport
