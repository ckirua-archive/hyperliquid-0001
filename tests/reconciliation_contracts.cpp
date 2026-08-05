#include "account_state.hpp"
#include "order_gateway_adapter.hpp"

#include <cassert>
#include <cstdint>
#include <chrono>
#include <string>
#include <vector>
#include <type_traits>
#include <utility>

namespace {

using hyperliquid::OpenOrderRecord;
using hyperliquid::OrderGatewayAdapter;
using hyperliquid::OrderStateModel;
using hyperliquid::OrderStatus;

using hyperliquid::AccountAssetExposure;
using hyperliquid::AccountBalanceState;
using hyperliquid::AccountMarginState;
using hyperliquid::AccountOpenOrderState;
using hyperliquid::AccountPositionState;
using hyperliquid::AccountSnapshotCoverage;
using hyperliquid::AccountStateApplyDisposition;
using hyperliquid::AccountStateProjection;
using hyperliquid::AccountStateProjectionError;
using hyperliquid::AccountStateSnapshot;
using hyperliquid::ClientOrderId;
using hyperliquid::ClientOrderKey;
using hyperliquid::ExchangeOrderId;
using hyperliquid::IndeterminateSubmissionReservation;
using hyperliquid::RiskReservationId;
using central::PrincipalId;
using hyperliquid::risk::Decimal18;
using hyperliquid::risk::DecimalSign;
using hyperliquid::risk::SignedDecimal18;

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

template <typename Identifier>
Identifier identifier(const char* value) {
  const auto parsed = Identifier::parse(value);
  assert(parsed.has_value());
  return *parsed;
}

PrincipalId principal(const char* value) {
  const auto parsed = PrincipalId::parse(value);
  assert(parsed.has_value());
  return *parsed;
}

SignedDecimal18 signed_units(DecimalSign sign, std::uint64_t units) {
  const auto parsed =
      SignedDecimal18::from_sign_and_magnitude(sign, Decimal18{units});
  assert(parsed.has_value());
  return *parsed;
}

AccountStateSnapshot complete_account_snapshot(
    std::chrono::steady_clock::time_point fetched_at,
    std::uint64_t generation = 1U, std::uint64_t watermark = 100U) {
  const ClientOrderKey open_key{
      principal("principal-open"), identifier<ClientOrderId>("client-open")};
  const ClientOrderKey unknown_key{
      principal("principal-unknown"),
      identifier<ClientOrderId>("client-unknown")};
  return AccountStateSnapshot{
      "acct",
      generation,
      watermark,
      fetched_at,
      AccountSnapshotCoverage{true, true, true, true, true, true},
      std::vector<AccountPositionState>{
          AccountPositionState{
              1, signed_units(DecimalSign::negative, 10U)}},
      std::vector<AccountBalanceState>{
          AccountBalanceState{"USDC", Decimal18{10U}, Decimal18{3U},
                              Decimal18{7U}}},
      AccountMarginState{signed_units(DecimalSign::positive, 100U),
                         Decimal18{50U}, Decimal18{20U}, 15U},
      std::vector<AccountAssetExposure>{AccountAssetExposure{
          1, 4U, 5U, 6U, 15U}},
      std::vector<AccountOpenOrderState>{AccountOpenOrderState{
          open_key, identifier<ExchangeOrderId>("exchange-open"), 1,
          signed_units(DecimalSign::positive, 2U), 5U, false}},
      std::vector<IndeterminateSubmissionReservation>{
          IndeterminateSubmissionReservation{
              identifier<RiskReservationId>("reservation-unknown"),
              unknown_key, 1,
              signed_units(DecimalSign::negative, 3U), 6U, false}}};
}

void test_account_state_requires_one_complete_exact_fresh_snapshot() {
  static_assert(std::is_same_v<
                decltype(AccountPositionState::settled_quantity),
                SignedDecimal18>);
  static_assert(std::is_same_v<
                decltype(AccountOpenOrderState::remaining_quantity),
                SignedDecimal18>);
  static_assert(std::is_same_v<
                decltype(AccountBalanceState::available), Decimal18>);

  using namespace std::chrono_literals;
  const auto now = std::chrono::steady_clock::time_point{10s};
  AccountStateProjection projection{"acct", 10s};

  AccountStateSnapshot partial = complete_account_snapshot(now);
  partial.coverage.open_orders = false;
  const auto partial_result = projection.apply(std::move(partial), now);
  assert(!partial_result.has_value());
  assert(partial_result.error() ==
         AccountStateProjectionError::incomplete_snapshot);
  assert(projection.current(now).error() ==
         AccountStateProjectionError::unavailable);

  AccountStateSnapshot mismatched = complete_account_snapshot(now);
  mismatched.account = "other-account";
  const auto mismatched_result = projection.apply(std::move(mismatched), now);
  assert(!mismatched_result.has_value());
  assert(mismatched_result.error() ==
         AccountStateProjectionError::account_mismatch);

  AccountStateSnapshot future = complete_account_snapshot(now + 1ns);
  const auto future_result = projection.apply(std::move(future), now);
  assert(!future_result.has_value());
  assert(future_result.error() ==
         AccountStateProjectionError::future_snapshot);

  const auto applied = projection.apply(complete_account_snapshot(now), now);
  assert(applied == AccountStateApplyDisposition::applied);
  assert(projection.ready(now + 10s));
  assert(!projection.ready(now + 10s + 1ns));
  assert(projection.current(now + 10s + 1ns).error() ==
         AccountStateProjectionError::stale_snapshot);
}

void test_account_state_is_monotonic_contradiction_safe_and_retains_unknown() {
  using namespace std::chrono_literals;
  const auto start = std::chrono::steady_clock::time_point{20s};
  AccountStateProjection projection{"acct", 30s};
  assert(projection.apply(complete_account_snapshot(start), start) ==
         AccountStateApplyDisposition::applied);

  AccountStateSnapshot next =
      complete_account_snapshot(start + 1s, 2U, 101U);
  next.indeterminate_submissions.clear();
  next.exposure.front().unknown_submission_reference_notional = 0U;
  next.exposure.front().total_reference_notional = 9U;
  next.margin.total_reference_exposure = 9U;
  const auto advanced = projection.apply(std::move(next), start + 1s);
  assert(advanced == AccountStateApplyDisposition::applied);
  const auto current = projection.current(start + 1s);
  assert(current.has_value());
  assert(current->get().snapshot_generation == 2U);
  assert(current->get().indeterminate_submissions.size() == 1U);
  assert(current->get().exposure.front()
             .unknown_submission_reference_notional == 6U);
  assert(current->get().margin.total_reference_exposure == 15U);

  AccountStateSnapshot stale_generation =
      complete_account_snapshot(start + 2s, 1U, 101U);
  const auto stale_generation_result =
      projection.apply(std::move(stale_generation), start + 2s);
  assert(!stale_generation_result.has_value());
  assert(stale_generation_result.error() ==
         AccountStateProjectionError::out_of_order);

  AccountStateSnapshot stale_watermark =
      complete_account_snapshot(start + 2s, 3U, 100U);
  const auto stale_watermark_result =
      projection.apply(std::move(stale_watermark), start + 2s);
  assert(!stale_watermark_result.has_value());
  assert(stale_watermark_result.error() ==
         AccountStateProjectionError::out_of_order);

  AccountStateSnapshot contradictory =
      complete_account_snapshot(start + 2s, 3U, 102U);
  contradictory.balances.front().available.units += 1U;
  const auto contradictory_result =
      projection.apply(std::move(contradictory), start + 2s);
  assert(!contradictory_result.has_value());
  assert(contradictory_result.error() ==
         AccountStateProjectionError::contradictory_data);
  assert(projection.current(start + 2s)->get().snapshot_generation == 2U);

  AccountStateSnapshot stale =
      complete_account_snapshot(start, 3U, 102U);
  const auto stale_result = projection.apply(std::move(stale), start + 30s + 1ns);
  assert(!stale_result.has_value());
  assert(stale_result.error() == AccountStateProjectionError::stale_snapshot);
}

}  // namespace

int main() {
  test_adapter_reconciles_add_update_remove_and_rejects_bad_keys();
  test_reconciliation_input_preserves_typed_snapshot_fields();
  test_account_state_requires_one_complete_exact_fresh_snapshot();
  test_account_state_is_monotonic_contradiction_safe_and_retains_unknown();
}
