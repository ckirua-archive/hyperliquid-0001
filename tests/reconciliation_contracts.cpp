#include "order_gateway_adapter.hpp"

#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using hyperliquid::OpenOrderRecord;
using hyperliquid::OrderGatewayAdapter;
using hyperliquid::OrderStateModel;
using hyperliquid::OrderStatus;

OpenOrderRecord order(const char* account, const char* client_id,
                      const char* exchange_id, OrderStatus status,
                      long double quantity, long double filled,
                      long double remaining, std::uint64_t sequence) {
  OpenOrderRecord result;
  result.account = account;
  result.client_order_id = client_id;
  result.exchange_order_id = exchange_id;
  result.status = status;
  result.quantity = quantity;
  result.filled_quantity = filled;
  result.remaining_quantity = remaining;
  result.sequence = sequence;
  return result;
}

void test_adapter_reconciles_add_update_remove_and_rejects_bad_keys() {
  OrderStateModel model;
  const std::vector<OpenOrderRecord> initial = {
      order("acct-a", "client-a", "exchange-a", OrderStatus::open,
            10.0L, 0.0L, 10.0L, 1U),
  };

  const auto seeded = OrderGatewayAdapter::reconcile(model, initial);
  assert(seeded.converged());
  assert(seeded.added.size() == 1U);
  assert(seeded.removed.empty());
  assert(seeded.updated.empty());
  assert(model.size() == 1U);
  const auto seeded_record = model.get("acct-a", "client-a");
  assert(seeded_record.has_value());
  assert(seeded_record->revision == 1U);
  assert(seeded_record->status == OrderStatus::open);

  const std::vector<OpenOrderRecord> snapshot = {
      order("acct-a", "client-a", "exchange-a", OrderStatus::partially_filled,
            10.0L, 3.0L, 7.0L, 2U),
      order("acct-b", "client-b", "exchange-b", OrderStatus::open,
            4.0L, 0.0L, 4.0L, 4U),
      // Duplicate keys are resolved by a deterministic complete-record rank;
      // the partial fill must win over the open duplicate.
      order("acct-b", "client-b", "exchange-b", OrderStatus::partially_filled,
            4.0L, 2.0L, 2.0L, 5U),
      order("", "missing-account", "exchange-invalid", OrderStatus::open,
            1.0L, 0.0L, 1.0L, 1U),
  };

  const auto reconciled = OrderGatewayAdapter::reconcile(model, snapshot);
  assert(!reconciled.converged());
  assert(reconciled.rejected.size() == 1U);
  assert(reconciled.rejected.front().account.empty());
  assert(reconciled.added.size() == 1U);
  assert(reconciled.added.front().client_order_id == "client-b");
  assert(reconciled.updated.size() == 1U);
  assert(reconciled.updated.front().before.status == OrderStatus::open);
  assert(reconciled.updated.front().after.status == OrderStatus::partially_filled);
  assert(reconciled.updated.front().after.filled_quantity == 3.0L);
  assert(reconciled.updated.front().after.revision == 2U);
  assert(model.size() == 2U);

  const auto updated = model.get("acct-a", "client-a");
  assert(updated.has_value());
  assert(updated->status == OrderStatus::partially_filled);
  assert(updated->filled_quantity == 3.0L);
  assert(updated->revision == 2U);
  const auto duplicate_winner = model.get("acct-b", "client-b");
  assert(duplicate_winner.has_value());
  assert(duplicate_winner->status == OrderStatus::partially_filled);
  assert(duplicate_winner->filled_quantity == 2.0L);
  assert(duplicate_winner->sequence == 5U);

  const std::vector<OpenOrderRecord> valid_snapshot(snapshot.begin(), snapshot.end() - 1);
  const auto idempotent = OrderGatewayAdapter::reconcile(model, valid_snapshot);
  assert(idempotent.empty());
  assert(model.size() == 2U);

  const auto removed = OrderGatewayAdapter::reconcile(
      model, std::vector<OpenOrderRecord>{});
  assert(removed.converged());
  assert(removed.added.empty());
  assert(removed.updated.empty());
  assert(removed.rejected.empty());
  assert(removed.removed.size() == 2U);
  assert(model.size() == 0U);
}

void test_reconciliation_input_preserves_typed_snapshot_fields() {
  const std::vector<OpenOrderRecord> input = {
      order("acct", "client", "exchange", OrderStatus::open,
            12.5L, 1.25L, 11.25L, 8U),
  };
  const auto records = OrderGatewayAdapter::reconciliation_input(input);
  assert(records.size() == 1U);
  assert(records.front().account == "acct");
  assert(records.front().client_order_id == "client");
  assert(records.front().exchange_order_id == "exchange");
  assert(records.front().status == OrderStatus::open);
  assert(records.front().quantity == 12.5L);
  assert(records.front().filled_quantity == 1.25L);
  assert(records.front().remaining_quantity == 11.25L);
  assert(records.front().sequence == 8U);
}

}  // namespace

int main() {
  test_adapter_reconciles_add_update_remove_and_rejects_bad_keys();
  test_reconciliation_input_preserves_typed_snapshot_fields();
}
