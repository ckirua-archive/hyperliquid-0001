#include "exchange_gateway.hpp"

#include <cassert>
#include <chrono>
#include <string_view>

namespace {

using hyperliquid::HttpConfig;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeGateway;
using hyperliquid::transport::ExchangeRequest;

HttpConfig no_network_config() {
  HttpConfig config;
  // This is deliberately malformed after the HTTPS scheme, so a request that
  // reaches the transport fails during local endpoint parsing without DNS or
  // socket activity.
  config.base_url = "https://?invalid-host";
  config.timeout = std::chrono::milliseconds(1);
  return config;
}

void assert_invalid_request(const ExchangeRequest& request,
                            std::string_view expected_error) {
  const ExchangeGateway gateway(no_network_config());
  const auto response = gateway.submit(request);

  assert(response.id == request.id);
  assert(!response.accepted);
  assert(response.error_category == ExchangeErrorCategory::invalid_request);
  assert(!response.ok());
  assert(response.http_status == 0);
  assert(response.body.empty());
  assert(response.error == expected_error);
}

void test_blank_id_is_rejected_and_correlated() {
  assert_invalid_request(
      {" \t", R"({"action":{"type":"noop"},"nonce":1,"signature":{}})"},
      "exchange request id must not be blank");
}

void test_blank_signed_json_is_rejected_and_correlated() {
  assert_invalid_request({"blank-payload", " \n\t"},
                         "signed exchange JSON must not be blank");
}

void test_unsigned_json_is_rejected_before_transport() {
  assert_invalid_request(
      {"unsigned-json", R"({"action":{"type":"noop"},"nonce":1})"},
      "exchange payload must contain a top-level signature object");
}

void test_invalid_https_base_url_maps_to_transport_failure() {
  const ExchangeGateway gateway(no_network_config());
  const ExchangeRequest request{
      "transport-error",
      R"({"action":{"type":"noop"},"nonce":1,"signature":{}})",
  };

  const auto response = gateway.submit(request);

  assert(response.id == request.id);
  assert(!response.accepted);
  assert(response.error_category == ExchangeErrorCategory::transport_failure);
  assert(response.category() == ExchangeErrorCategory::transport_error);
  assert(!response.ok());
  assert(response.http_status == 0);
  assert(response.body.empty());
  assert(!response.error.empty());
}

}  // namespace

int main() {
  test_blank_id_is_rejected_and_correlated();
  test_blank_signed_json_is_rejected_and_correlated();
  test_unsigned_json_is_rejected_before_transport();
  test_invalid_https_base_url_maps_to_transport_failure();
}
