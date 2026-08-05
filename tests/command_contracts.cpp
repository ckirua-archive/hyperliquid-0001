#include "command_router.hpp"
#include "hyperliquid.hpp"
#include "hyperliquid_http.hpp"
#include "signed_action.hpp"

#include <cassert>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
namespace {

using hyperliquid::CommandErrorCode;
using hyperliquid::CommandRouter;
using hyperliquid::RoutedCommand;

void test_command_parsing_and_validation() {
  CommandRouter router;

  const auto order = router.parse(
      R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(order.has_value());
  assert(order->kind == RoutedCommand::Kind::place_order);
  assert(order->operation == "place_order");
  assert(order->response == R"({"ok":true,"command":"place_order"})");
  assert(order->order() != nullptr);
  assert(order->order()->asset == 3);
  assert(order->order()->is_buy);
  assert(order->order()->price == "100.5");
  assert(order->order()->size == "2");
  assert(!order->order()->reduce_only);
  assert(order->order()->time_in_force == "Gtc");

  const auto cancel = router.parse(
      R"({"op":"cancel_order","asset":3,"order_id":42})");
  assert(cancel.has_value());
  assert(cancel->kind == RoutedCommand::Kind::cancel_order);
  assert(cancel->cancel() != nullptr);
  assert(cancel->cancel()->asset == 3);
  assert(cancel->cancel()->order_id == 42);
  assert(cancel->response == R"({"ok":true,"command":"cancel_order"})");

  const auto malformed = router.parse(R"({"op":"place_order",)");
  assert(!malformed.has_value());
  assert(malformed.error().code == CommandErrorCode::malformed_json);
  assert(malformed.error().json() ==
         R"({"ok":false,"error":"malformed_json"})");

  const auto missing_command = router.parse(R"({"asset":3})");
  assert(!missing_command.has_value());
  assert(missing_command.error().code == CommandErrorCode::missing_command);
  assert(missing_command.error().json() ==
         R"({"ok":false,"error":"missing_command","field":"op"})");

  const auto unsupported = router.parse(R"({"op":"withdraw"})");
  assert(!unsupported.has_value());
  assert(unsupported.error().code == CommandErrorCode::unsupported_command);
  assert(unsupported.error().command == "withdraw");
  assert(unsupported.error().json() ==
         R"({"ok":false,"error":"unsupported_command","command":"withdraw"})");

  const auto missing_field = router.parse(
      R"({"op":"place_order","asset":3,"is_buy":true,"size":"2"})");
  assert(!missing_field.has_value());
  assert(missing_field.error().code == CommandErrorCode::missing_field);
  assert(missing_field.error().field == "price");

  const auto invalid_type = router.parse(
      R"({"op":"cancel_order","asset":"3","order_id":42})");
  assert(!invalid_type.has_value());
  assert(invalid_type.error().code == CommandErrorCode::invalid_type);
  assert(invalid_type.error().field == "asset");

  const auto invalid_field = router.parse(
      R"({"op":"place_order","asset":3,"is_buy":true,"price":"0","size":"2"})");
  assert(!invalid_field.has_value());
  assert(invalid_field.error().code == CommandErrorCode::invalid_field);
  assert(invalid_field.error().field == "price");

  const auto duplicate = router.parse(
      R"({"op":"cancel_order","asset":3,"asset":4,"order_id":42})");
  assert(!duplicate.has_value());
  assert(duplicate.error().code == CommandErrorCode::duplicate_field);
  assert(duplicate.error().field == "asset");
}

void test_read_only_callbacks_are_injected() {
  std::string seen_operation;
  std::string seen_request;
  int calls = 0;
  CommandRouter router([&](std::string_view operation, std::string_view request) {
    ++calls;
    seen_operation = std::string(operation);
    seen_request = std::string(request);
    if (operation == "runtime_info")
      return std::string{R"({"ok":true,"network":"testnet"})"};
    return std::string{R"({"balances":[{"coin":"USDC","total":"12"}]})"};
  });
  const std::string request = R"({"op":"balances"})";
  const auto result = router.route(request);
  assert(result.has_value());
  assert(result->is_read_only());
  assert(result->kind == RoutedCommand::Kind::read_only);
  assert(result->operation == "balances");
  assert(result->order() == nullptr);
  assert(result->cancel() == nullptr);
  assert(result->response == R"({"balances":[{"coin":"USDC","total":"12"}]})");
  assert(calls == 1);
  assert(seen_operation == "balances");
  assert(seen_request == request);
  const auto positions = router.route(R"({"op":"positions"})");
  assert(positions.has_value());
  assert(positions->is_read_only());
  assert(positions->operation == "positions");
  const auto open_orders = router.route(R"({"op":"open_orders"})");
  assert(open_orders.has_value());
  assert(open_orders->is_read_only());
  assert(open_orders->operation == "open_orders");
  const std::string runtime_request = R"({"op":"runtime_info"})";
  const auto runtime_info = router.route(runtime_request);
  assert(runtime_info.has_value());
  assert(runtime_info->is_read_only());
  assert(runtime_info->kind == RoutedCommand::Kind::read_only);
  assert(runtime_info->operation == "runtime_info");
  assert(runtime_info->response == R"({"ok":true,"network":"testnet"})");
  assert(seen_operation == "runtime_info");
  assert(seen_request == runtime_request);
  assert(calls == 4);

  const auto runtime_extra =
      router.parse(R"({"op":"runtime_info","network":"testnet"})");
  assert(!runtime_extra.has_value());
  assert(runtime_extra.error().code == CommandErrorCode::invalid_field);
  assert(runtime_extra.error().field == "network");

  const auto parsed = router.parse(R"({"op":"positions"})");
  assert(parsed.has_value());
  assert(parsed->is_read_only());
  assert(calls == 4);  // parse is pure and never invokes the callback

  CommandRouter unavailable;
  const auto no_handler = unavailable.route(R"({"op":"open_orders"})");
  assert(!no_handler.has_value());
  assert(no_handler.error().code == CommandErrorCode::read_only_unavailable);
  assert(no_handler.error().json() ==
         R"({"ok":false,"error":"read_only_unavailable","command":"open_orders"})");

  CommandRouter failing([&](std::string_view, std::string_view) -> std::string {
    throw std::runtime_error("injected query failure");
  });
  const auto failed = failing.route(R"({"op":"positions"})");
  assert(!failed.has_value());
  assert(failed.error().code == CommandErrorCode::read_only_failure);
  assert(failed.error().json() ==
         R"({"ok":false,"error":"read_only_failure","command":"positions"})");
}

void test_json_escaping_and_payloads() {
  const std::string controls = "\"\\\b\f\n\r\t\x01\x1f";
  assert(hyperliquid::escape_json_string(controls) ==
         R"(\"\\\b\f\n\r\t\u0001\u001f)");
  assert(hyperliquid::escape_json_string("plain UTF-8: ") == "plain UTF-8: ");

  hyperliquid::OrderRequest order{7, true, "100.50", "2.0", true, "Ioc"};
  std::string payload;
  assert(!hyperliquid::order_payload(order, payload).has_value());
  assert(payload ==
         R"({"action":"order","orders":[{"a":7,"b":true,"p":"100.50","s":"2.0","r":true,"t":{"limit":{"tif":"Ioc"}}}],"grouping":"na"})");

  hyperliquid::CancelRequest cancel{7, 99};
  assert(!hyperliquid::cancel_payload(cancel, payload).has_value());
  assert(payload == R"({"action":"cancel","cancels":[{"a":7,"o":99}]})");

  assert(hyperliquid::validate(hyperliquid::OrderRequest{-1, true, "1", "1", false, "Gtc"})
             ->code == hyperliquid::ErrorCode::invalid_asset);
  assert(hyperliquid::validate(hyperliquid::OrderRequest{1, true, "1", "1", false, "Bad"})
             ->code == hyperliquid::ErrorCode::invalid_time_in_force);
  assert(hyperliquid::validate(hyperliquid::CancelRequest{1, 0})->code ==
         hyperliquid::ErrorCode::invalid_order_id);
}

void test_signed_action_signature_shape() {
  using namespace hyperliquid;
  constexpr std::string_view action_json = R"({"action":"order"})";

  const auto reject_signature = [&](std::string signature_json) {
    const auto result =
        SignedAction::create(std::string(action_json), 7,
                             std::move(signature_json));
    assert(!result.has_value());
    assert(result.error().code == SignedActionErrorCode::invalid_signature_json);
  };
  reject_signature(R"({})");
  reject_signature(R"({"s":"0x2222","v":27})");
  reject_signature(R"({"r":"0x1111","v":27})");
  reject_signature(
      R"({"r":"0x1111111111111111111111111111111111111111111111111111111111111111","s":"0x2222222222222222222222222222222222222222222222222222222222222222","v":26})");

  const std::string valid_signature =
      R"({"r":"0x1111111111111111111111111111111111111111111111111111111111111111","s":"0x2222222222222222222222222222222222222222222222222222222222222222","v":27})";
  const auto valid =
      SignedAction::create(std::string(action_json), 7, valid_signature);
  assert(valid.has_value());
  assert(valid->action_json() == action_json);
  assert(valid->nonce() == 7);
  assert(valid->signature_json() == valid_signature);
}

void test_signed_action_envelope_guards() {
  using namespace hyperliquid;
  const HttpConfig config{Network::testnet, "not-a-url", std::chrono::seconds(1)};
  HttpTransport transport(config);

  const HttpResult empty = transport.exchange("");
  assert(!empty.ok());
  assert(empty.error_code == HttpErrorCode::invalid_request);

  const HttpResult unsigned_payload = transport.exchange(R"({"action":"order"})");
  assert(!unsigned_payload.ok());
  assert(unsigned_payload.error_code == HttpErrorCode::invalid_request);

  const HttpResult primitive_signature = transport.exchange(R"({"signature":"sig"})");
  assert(!primitive_signature.ok());
  assert(primitive_signature.error_code == HttpErrorCode::invalid_request);

  const HttpResult signed_response =
      transport.exchange(R"({"signature":{},"action":"order"})");
  assert(!signed_response.ok());
  assert(signed_response.error_code == HttpErrorCode::invalid_url);

  bool callback_called = false;
  transport.exchange(R"({"action":"order"})", [&](HttpResult result) {
    callback_called = true;
    assert(!result.ok());
    assert(result.error_code == HttpErrorCode::invalid_request);
  });
  assert(callback_called);
}

}  // namespace

int main() {
  test_command_parsing_and_validation();
  test_read_only_callbacks_are_injected();
  test_json_escaping_and_payloads();
  test_signed_action_signature_shape();
  test_signed_action_envelope_guards();
}
