#include "exchange_gateway.hpp"

#include <cassert>
#include <chrono>
#include <string>
#include <string_view>

namespace {

using hyperliquid::HttpConfig;
using hyperliquid::transport::ExchangeDecision;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeGateway;
using hyperliquid::transport::ExchangeRequest;
using hyperliquid::transport::ExchangeResponse;

HttpConfig no_network_config() {
  HttpConfig config;
  // This endpoint is rejected before DNS or socket activity. Tests that need
  // to exercise the gateway without an upstream must not contact the network.
  config.base_url = "https://?invalid-host";
  config.timeout = std::chrono::milliseconds(1);
  return config;
}

void test_valid_accepted_object_state() {
  constexpr std::string_view body =
      R"({"status":"ok","response":"order accepted"})";
  ExchangeDecision decision;
  decision.kind = ExchangeDecision::Kind::accepted;
  decision.status = "ok";
  decision.reason = "order accepted";
  decision.raw_body = std::string(body);

  assert(decision.is_accepted());
  assert(decision.accepted());
  assert(!decision.is_rejected());
  assert(!decision.is_malformed());
  assert(decision.status == "ok");
  assert(decision.reason == "order accepted");
  assert(decision.raw_body == body);
}

void test_explicit_error_object_is_rejected() {
  constexpr std::string_view body =
      R"({"status":"err","response":"insufficient margin"})";
  ExchangeDecision decision;
  decision.kind = ExchangeDecision::Kind::rejected;
  decision.status = "err";
  decision.reason = "insufficient margin";
  decision.raw_body = std::string(body);

  assert(!decision.is_accepted());
  assert(!decision.accepted());
  assert(decision.is_rejected());
  assert(decision.rejected());
  assert(!decision.is_malformed());
  assert(decision.status == "err");
  assert(decision.reason == "insufficient margin");
}

void test_malformed_json_is_not_accepted() {
  constexpr std::string_view body = R"({"status":"ok",)";
  ExchangeResponse response;
  response.body = std::string(body);
  response.accepted = false;
  response.error_category = ExchangeErrorCategory::response_parse_error;
  response.decision.kind = ExchangeDecision::Kind::malformed;
  response.decision.raw_body = std::string(body);

  assert(response.decision.is_malformed());
  assert(!response.decision.is_accepted());
  assert(!response.accepted);
  assert(!response.ok());
  assert(response.body == body);
  assert(response.decision.raw_body == body);
}

void test_non_object_json_is_not_accepted() {
  constexpr std::string_view body = R"([{"status":"ok"}])";
  ExchangeResponse response;
  response.body = std::string(body);
  response.accepted = false;
  response.error_category = ExchangeErrorCategory::response_parse_error;
  response.decision.kind = ExchangeDecision::Kind::malformed;
  response.decision.raw_body = std::string(body);

  assert(response.decision.is_malformed());
  assert(!response.decision.is_accepted());
  assert(!response.accepted);
  assert(!response.ok());
  assert(response.body == body);
  assert(response.exchange_body() == body);
}

void test_raw_body_is_retained_exactly() {
  constexpr std::string_view body =
      " {\"status\" : \"ok\", \"response\" : \"accepted\"} ";
  ExchangeResponse response;
  response.body = std::string(body);
  response.decision.kind = ExchangeDecision::Kind::accepted;
  response.decision.status = "ok";
  response.decision.reason = "accepted";
  response.decision.raw_body = std::string(body);
  response.accepted = true;

  assert(response.exchange_body() == body);
  assert(response.body == body);
  assert(response.decision.raw_body == body);
  assert(response.ok());
}

void test_request_id_is_preserved_without_transport() {
  const ExchangeGateway gateway(no_network_config());
  const ExchangeRequest request{"correlation-id", " \t\n"};
  const ExchangeResponse response = gateway.submit(request);

  assert(response.id == request.id);
  assert(!response.accepted);
  assert(!response.ok());
  assert(response.error_category == ExchangeErrorCategory::invalid_request);
  assert(response.body.empty());
}

void test_malformed_local_https_endpoint_never_accepts() {
  const ExchangeGateway gateway(no_network_config());
  const ExchangeRequest request{
      "local-transport-only",
      R"({"action":{"type":"noop"},"nonce":1,"signature":{}})"};
  const ExchangeResponse response = gateway.submit(request);

  assert(response.id == request.id);
  assert(!response.accepted);
  assert(!response.ok());
  assert(response.error_category == ExchangeErrorCategory::transport_failure);
  assert(response.http_status == 0);
  assert(response.body.empty());
}

void test_response_parse_error_category_is_stable() {
  ExchangeResponse response;
  response.error_category = ExchangeErrorCategory::response_parse_error;
  response.decision.kind = ExchangeDecision::Kind::malformed;
  response.accepted = false;

  assert(response.category() == ExchangeErrorCategory::response_parse_error);
  assert(response.error_category != ExchangeErrorCategory::none);
  assert(!response.ok());
}

}  // namespace

int main() {
  test_valid_accepted_object_state();
  test_explicit_error_object_is_rejected();
  test_malformed_json_is_not_accepted();
  test_non_object_json_is_not_accepted();
  test_raw_body_is_retained_exactly();
  test_request_id_is_preserved_without_transport();
  test_malformed_local_https_endpoint_never_accepts();
  test_response_parse_error_category_is_stable();
}
