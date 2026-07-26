#include "order_state.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

namespace {

using hyperliquid::OrderChangeKind;
using hyperliquid::OrderEvent;
using hyperliquid::OrderEventResult;
using hyperliquid::OrderRecord;
using hyperliquid::OrderStateModel;
using hyperliquid::OrderStatus;

OrderEvent make_event(const char* account, const char* client_order_id,
                      OrderStatus status, const char* event_id,
                      std::uint64_t sequence, const char* exchange_order_id,
                      long double quantity, long double filled_quantity,
                      long double remaining_quantity) {
  OrderEvent event(account, client_order_id, status, event_id);
  event.sequence = sequence;
  event.exchange_order_id = exchange_order_id;
  event.quantity = quantity;
  event.filled_quantity = filled_quantity;
  event.remaining_quantity = remaining_quantity;
  return event;
}

OrderRecord make_record(const char* account, const char* client_order_id,
                        OrderStatus status, std::uint64_t sequence,
                        const char* exchange_order_id, long double quantity,
                        long double filled_quantity,
                        long double remaining_quantity) {
  OrderRecord record;
  record.account = account;
  record.client_order_id = client_order_id;
  record.status = status;
  record.sequence = sequence;
  record.exchange_order_id = exchange_order_id;
  record.quantity = quantity;
  record.filled_quantity = filled_quantity;
  record.remaining_quantity = remaining_quantity;
  return record;
}

void assert_record(const OrderRecord& record, const char* account,
                   const char* client_order_id, OrderStatus status,
                   std::uint64_t sequence, std::uint64_t revision,
                   const char* exchange_order_id, long double quantity,
                   long double filled_quantity, long double remaining_quantity) {
  assert(record.account == account);
  assert(record.client_order_id == client_order_id);
  assert(record.status == status);
  assert(record.sequence == sequence);
  assert(record.revision == revision);
  assert(record.exchange_order_id == exchange_order_id);
  assert(record.quantity == quantity);
  assert(record.filled_quantity == filled_quantity);
  assert(record.remaining_quantity == remaining_quantity);
}

void assert_valid_transition(OrderStatus from, OrderStatus to,
                             const char* client_order_id) {
  OrderStateModel model;
  const auto initial = make_event("acct-transitions", client_order_id, from,
                                  "transition-initial", 1U, "exchange-1", 4.0L,
                                  0.0L, 4.0L);
  const auto next = make_event("acct-transitions", client_order_id, to,
                              "transition-next", 2U, "exchange-1", 4.0L,
                              0.0L, 4.0L);

  assert(model.apply(initial) == OrderEventResult::applied);
  assert(model.apply(next) == OrderEventResult::applied);
  const auto record = model.get("acct-transitions", client_order_id);
  assert(record.has_value());
  assert(record->status == to);
  assert(record->revision == 2U);
}

void test_valid_status_transitions() {
  assert_valid_transition(OrderStatus::pending, OrderStatus::open,
                          "pending-open");
  assert_valid_transition(OrderStatus::pending, OrderStatus::partially_filled,
                          "pending-partial");
  assert_valid_transition(OrderStatus::pending, OrderStatus::filled,
                          "pending-filled");
  assert_valid_transition(OrderStatus::pending, OrderStatus::canceled,
                          "pending-canceled");
  assert_valid_transition(OrderStatus::pending, OrderStatus::rejected,
                          "pending-rejected");

  assert_valid_transition(OrderStatus::open, OrderStatus::partially_filled,
                          "open-partial");
  assert_valid_transition(OrderStatus::open, OrderStatus::filled,
                          "open-filled");
  assert_valid_transition(OrderStatus::open, OrderStatus::canceled,
                          "open-canceled");
  assert_valid_transition(OrderStatus::open, OrderStatus::rejected,
                          "open-rejected");

  assert_valid_transition(OrderStatus::partially_filled, OrderStatus::filled,
                          "partial-filled");
  assert_valid_transition(OrderStatus::partially_filled, OrderStatus::canceled,
                          "partial-canceled");
  assert_valid_transition(OrderStatus::partially_filled, OrderStatus::rejected,
                          "partial-rejected");

  assert_valid_transition(OrderStatus::open, OrderStatus::open, "same-status");
}

void test_impossible_regressions_are_rejected_without_mutation() {
  OrderStateModel model;
  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::pending, "regression-1", 10U,
                                "exchange-1", 5.0L, 0.0L, 5.0L)) ==
         OrderEventResult::applied);
  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::open, "regression-2", 20U,
                                "exchange-1", 5.0L, 0.0L, 5.0L)) ==
         OrderEventResult::applied);

  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::pending, "regression-bad-status",
                                21U, "exchange-1", 5.0L, 0.0L, 5.0L)) ==
         OrderEventResult::rejected);
  assert_record(*model.get("acct-regression", "order-1"), "acct-regression",
                "order-1", OrderStatus::open, 20U, 2U, "exchange-1", 5.0L,
                0.0L, 5.0L);

  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::partially_filled,
                                "regression-bad-sequence", 19U, "exchange-1",
                                5.0L, 1.0L, 4.0L)) ==
         OrderEventResult::rejected);
  assert_record(*model.get("acct-regression", "order-1"), "acct-regression",
                "order-1", OrderStatus::open, 20U, 2U, "exchange-1", 5.0L,
                0.0L, 5.0L);

  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::filled, "regression-3", 21U,
                                "exchange-1", 5.0L, 5.0L, 0.0L)) ==
         OrderEventResult::applied);
  assert(model.apply(make_event("acct-regression", "order-1",
                                OrderStatus::open, "regression-terminal-regress",
                                22U, "exchange-1", 5.0L, 5.0L, 0.0L)) ==
         OrderEventResult::rejected);
  assert_record(*model.get("acct-regression", "order-1"), "acct-regression",
                "order-1", OrderStatus::filled, 21U, 3U, "exchange-1", 5.0L,
                5.0L, 0.0L);
}

void test_duplicate_event_ids_are_idempotent() {
  OrderStateModel model;
  assert(model.apply(make_event("acct-dedup", "order-1", OrderStatus::pending,
                                "event-1", 1U, "exchange-1", 2.0L, 0.0L,
                                2.0L)) == OrderEventResult::applied);

  // Event identity is the event id: even changed payload cannot mutate the
  // state after the id has already been accepted.
  assert(model.apply(make_event("acct-dedup", "order-1", OrderStatus::open,
                                "event-1", 2U, "exchange-2", 7.0L, 1.0L,
                                6.0L)) == OrderEventResult::duplicate);
  assert_record(*model.query("acct-dedup", "order-1"), "acct-dedup", "order-1",
                OrderStatus::pending, 1U, 1U, "exchange-1", 2.0L, 0.0L, 2.0L);

  assert(model.apply(make_event("acct-dedup", "order-1", OrderStatus::open,
                                "event-2", 2U, "exchange-1", 2.0L, 0.0L,
                                2.0L)) == OrderEventResult::applied);
  assert(model.apply(make_event("acct-dedup", "order-1", OrderStatus::open,
                                "event-2", 2U, "exchange-1", 2.0L, 0.0L,
                                2.0L)) == OrderEventResult::duplicate);
  assert(model.get("acct-dedup", "order-1")->revision == 2U);
}

void test_concurrent_application_is_atomic() {
  constexpr std::size_t worker_count = 16U;
  OrderStateModel model;
  const OrderEvent event = make_event(
      "acct-concurrent", "order-1", OrderStatus::pending, "shared-event", 1U,
      "exchange-1", 3.0L, 0.0L, 3.0L);
  std::array<OrderEventResult, worker_count> results{};
  std::vector<std::thread> workers;
  workers.reserve(worker_count);
  std::atomic<std::size_t> ready{0U};
  std::atomic<bool> start{false};

  for (std::size_t index = 0U; index < worker_count; ++index) {
    workers.emplace_back([&, index] {
      ready.fetch_add(1U, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      results[index] = model.apply(event);
    });
  }
  while (ready.load(std::memory_order_acquire) != worker_count)
    std::this_thread::yield();
  start.store(true, std::memory_order_release);
  for (auto& worker : workers) worker.join();

  std::size_t applied_count = 0U;
  std::size_t duplicate_count = 0U;
  for (const auto result : results) {
    if (result == OrderEventResult::applied) {
      ++applied_count;
    } else if (result == OrderEventResult::duplicate) {
      ++duplicate_count;
    }
  }
  assert(applied_count == 1U);
  assert(duplicate_count == worker_count - 1U);
  assert(model.size() == 1U);
  assert_record(*model.get("acct-concurrent", "order-1"), "acct-concurrent",
                "order-1", OrderStatus::pending, 1U, 1U, "exchange-1", 3.0L,
                0.0L, 3.0L);
}

void test_snapshot_and_query_return_copies() {
  OrderStateModel model;
  assert(model.apply(make_event("acct-copy", "order-1", OrderStatus::open,
                                "copy-1", 1U, "exchange-1", 8.0L, 0.0L,
                                8.0L)) == OrderEventResult::applied);
  assert(model.apply(make_event("acct-other", "order-2", OrderStatus::pending,
                                "copy-2", 1U, "exchange-2", 1.0L, 0.0L,
                                1.0L)) == OrderEventResult::applied);

  auto query_copy = model.query("acct-copy", "order-1");
  assert(query_copy.has_value());
  query_copy->status = OrderStatus::filled;
  query_copy->exchange_order_id = "mutated-query";

  auto account_snapshot = model.snapshot("acct-copy");
  assert(account_snapshot.size() == 1U);
  account_snapshot.front().status = OrderStatus::canceled;
  account_snapshot.front().quantity = 99.0L;

  auto all_snapshot = model.snapshot();
  assert(all_snapshot.size() == 2U);
  assert(all_snapshot[0].account == "acct-copy");
  assert(all_snapshot[1].account == "acct-other");
  all_snapshot[0].client_order_id = "mutated-snapshot";

  const auto unchanged = model.get("acct-copy", "order-1");
  assert_record(*unchanged, "acct-copy", "order-1", OrderStatus::open, 1U, 1U,
                "exchange-1", 8.0L, 0.0L, 8.0L);
  assert(model.contains("acct-copy", "order-1"));
  assert(!model.contains("acct-copy", "mutated-snapshot"));
}

void test_reconciliation_reports_added_removed_and_updated() {
  OrderStateModel model;
  assert(model.apply(make_event("acct-a", "order-a", OrderStatus::open,
                                "seed-a", 10U, "exchange-a", 10.0L, 0.0L,
                                10.0L)) == OrderEventResult::applied);
  assert(model.apply(make_event("acct-c", "order-c", OrderStatus::pending,
                                "seed-c", 2U, "exchange-c", 4.0L, 0.0L,
                                4.0L)) == OrderEventResult::applied);
  assert(model.apply(make_event("acct-terminal", "order-t", OrderStatus::filled,
                                "seed-t", 7U, "exchange-t", 1.0L, 1.0L,
                                0.0L)) == OrderEventResult::applied);

  const OrderRecord updated_a = make_record(
      "acct-a", "order-a", OrderStatus::partially_filled, 11U, "exchange-a",
      10.0L, 3.0L, 7.0L);
  const OrderRecord added_b = make_record("acct-b", "order-b", OrderStatus::open,
                                         4U, "exchange-b", 6.0L, 0.0L, 6.0L);
  const std::vector<OrderRecord> desired{added_b, updated_a};
  const auto result = model.reconcile(desired);

  assert(result.rejected.empty());
  assert(!result.empty());
  assert(result.converged());
  assert(result.added.size() == 1U);
  assert_record(result.added.front(), "acct-b", "order-b", OrderStatus::open,
                4U, 1U, "exchange-b", 6.0L, 0.0L, 6.0L);
  assert(result.removed.size() == 1U);
  assert_record(result.removed.front(), "acct-c", "order-c", OrderStatus::pending,
                2U, 1U, "exchange-c", 4.0L, 0.0L, 4.0L);
  assert(result.updated.size() == 1U);
  assert_record(result.updated.front().before, "acct-a", "order-a",
                OrderStatus::open, 10U, 1U, "exchange-a", 10.0L, 0.0L, 10.0L);
  assert_record(result.updated.front().after, "acct-a", "order-a",
                OrderStatus::partially_filled, 11U, 2U, "exchange-a", 10.0L,
                3.0L, 7.0L);

  assert(result.changes.size() == 3U);
  assert(result.changes[0].kind == OrderChangeKind::updated);
  assert(result.changes[1].kind == OrderChangeKind::added);
  assert(result.changes[2].kind == OrderChangeKind::removed);
  assert(result.changes[0].before == result.updated.front().before);
  assert(result.changes[0].after == result.updated.front().after);
  assert(result.changes[1].after == result.added.front());
  assert(result.changes[2].before == result.removed.front());

  const auto converged = model.reconcile(desired);
  assert(converged.empty());
  assert(model.size() == 3U);
  assert(model.contains("acct-terminal", "order-t"));
  assert(!model.contains("acct-c", "order-c"));
}

}  // namespace

int main() {
  test_valid_status_transitions();
  test_impossible_regressions_are_rejected_without_mutation();
  test_duplicate_event_ids_are_idempotent();
  test_concurrent_application_is_atomic();
  test_snapshot_and_query_return_copies();
  test_reconciliation_reports_added_removed_and_updated();
}
