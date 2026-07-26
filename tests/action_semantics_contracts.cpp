#include "command_router.hpp"
#include "hyperliquid.hpp"

#include <cassert>
#include <string>
#include <string_view>

namespace {

using hyperliquid::BatchCancelRequest;
using hyperliquid::BatchOrderRequest;
using hyperliquid::CommandErrorCode;
using hyperliquid::CommandRouter;
using hyperliquid::ErrorCode;
using hyperliquid::OrderRequest;
using hyperliquid::RoutedCommand;

constexpr std::string_view order_json =
    R"({"asset":7,"is_buy":true,"price":"100.50","size":"2.0","reduce_only":true,"time_in_force":"Ioc"})";
constexpr std::string_view second_order_json =
    R"({"asset":8,"is_buy":false,"price":"99","size":"3","reduce_only":false,"time_in_force":"Alo"})";

void assert_command_error(const hyperliquid::Result& result,
                          CommandErrorCode code, std::string_view field) {
  assert(!result.has_value());
  assert(result.error().code == code);
  assert(result.error().field == field);
}

void test_existing_order_and_cancel_commands_remain_supported() {
  CommandRouter router;

  const auto order = router.parse(
      R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2"})");
  assert(order.has_value());
  assert(order->kind == RoutedCommand::Kind::place_order);
  assert(order->order() != nullptr);
  assert(order->order()->time_in_force == "Gtc");
  assert(!order->order()->reduce_only);
  assert(order->response == R"({"ok":true,"command":"place_order"})");

  const auto cancel = router.parse(R"({"op":"cancel_order","asset":3,"order_id":42})");
  assert(cancel.has_value());
  assert(cancel->kind == RoutedCommand::Kind::cancel_order);
  assert(cancel->cancel() != nullptr);
  assert(cancel->cancel()->asset == 3);
  assert(cancel->cancel()->order_id == 42);
  assert(cancel->response == R"({"ok":true,"command":"cancel_order"})");
}

void test_amend_order_parsing() {
  CommandRouter router;
  const auto amended = router.parse(
      R"({"op":"amend_order","order_id":42,"order":)" +
      std::string(order_json) + "}");
  assert(amended.has_value());
  assert(amended->kind == RoutedCommand::Kind::amend_order);
  assert(amended->operation == "amend_order");
  assert(amended->response == R"({"ok":true,"command":"amend_order"})");
  assert(amended->amend() != nullptr);
  assert(amended->amend()->order_id == 42);
  assert(amended->amend()->order.asset == 7);
  assert(amended->amend()->order.is_buy);
  assert(amended->amend()->order.price == "100.50");
  assert(amended->amend()->order.size == "2.0");
  assert(amended->amend()->order.reduce_only);
  assert(amended->amend()->order.time_in_force == "Ioc");

  const auto alias = router.parse(
      R"({"op":"modify_order","order_id":42,"order":)" +
      std::string(order_json) + "}");
  assert(alias.has_value());
  assert(alias->kind == RoutedCommand::Kind::amend_order);
  assert(alias->modify() != nullptr);
  assert(alias->operation == "modify_order");
}

void test_batch_order_and_cancel_parsing() {
  CommandRouter router;
  const auto batch = router.parse(
      R"({"op":"batch_place_orders","orders":[)" +
      std::string(order_json) + "," + std::string(second_order_json) + "]}");
  assert(batch.has_value());
  assert(batch->kind == RoutedCommand::Kind::batch_place_orders);
  assert(batch->batch_orders() != nullptr);
  assert(batch->batch_orders()->orders.size() == 2);
  assert(batch->batch_orders()->orders[0].asset == 7);
  assert(batch->batch_orders()->orders[1].asset == 8);
  assert(batch->response == R"({"ok":true,"command":"batch_place_orders"})");

  const auto batch_alias = router.parse(
      R"({"op":"batch_place","orders":[)" + std::string(order_json) + "]}");
  assert(batch_alias.has_value());
  assert(batch_alias->kind == RoutedCommand::Kind::batch_place_orders);
  assert(batch_alias->batch_place() != nullptr);

  const auto cancels = router.parse(
      R"({"op":"batch_cancel_orders","cancels":[{"asset":7,"order_id":42},{"asset":8,"order_id":43}]})");
  assert(cancels.has_value());
  assert(cancels->kind == RoutedCommand::Kind::batch_cancel_orders);
  assert(cancels->batch_cancels() != nullptr);
  assert(cancels->batch_cancels()->cancels.size() == 2);
  assert(cancels->batch_cancels()->cancels[0].asset == 7);
  assert(cancels->batch_cancels()->cancels[0].order_id == 42);
  assert(cancels->batch_cancels()->cancels[1].order_id == 43);
  assert(cancels->response == R"({"ok":true,"command":"batch_cancel_orders"})");

  const auto cancel_alias = router.parse(
      R"({"op":"batch_cancel_order","cancels":[{"asset":7,"order_id":42}]})");
  assert(cancel_alias.has_value());
  assert(cancel_alias->kind == RoutedCommand::Kind::batch_cancel_orders);
  assert(cancel_alias->batch_cancel() != nullptr);
}

void test_exact_deterministic_action_payloads() {
  const OrderRequest first{7, true, "100.50", "2.0", true, "Ioc"};
  const OrderRequest second{8, false, "99", "3", false, "Alo"};
  std::string payload = "stale";

  assert(!hyperliquid::amend_payload(hyperliquid::AmendRequest{42, first}, payload)
              .has_value());
  assert(payload ==
         R"({"action":"batchModify","modifies":[{"oid":42,"order":{"a":7,"b":true,"p":"100.50","s":"2.0","r":true,"t":{"limit":{"tif":"Ioc"}}}}]})");

  assert(!hyperliquid::batch_order_payload(BatchOrderRequest{{first, second}}, payload)
              .has_value());
  assert(payload ==
         R"({"action":"order","orders":[{"a":7,"b":true,"p":"100.50","s":"2.0","r":true,"t":{"limit":{"tif":"Ioc"}}},{"a":8,"b":false,"p":"99","s":"3","r":false,"t":{"limit":{"tif":"Alo"}}}],"grouping":"na"})");

  assert(!hyperliquid::batch_cancel_payload(
               BatchCancelRequest{{hyperliquid::CancelRequest{7, 42},
                                   hyperliquid::CancelRequest{8, 43}}},
               payload)
              .has_value());
  assert(payload == R"({"action":"cancel","cancels":[{"a":7,"o":42},{"a":8,"o":43}]})");

  assert(!hyperliquid::modify_payload(hyperliquid::ModifyRequest{42, first}, payload)
              .has_value());
  assert(payload ==
         R"({"action":"batchModify","modifies":[{"oid":42,"order":{"a":7,"b":true,"p":"100.50","s":"2.0","r":true,"t":{"limit":{"tif":"Ioc"}}}}]})");
  assert(!hyperliquid::batch_place_payload(BatchOrderRequest{{first}}, payload)
              .has_value());
}

void test_missing_wrong_type_and_duplicate_fields_are_rejected() {
  CommandRouter router;

  assert_command_error(router.parse(R"({"op":"amend_order","order":)" +
                                     std::string(order_json) + "}"),
                       CommandErrorCode::missing_field, "order_id");
  assert_command_error(router.parse(R"({"op":"amend_order","order_id":42})"),
                       CommandErrorCode::missing_field, "order");
  assert_command_error(router.parse(
                           R"({"op":"amend_order","order_id":"42","order":)" +
                           std::string(order_json) + "}"),
                       CommandErrorCode::invalid_type, "order_id");
  assert_command_error(router.parse(
                           "{\"op\":\"amend_order\",\"order_id\":42,\"order\":[]}"),
                       CommandErrorCode::invalid_type, "order");
  assert_command_error(router.parse(
                           R"({"op":"amend_order","order_id":42,"order":{"asset":7,"is_buy":true,"price":100,"size":"2"}})"),
                       CommandErrorCode::invalid_type, "price");
  assert_command_error(router.parse(
                           R"({"op":"amend_order","order_id":42,"order":{"asset":7,"is_buy":true,"price":"1","size":"2","asset":8}})"),
                       CommandErrorCode::duplicate_field, "asset");

  assert_command_error(router.parse(R"({"op":"batch_place_orders"})"),
                       CommandErrorCode::missing_field, "orders");
  assert_command_error(router.parse(R"({"op":"batch_place_orders","orders":{}})"),
                       CommandErrorCode::invalid_type, "orders");
  assert_command_error(router.parse(
                           R"({"op":"batch_place_orders","orders":[{"asset":7,"is_buy":true,"price":"1"}]})"),
                       CommandErrorCode::missing_field, "size");
  assert_command_error(router.parse(
                           R"({"op":"batch_place_orders","orders":[{"asset":7,"is_buy":true,"price":"1","size":"2","size":"3"}]})"),
                       CommandErrorCode::duplicate_field, "size");

  assert_command_error(router.parse(R"({"op":"batch_cancel_orders"})"),
                       CommandErrorCode::missing_field, "cancels");
  assert_command_error(router.parse(R"({"op":"batch_cancel_orders","cancels":{}})"),
                       CommandErrorCode::invalid_type, "cancels");
  assert_command_error(router.parse(
                           R"({"op":"batch_cancel_orders","cancels":[{"asset":7}]})"),
                       CommandErrorCode::missing_field, "order_id");
  assert_command_error(router.parse(
                           R"({"op":"batch_cancel_orders","cancels":[{"asset":7,"order_id":"42"}]})"),
                       CommandErrorCode::invalid_type, "order_id");
  assert_command_error(router.parse(
                           R"({"op":"batch_cancel_orders","cancels":[{"asset":7,"order_id":42,"asset":8}]})"),
                       CommandErrorCode::duplicate_field, "asset");
}

void test_empty_batches_and_unsupported_extra_fields_are_rejected() {
  CommandRouter router;

  const auto empty_orders = router.parse(R"({"op":"batch_place_orders","orders":[]})");
  assert_command_error(empty_orders, CommandErrorCode::invalid_field, "orders");
  assert(empty_orders.error().json() ==
         R"({"ok":false,"error":"invalid_field","field":"orders"})");

  const auto empty_cancels = router.parse(R"({"op":"batch_cancel_orders","cancels":[]})");
  assert_command_error(empty_cancels, CommandErrorCode::invalid_field, "cancels");

  assert_command_error(router.parse(
                           R"({"op":"amend_order","order_id":42,"order":)" +
                           std::string(order_json) + R"(,"extra":true})"),
                       CommandErrorCode::invalid_field, "extra");
  assert_command_error(router.parse(
                           R"({"op":"amend_order","order_id":42,"order":{"asset":7,"is_buy":true,"price":"1","size":"2","extra":true}})"),
                       CommandErrorCode::invalid_field, "extra");
  assert_command_error(router.parse(
                           R"({"op":"batch_place_orders","orders":[{"asset":7,"is_buy":true,"price":"1","size":"2","extra":true}]})"),
                       CommandErrorCode::invalid_field, "extra");
  assert_command_error(router.parse(
                           R"({"op":"batch_cancel_orders","cancels":[{"asset":7,"order_id":42,"extra":true}]})"),
                       CommandErrorCode::invalid_field, "extra");
  assert_command_error(router.parse(
                           R"({"op":"batch_place_orders","orders":[],"extra":true})"),
                       CommandErrorCode::invalid_field, "extra");
}

}  // namespace

int main() {
  test_existing_order_and_cancel_commands_remain_supported();
  test_amend_order_parsing();
  test_batch_order_and_cancel_parsing();
  test_exact_deterministic_action_payloads();
  test_missing_wrong_type_and_duplicate_fields_are_rejected();
  test_empty_batches_and_unsupported_extra_fields_are_rejected();
}
