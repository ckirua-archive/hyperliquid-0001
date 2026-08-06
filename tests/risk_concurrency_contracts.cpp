#include "risk_state.hpp"

#include <atomic>
#include <barrier>
#include <cassert>
#include <chrono>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace hyperliquid;
using namespace hyperliquid::risk;
using namespace std::chrono_literals;

constexpr std::string_view kAccount = "account-1";

template <typename T>
T identifier(std::string_view value) {
  auto parsed = T::parse(value);
  assert(parsed);
  return std::move(*parsed);
}

central::PrincipalId principal(std::string_view value) {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed);
  return std::move(*parsed);
}

Decimal18 decimal(std::string_view value) {
  auto parsed = parse_nonnegative_decimal18(value);
  assert(parsed);
  return *parsed;
}

SignedDecimal18 positive_quantity(std::string_view value) {
  auto parsed = SignedDecimal18::from_sign_and_magnitude(
      DecimalSign::positive, decimal(value));
  assert(parsed);
  return *parsed;
}

RiskContext context(std::string_view request_id,
                    std::string_view client_order_id) {
  return RiskContext{std::string{kAccount}, PolicyNetwork::mainnet,
                     principal("strategy-a"),
                     identifier<RequestId>(request_id),
                     identifier<ClientOrderId>(client_order_id),
                     std::chrono::steady_clock::time_point{50s}};
}

hyperliquid::risk::RiskDecisionRecord allow_record(
    const RiskContext& value) {
  return hyperliquid::risk::RiskDecisionRecord{
      hyperliquid::risk::RiskDecision::allowed,
      IntentKind::place,
      value.principal_id,
      value.request_id,
      value.client_order_id,
      value.account,
      value.network,
      29U,
      17U,
      19U,
      23U,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      value.evaluated_at,
      {0}};
}

struct CountingAudit final : RiskAuditSink {
  std::atomic<std::size_t> calls{};

  std::expected<void, AuditError> record(
      const hyperliquid::risk::RiskDecisionRecord&) override {
    calls.fetch_add(1U, std::memory_order_relaxed);
    return {};
  }
};

// This fake is deliberately the durable authority rather than an adapter-side
// cache. Its one mutex models W6's compare predicates and insert in one database
// transaction.
struct TransactionalAuthority final : RiskStateAuthority {
  mutable std::mutex mutex;
  Revision account_generation{17U};
  Revision market_generation{19U};
  Revision ledger_generation{23U};
  PolicyEpoch policy_epoch{29U};
  central::FenceToken current_fence{7U, 11U};
  NotionalUnits cap{100U};
  NotionalUnits reserved{};
  std::size_t inserted{};
  bool stale_matching_feed{false};

  std::expected<RiskStateView, SnapshotError> read(
      std::string_view account, const central::PrincipalId&,
      std::span<const std::int64_t>) const override {
    std::scoped_lock lock{mutex};
    if (account != kAccount)
      return std::unexpected(SnapshotError::account_unavailable);
    AccountStateSnapshot feed;
    feed.account = kAccount;
    feed.snapshot_generation = account_generation;
    feed.exchange_watermark = 1U;
    feed.fetched_at = std::chrono::steady_clock::time_point{49s};
    feed.coverage = AccountSnapshotCoverage{true, true, true, true, true, true};
    if (stale_matching_feed) {
      feed.margin.total_reference_exposure = NotionalUnits{1U};
      feed.exposure = {
          AccountAssetExposure{0, NotionalUnits{}, NotionalUnits{1U},
                               NotionalUnits{}, NotionalUnits{1U}}};
      feed.open_orders = {AccountOpenOrderState{
          ClientOrderKey{principal("strategy-a"),
                         identifier<ClientOrderId>("client-feed")},
          identifier<ExchangeOrderId>("101"), 0, positive_quantity("1"),
          NotionalUnits{1U}, false}};
      feed.exchange_watermark = 50U;
    }
    MarketStateSnapshot market{market_generation, {}};
    DurableRiskLedgerSnapshot ledger;
    ledger.generation = ledger_generation;
    ledger.policy_epoch = policy_epoch;
    ledger.fence = current_fence;
    ledger.initial_reconciliation_complete = true;
    if (stale_matching_feed) {
      ledger.reservations = {DurableRiskReservationState{
          identifier<RiskReservationId>("reservation-feed"),
          principal("strategy-a"), identifier<ClientOrderId>("client-feed"),
          RiskDisposition::open, 60U,
          {DurableRiskDelta{
              RiskDelta{0, positive_quantity("10"), NotionalUnits{100U}, 1U},
              false}}}};
    }
    ledger.global_total =
        stale_matching_feed
            ? AggregateRisk{1U, NotionalUnits{100U}, NotionalUnits{100U}}
            : AggregateRisk{static_cast<std::uint32_t>(inserted), reserved,
                            reserved};
    return RiskStateView{
        std::make_shared<const AccountStateSnapshot>(std::move(feed)),
        std::make_shared<const MarketStateSnapshot>(std::move(market)),
        std::make_shared<const DurableRiskLedgerSnapshot>(std::move(ledger))};
  }

  std::expected<RiskPermit, RiskStateTransactionError> compare_and_reserve(
      const RiskContext& request, PolicyEpoch expected_policy,
      Revision expected_account, Revision expected_market,
      Revision expected_ledger, std::span<const RiskDelta> deltas,
      const hyperliquid::risk::RiskDecisionRecord& allow,
      RiskAuditSink& audit) override {
    std::scoped_lock lock{mutex};

    // The request's durable fence is modeled by its suffix. Both fields are
    // compared; matching only the epoch would incorrectly admit request 3.
    central::FenceToken request_fence = current_fence;
    if (request.request_id.value() == "request-stale-counter")
      request_fence.fence_counter -= 1U;
    if (request.request_id.value() == "request-stale-epoch")
      request_fence.fence_epoch -= 1U;
    if (request_fence != current_fence) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::state_conflict,
          StoreError{StoreErrorCode::stale_fence,
                     TransactionBoundary::risk}});
    }

    if (expected_policy != policy_epoch ||
        expected_account != account_generation ||
        expected_market != market_generation ||
        expected_ledger != ledger_generation) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::state_conflict, std::nullopt});
    }

    NotionalUnits requested{};
    for (const RiskDelta& delta : deltas) {
      auto sum = checked_add_notional(requested,
                                      delta.reserved_reference_notional);
      if (!sum) {
        return std::unexpected(RiskStateTransactionError{
            ReservationError::internal, std::nullopt});
      }
      requested = *sum;
    }
    auto prospective = checked_add_notional(reserved, requested);
    if (!prospective) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::internal, std::nullopt});
    }
    if (*prospective > cap) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::unavailable,
          StoreError{StoreErrorCode::full, TransactionBoundary::risk}});
    }

    auto completed = allow;
    const std::string reservation_text =
        inserted == 0U ? "reservation-one" : "reservation-two";
    auto reservation_id = identifier<RiskReservationId>(reservation_text);
    completed.reservation_id = reservation_id;
    if (!audit.record(completed)) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::audit_unavailable, std::nullopt});
    }

    reserved = *prospective;
    ++inserted;
    ++ledger_generation;
    return RiskPermit{std::move(reservation_id), expected_policy,
                      expected_account,
                      std::vector<RiskDelta>{deltas.begin(), deltas.end()}};
  }

  std::expected<void, RiskStateTransactionError> apply_outcome(
      const RiskReservationId&, const central::FenceToken&,
      const NormalizedOrderOutcome&) override {
    return {};
  }

  std::expected<void, RiskStateTransactionError> reconcile(
      const RiskReservationId&, const central::FenceToken&,
      const ReconciledRecoveryRecord&) override {
    return {};
  }
};

void concurrent_equal_cap_admissions_do_not_over_admit() {
  TransactionalAuthority authority;
  RiskStateAdapter adapter{authority};
  CountingAudit audit;
  const RiskDelta full_cap{0, positive_quantity("1"), NotionalUnits{100U}, 1U};
  const RiskContext first = context("request-1", "client-1");
  const RiskContext second = context("request-2", "client-2");
  const auto first_record = allow_record(first);
  const auto second_record = allow_record(second);

  std::barrier start{3};
  std::atomic<std::size_t> permitted{};
  std::atomic<std::size_t> conflicted{};
  auto submit = [&](const RiskContext& request,
                    const hyperliquid::risk::RiskDecisionRecord& record) {
    start.arrive_and_wait();
    auto result = adapter.compare_and_reserve(
        request, 29U, 17U, 19U, 23U, std::span{&full_cap, 1U}, record, audit);
    if (result) {
      permitted.fetch_add(1U, std::memory_order_relaxed);
    } else {
      assert(result.error() == ReservationError::state_conflict);
      conflicted.fetch_add(1U, std::memory_order_relaxed);
    }
  };

  std::thread one{submit, std::cref(first), std::cref(first_record)};
  std::thread two{submit, std::cref(second), std::cref(second_record)};
  start.arrive_and_wait();
  one.join();
  two.join();

  assert(permitted.load(std::memory_order_relaxed) == 1U);
  assert(conflicted.load(std::memory_order_relaxed) == 1U);
  assert(audit.calls.load(std::memory_order_relaxed) == 1U);
  assert(authority.inserted == 1U);
  assert(authority.reserved == authority.cap);
}
void concurrent_stale_feed_snapshots_retain_exact_durable_maximum() {
  TransactionalAuthority authority;
  authority.stale_matching_feed = true;
  RiskStateAdapter adapter{authority};

  constexpr std::size_t reader_count = 8U;
  std::barrier start{reader_count + 1U};
  std::atomic<std::size_t> exact{};
  std::vector<std::thread> readers;
  readers.reserve(reader_count);
  for (std::size_t index = 0; index < reader_count; ++index) {
    readers.emplace_back([&] {
      const std::int64_t assets[] = {0};
      start.arrive_and_wait();
      auto snapshot =
          adapter.snapshot(kAccount, principal("strategy-a"), assets);
      assert(snapshot);
      assert(snapshot->open_risk.size() == 1U);
      assert(snapshot->open_risk.front().remaining_quantity ==
             positive_quantity("10"));
      assert(snapshot->open_risk.front().reserved_reference_notional == 100U);
      assert(snapshot->principal.open_order_count == 1U);
      assert(snapshot->principal.reserved_reference_notional == 100U);
      assert(snapshot->principal.gross_reference_exposure == 100U);
      assert(snapshot->account_total.open_order_count == 1U);
      assert(snapshot->account_total.reserved_reference_notional == 100U);
      assert(snapshot->account_total.gross_reference_exposure == 100U);
      assert(snapshot->global_total.open_order_count == 1U);
      assert(snapshot->global_total.reserved_reference_notional == 100U);
      assert(snapshot->global_total.gross_reference_exposure == 100U);
      exact.fetch_add(1U, std::memory_order_relaxed);
    });
  }
  start.arrive_and_wait();
  for (auto& reader : readers) reader.join();
  assert(exact.load(std::memory_order_relaxed) == reader_count);
}


void full_fence_and_store_capacity_fail_with_typed_causes() {
  TransactionalAuthority authority;
  RiskStateAdapter adapter{authority};
  CountingAudit audit;
  const RiskDelta delta{0, positive_quantity("1"), NotionalUnits{1U}, 1U};

  for (const auto request_id : {std::string_view{"request-stale-counter"},
                                std::string_view{"request-stale-epoch"}}) {
    const RiskContext request = context(request_id, "client-stale");
    const auto record = allow_record(request);
    auto direct = authority.compare_and_reserve(
        request, 29U, 17U, 19U, 23U, std::span{&delta, 1U}, record, audit);
    assert(!direct);
    assert(direct.error().error == ReservationError::state_conflict);
    assert(direct.error().store_error);
    assert(direct.error().store_error->code == StoreErrorCode::stale_fence);
  }

  authority.reserved = authority.cap;
  const RiskContext request = context("request-full", "client-full");
  const auto record = allow_record(request);
  auto direct = authority.compare_and_reserve(
      request, 29U, 17U, 19U, 23U, std::span{&delta, 1U}, record, audit);
  assert(!direct);
  assert(direct.error().error == ReservationError::unavailable);
  assert(direct.error().store_error);
  assert(direct.error().store_error->code == StoreErrorCode::full);

  auto canonical = adapter.compare_and_reserve(
      request, 29U, 17U, 19U, 23U, std::span{&delta, 1U}, record, audit);
  assert(!canonical);
  assert(canonical.error() == ReservationError::unavailable);
  assert(authority.inserted == 0U);
}

}  // namespace

int main() {
  concurrent_equal_cap_admissions_do_not_over_admit();
  concurrent_stale_feed_snapshots_retain_exact_durable_maximum();
  full_fence_and_store_capacity_fail_with_typed_causes();
}
