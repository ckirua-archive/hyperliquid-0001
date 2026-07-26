#include "client_order_registry.hpp"
#include "command_router.hpp"
#include "request_deduplicator.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <optional>
#include <chrono>
#include <cstddef>
#include <string_view>
#include <string>
#include <thread>
#include <vector>

namespace {

using hyperliquid::ClientOrderRegistry;
using hyperliquid::CommandErrorCode;
using hyperliquid::CommandRouter;
using hyperliquid::RequestDeduplicator;
using hyperliquid::Reservation;

constexpr std::string_view place_prefix =
    R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})";

void test_parser_preserves_write_identity_metadata() {
  CommandRouter router;
  const auto placed = router.parse(
      R"({"op":"place_order","request_id":"req-7","client_order_id":"coid-7","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(placed.has_value());
  assert(placed->request_id == "req-7");
  assert(placed->client_order_id == "coid-7");
  assert(placed->order() != nullptr);

  const auto canceled = router.parse(
      R"({"op":"cancel_order","request_id":"req-cancel","client_order_id":"coid-cancel","asset":3,"order_id":42})");
  assert(canceled.has_value());
  assert(canceled->request_id == "req-cancel");
  assert(canceled->client_order_id == "coid-cancel");
  assert(canceled->cancel() != nullptr);

  const auto read_only = router.parse(R"({"op":"balances"})");
  assert(read_only.has_value());
  assert(read_only->request_id.empty());
  assert(read_only->client_order_id.empty());
  const auto read_only_metadata = router.parse(
      R"({"op":"balances","request_id":"read-only-must-remain-unchanged"})");
  assert(!read_only_metadata.has_value());
  assert(read_only_metadata.error().code == CommandErrorCode::invalid_field);

}

void test_parser_identity_bounds_and_strict_fields() {
  CommandRouter router;
  const auto missing = router.parse(place_prefix);
  assert(missing.has_value());
  assert(missing->request_id.empty());
  assert(missing->client_order_id.empty());

  const auto duplicate = router.parse(
      R"({"op":"place_order","request_id":"a","request_id":"b","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!duplicate.has_value());
  assert(duplicate.error().code == CommandErrorCode::duplicate_field);
  assert(duplicate.error().field == "request_id");

  const auto unknown = router.parse(
      R"({"op":"place_order","request_id":"a","client_order_id":"coid","payload":"must-be-rejected","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!unknown.has_value());
  assert(unknown.error().code == CommandErrorCode::invalid_field);

  const auto wrong_type = router.parse(
      R"({"op":"place_order","request_id":7,"client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!wrong_type.has_value());
  assert(wrong_type.error().code == CommandErrorCode::invalid_type);
  assert(wrong_type.error().field == "request_id");

  const auto empty = router.parse(
      R"({"op":"place_order","request_id":"","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!empty.has_value());
  assert(empty.error().code == CommandErrorCode::invalid_field);
  assert(empty.error().field == "request_id");

  const std::string too_long(257U, 'x');
  const auto oversized = router.parse(
      std::string(R"({"op":"place_order","request_id":")") + too_long +
      R"(","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!oversized.has_value());
  assert(oversized.error().code == CommandErrorCode::invalid_field);
  assert(oversized.error().field == "request_id");

  const auto control = router.parse(
      R"({"op":"place_order","request_id":"ok\u0001","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!control.has_value());
  assert(control.error().code == CommandErrorCode::invalid_field);
  assert(control.error().field == "request_id");
}

void test_deduplicator_identity_concurrency_and_cached_response() {
  RequestDeduplicator deduplicator(
      RequestDeduplicator::Config{32, std::chrono::seconds(1)});

  // Distinct request identities from one client coexist, while one identity is
  // atomically reserved only once. Client identity is part of the key.
  assert(deduplicator.reserve(7U, "request-a") == Reservation::reserved);
  assert(deduplicator.reserve(7U, "request-b") == Reservation::reserved);
  assert(deduplicator.reserve(7U, "request-a") == Reservation::in_flight);
  assert(deduplicator.reserve(8U, "request-a") == Reservation::reserved);

  deduplicator.complete(7U, "request-a", R"({"accepted":true,"request_id":"request-a"})");
  const auto cached = deduplicator.cached_response(7U, "request-a");
  assert(cached.has_value());
  assert(*cached == R"({"accepted":true,"request_id":"request-a"})");
  assert(deduplicator.reserve(7U, "request-a") == Reservation::completed);

  const std::string signed_payload(4097U, 's');
  deduplicator.complete(7U, "request-b", signed_payload);
  assert(!deduplicator.cached_response(7U, "request-b").has_value());
  assert(deduplicator.reserve(7U, "request-b") == Reservation::completed);

  deduplicator.release(7U, "request-b");
  assert(deduplicator.reserve(7U, "request-b") == Reservation::reserved);

  constexpr std::size_t workers = 16U;
  std::array<Reservation, workers> outcomes{};
  std::vector<std::thread> threads;
  threads.reserve(workers);
  for (std::size_t i = 0; i < workers; ++i) {
    threads.emplace_back([&, i] {
      outcomes[i] = deduplicator.reserve(99U, "concurrent-request");
    });
  }
  for (auto& thread : threads) thread.join();
  assert(std::count(outcomes.begin(), outcomes.end(), Reservation::reserved) == 1);
  assert(std::count(outcomes.begin(), outcomes.end(), Reservation::in_flight) ==
         workers - 1U);
}

void test_deduplicator_cached_response_ttl_and_redaction() {
  RequestDeduplicator deduplicator(
      RequestDeduplicator::Config{8, std::chrono::milliseconds(2)});
  deduplicator.reserve(4U, "ttl-request");
  deduplicator.complete(4U, "ttl-request", "redacted-response");
  assert(deduplicator.cached_response(4U, "ttl-request") ==
         std::optional<std::string>("redacted-response"));

  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  assert(deduplicator.purge_expired() == 1U);
  assert(!deduplicator.cached_response(4U, "ttl-request").has_value());
  assert(deduplicator.reserve(4U, "ttl-request") == Reservation::reserved);

}

void test_client_order_ownership_conflict_concurrency_release_and_cache() {
  ClientOrderRegistry registry(
      ClientOrderRegistry::Config{32, std::chrono::seconds(1), 64U});

  const auto first = registry.reserve(11U, "client-order-1");
  assert(first == decltype(first)::reserved);
  assert(registry.reserve(11U, "client-order-2") == decltype(first)::reserved);
  assert(registry.reserve(11U, "client-order-1") == decltype(first)::in_flight);
  assert(registry.reserve(11U, "") == decltype(first)::invalid_identifier);
  assert(registry.reserve(11U, std::string(257U, 'x')) ==
         decltype(first)::invalid_identifier);

  assert(registry.reserve(12U, "client-order-1") ==
         decltype(first)::ownership_conflict);

  registry.complete(11U, "client-order-1",
                    R"({"accepted":true,"client_order_id":"client-order-1"})");
  assert(registry.reserve(11U, "client-order-1") == decltype(first)::completed);
  assert(registry.cached_response(11U, "client-order-1") ==
         std::optional<std::string>(
             R"({"accepted":true,"client_order_id":"client-order-1"})"));
  assert(registry.reserve(12U, "client-order-1") ==
         decltype(first)::ownership_conflict);

  registry.release(11U, "client-order-1");
  assert(registry.reserve(12U, "client-order-1") == decltype(first)::reserved);

  constexpr std::size_t workers = 12U;
  std::array<hyperliquid::ClientOrderReservation, workers> outcomes{};
  std::vector<std::thread> threads;
  for (std::size_t i = 0; i < workers; ++i) {
    threads.emplace_back([&, i] {
      outcomes[i] = registry.reserve(21U, "concurrent-order");
    });
  }
  for (auto& thread : threads) thread.join();
  assert(std::count(outcomes.begin(), outcomes.end(), decltype(first)::reserved) ==
         1);
  assert(std::count(outcomes.begin(), outcomes.end(), decltype(first)::in_flight) ==
         workers - 1U);

  registry.complete(21U, "concurrent-order", std::string(65U, 'x'));
  assert(!registry.cached_response(21U, "concurrent-order").has_value());
}

void test_client_order_ttl_expires_completed_only() {
  ClientOrderRegistry registry(
      ClientOrderRegistry::Config{8, std::chrono::milliseconds(2), 128U});
  registry.reserve(1U, "completed");
  registry.complete(1U, "completed", "cached");
  registry.reserve(1U, "in-flight");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  assert(registry.purge_expired() == 1U);
  assert(registry.reserve(1U, "completed") ==
         decltype(registry.reserve(1U, "completed"))::reserved);
  assert(registry.reserve(1U, "in-flight") ==
         decltype(registry.reserve(1U, "in-flight"))::in_flight);
}

}  // namespace

int main() {
  test_parser_preserves_write_identity_metadata();
  test_parser_identity_bounds_and_strict_fields();
  test_deduplicator_identity_concurrency_and_cached_response();
  test_deduplicator_cached_response_ttl_and_redaction();
  test_client_order_ownership_conflict_concurrency_release_and_cache();
  test_client_order_ttl_expires_completed_only();
}
