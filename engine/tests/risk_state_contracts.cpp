#include "risk_state.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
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

SignedDecimal18 quantity(std::string_view value, DecimalSign sign) {
  auto parsed = SignedDecimal18::from_sign_and_magnitude(sign, decimal(value));
  assert(parsed);
  return *parsed;
}

NormalizedOrderOutcome outcome(CanonicalOrderOutcome value) {
  return NormalizedOrderOutcome{
      value,
      OutcomeSource::exchange_response,
      OutcomeFailureCategory::none,
      OutcomeReason::none,
      OutcomeCorrelation{principal("strategy-a"), "request-1", "client-1",
                         std::nullopt, 9U},
      OutcomeQuantities{},
      std::nullopt,
      SubmissionPhase::awaiting_reply,
      false,
      value == CanonicalOrderOutcome::indeterminate,
      false};
}

AccountStateSnapshot account_snapshot(
    std::chrono::steady_clock::time_point fetched_at) {
  const ClientOrderKey open_key{principal("strategy-a"),
                                identifier<ClientOrderId>("client-open")};
  const ClientOrderKey unknown_key{principal("strategy-b"),
                                   identifier<ClientOrderId>("client-unknown")};
  AccountStateSnapshot state;
  state.account = kAccount;
  state.snapshot_generation = 17U;
  state.exchange_watermark = 91U;
  state.fetched_at = fetched_at;
  state.coverage = AccountSnapshotCoverage{true, true, true, true, true, true};
  state.positions = {
      AccountPositionState{0, quantity("2", DecimalSign::positive)}};
  state.margin.total_reference_exposure = NotionalUnits{55U};
  state.exposure = {AccountAssetExposure{0, NotionalUnits{5U},
                                        NotionalUnits{20U},
                                        NotionalUnits{30U},
                                        NotionalUnits{55U}}};
  state.open_orders = {AccountOpenOrderState{
      open_key, identifier<ExchangeOrderId>("101"), 0,
      quantity("1", DecimalSign::positive), NotionalUnits{20U}, false}};
  state.indeterminate_submissions = {IndeterminateSubmissionReservation{
      identifier<RiskReservationId>("reservation-unknown"), unknown_key, 0,
      quantity("3", DecimalSign::negative), NotionalUnits{30U}, false}};
  return state;
}

DurableRiskLedgerSnapshot ledger_snapshot() {
  const auto strategy_a = principal("strategy-a");
  const auto strategy_b = principal("strategy-b");
  DurableRiskLedgerSnapshot ledger;
  ledger.generation = 23U;
  ledger.policy_epoch = 29U;
  ledger.fence = central::FenceToken{7U, 11U};
  ledger.initial_reconciliation_complete = true;
  ledger.reservations = {
      DurableRiskReservationState{
          identifier<RiskReservationId>("reservation-unknown"), strategy_b,
          identifier<ClientOrderId>("client-unknown"),
          RiskDisposition::submission_unknown,
          90U,
          {DurableRiskDelta{
              RiskDelta{0, quantity("3", DecimalSign::negative),
                        NotionalUnits{30U}, 1U},
              false}}},
      DurableRiskReservationState{
          identifier<RiskReservationId>("reservation-pending"), strategy_a,
          identifier<ClientOrderId>("client-pending"),
          RiskDisposition::reserved,
          90U,
          {DurableRiskDelta{
              RiskDelta{0, quantity("4", DecimalSign::positive),
                        NotionalUnits{40U}, 1U},
              false}}},
      DurableRiskReservationState{
          identifier<RiskReservationId>("reservation-fallback-open"),
          strategy_b, identifier<ClientOrderId>("client-fallback-open"),
          RiskDisposition::open,
          90U,
          {DurableRiskDelta{
              RiskDelta{0, quantity("1", DecimalSign::negative),
                        NotionalUnits{10U}, 1U},
              false}}},
      DurableRiskReservationState{
          identifier<RiskReservationId>("reservation-released"), strategy_a,
          identifier<ClientOrderId>("client-released"),
          RiskDisposition::released,
          90U,
          {DurableRiskDelta{
              RiskDelta{0, quantity("9", DecimalSign::positive),
                        NotionalUnits{90U}, 1U},
              false}}},
  };
  ledger.global_total =
      AggregateRisk{9U, NotionalUnits{900U}, NotionalUnits{1000U}};
  return ledger;
}
DurableRiskLedgerSnapshot matching_open_ledger(
    std::int64_t asset, SignedDecimal18 remaining,
    NotionalUnits reserved_notional, bool reduce_only,
    Revision account_exchange_watermark) {
  DurableRiskLedgerSnapshot ledger;
  ledger.generation = 24U;
  ledger.policy_epoch = 29U;
  ledger.fence = central::FenceToken{7U, 11U};
  ledger.initial_reconciliation_complete = true;
  ledger.reservations = {DurableRiskReservationState{
      identifier<RiskReservationId>("reservation-matching-open"),
      principal("strategy-a"), identifier<ClientOrderId>("client-open"),
      RiskDisposition::open, account_exchange_watermark,
      {DurableRiskDelta{
          RiskDelta{asset, remaining, reserved_notional, 1U}, reduce_only}}}};
  ledger.global_total =
      AggregateRisk{9U, NotionalUnits{900U}, NotionalUnits{1000U}};
  return ledger;
}

struct RecordingAudit final : RiskAuditSink {
  std::size_t calls{};
  std::expected<void, AuditError> record(
      const hyperliquid::risk::RiskDecisionRecord&) override {
    ++calls;
    return {};
  }
};

struct FakeAuthority final : RiskStateAuthority {
  RiskStateView current;
  std::optional<RiskStateTransactionError> reserve_error;
  std::size_t reserve_calls{};
  std::size_t outcome_calls{};
  std::size_t reconcile_calls{};
  PolicyEpoch seen_epoch{};
  Revision seen_account{};
  Revision seen_market{};
  Revision seen_ledger{};
  central::FenceToken seen_fence{};

  std::expected<RiskStateView, SnapshotError> read(
      std::string_view, const central::PrincipalId&,
      std::span<const std::int64_t>) const override {
    return current;
  }

  std::expected<RiskPermit, RiskStateTransactionError> compare_and_reserve(
      const RiskContext&, PolicyEpoch epoch, Revision account,
      Revision market, Revision ledger, std::span<const RiskDelta> deltas,
      const hyperliquid::risk::RiskDecisionRecord& allow_record,
      RiskAuditSink& audit) override {
    ++reserve_calls;
    seen_epoch = epoch;
    seen_account = account;
    seen_market = market;
    seen_ledger = ledger;
    if (reserve_error) return std::unexpected(*reserve_error);
    auto completed = allow_record;
    auto id = identifier<RiskReservationId>("reservation-new");
    completed.reservation_id = id;
    if (!audit.record(completed)) {
      return std::unexpected(RiskStateTransactionError{
          ReservationError::audit_unavailable, std::nullopt});
    }
    return RiskPermit{id, epoch, account,
                      std::vector<RiskDelta>{deltas.begin(), deltas.end()}};
  }

  std::expected<void, RiskStateTransactionError> apply_outcome(
      const RiskReservationId&, const central::FenceToken& fence,
      const NormalizedOrderOutcome&) override {
    ++outcome_calls;
    seen_fence = fence;
    return {};
  }

  std::expected<void, RiskStateTransactionError> reconcile(
      const RiskReservationId&, const central::FenceToken& fence,
      const ReconciledRecoveryRecord&) override {
    ++reconcile_calls;
    seen_fence = fence;
    return {};
  }
};

RiskContext context(std::chrono::steady_clock::time_point now) {
  return RiskContext{std::string{kAccount}, PolicyNetwork::mainnet,
                     principal("strategy-a"),
                     identifier<RequestId>("request-1"),
                     identifier<ClientOrderId>("client-1"), now};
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

void exact_snapshot_uses_feed_and_durable_fallback() {
  const auto fetched_at = std::chrono::steady_clock::time_point{20s};
  FakeAuthority authority;
  authority.current = RiskStateView{
      std::make_shared<const AccountStateSnapshot>(account_snapshot(fetched_at)),
      std::make_shared<const MarketStateSnapshot>(MarketStateSnapshot{
          19U,
          {MarketPrice{0, decimal("10"), fetched_at - 1s,
                       std::chrono::system_clock::time_point{}, 44U, true}}}),
      std::make_shared<const DurableRiskLedgerSnapshot>(ledger_snapshot())};
  RiskStateAdapter adapter{authority};

  const std::int64_t assets[] = {0};
  auto snapshot = adapter.snapshot(kAccount, principal("strategy-a"), assets);
  assert(snapshot);
  assert(snapshot->account_revision == 17U);
  assert(snapshot->market_revision == 19U);
  assert(snapshot->ledger_revision == 23U);
  assert(snapshot->account_observed_at == fetched_at);
  assert(snapshot->initial_reconciliation_complete);
  assert(snapshot->positions.size() == 1U);
  assert(snapshot->prices.size() == 1U);

  // Feed-open, feed-unknown, durable pending, and durable open fallback. The
  // duplicate durable unknown and released reservation are not double counted.
  assert(snapshot->open_risk.size() == 4U);
  assert(snapshot->account_total.open_order_count == 4U);
  assert(snapshot->account_total.reserved_reference_notional == 100U);
  assert(snapshot->account_total.gross_reference_exposure == 105U);
  assert(snapshot->principal.open_order_count == 2U);
  assert(snapshot->principal.reserved_reference_notional == 60U);
  assert(snapshot->principal.gross_reference_exposure == 60U);
  assert(snapshot->global_total.open_order_count == 9U);

  const auto unknown = std::find_if(
      snapshot->open_risk.begin(), snapshot->open_risk.end(),
      [](const OpenRisk& entry) {
        return entry.client_order_id == "client-unknown";
      });
  assert(unknown != snapshot->open_risk.end());
  assert(unknown->disposition == RiskDisposition::submission_unknown);
  assert(unknown->reserved_reference_notional == 30U);
}
void feed_requires_authoritative_reservation_evidence() {
  const auto fetched_at = std::chrono::steady_clock::time_point{25s};
  const std::int64_t assets[] = {0};
  auto snapshot_with = [&](AccountStateSnapshot account,
                           DurableRiskLedgerSnapshot ledger) {
    FakeAuthority authority;
    authority.current = RiskStateView{
        std::make_shared<const AccountStateSnapshot>(std::move(account)),
        std::make_shared<const MarketStateSnapshot>(
            MarketStateSnapshot{19U, {}}),
        std::make_shared<const DurableRiskLedgerSnapshot>(std::move(ledger))};
    RiskStateAdapter adapter{authority};
    return adapter.snapshot(kAccount, principal("strategy-a"), assets);
  };

  // The matching feed row is older and smaller. It is replaced by the durable
  // maximum rather than summed or allowed to release ninety-nine units.
  auto stale = snapshot_with(
      account_snapshot(fetched_at),
      matching_open_ledger(0, quantity("5", DecimalSign::positive),
                           NotionalUnits{100U}, false, 100U));
  assert(stale);
  assert(stale->open_risk.size() == 2U);
  const auto retained = std::find_if(
      stale->open_risk.begin(), stale->open_risk.end(),
      [](const OpenRisk& entry) {
        return entry.client_order_id == "client-open";
      });
  assert(retained != stale->open_risk.end());
  assert(retained->remaining_quantity ==
         quantity("5", DecimalSign::positive));
  assert(retained->reserved_reference_notional == 100U);
  assert(stale->principal.open_order_count == 1U);
  assert(stale->principal.reserved_reference_notional == 100U);
  assert(stale->principal.gross_reference_exposure == 100U);
  assert(stale->account_total.open_order_count == 2U);
  assert(stale->account_total.reserved_reference_notional == 130U);
  assert(stale->account_total.gross_reference_exposure == 135U);
  assert(stale->global_total.open_order_count == 9U);
  assert(stale->global_total.reserved_reference_notional == 900U);
  assert(stale->global_total.gross_reference_exposure == 1000U);

  // A strictly newer feed can deduplicate only an exactly agreeing row.
  auto exact = snapshot_with(
      account_snapshot(fetched_at),
      matching_open_ledger(0, quantity("1", DecimalSign::positive),
                           NotionalUnits{20U}, false, 90U));
  assert(exact);
  assert(exact->open_risk.size() == 2U);
  assert(exact->principal.open_order_count == 1U);
  assert(exact->principal.reserved_reference_notional == 20U);
  assert(exact->account_total.open_order_count == 2U);
  assert(exact->account_total.reserved_reference_notional == 50U);
  assert(exact->account_total.gross_reference_exposure == 55U);
  auto missing_watermark = snapshot_with(
      account_snapshot(fetched_at),
      matching_open_ledger(0, quantity("1", DecimalSign::positive),
                           NotionalUnits{20U}, false, 0U));
  assert(!missing_watermark);
  assert(missing_watermark.error() == SnapshotError::internal);


  // A newer watermark is ordering evidence, not permission to accept
  // conflicting risk-bearing fields.
  for (auto contradiction :
       {matching_open_ledger(0, quantity("2", DecimalSign::positive),
                             NotionalUnits{20U}, false, 90U),
        matching_open_ledger(0, quantity("1", DecimalSign::positive),
                             NotionalUnits{21U}, false, 90U),
        matching_open_ledger(1, quantity("1", DecimalSign::positive),
                             NotionalUnits{20U}, false, 90U),
        matching_open_ledger(0, quantity("1", DecimalSign::positive),
                             NotionalUnits{20U}, true, 90U)}) {
    auto rejected =
        snapshot_with(account_snapshot(fetched_at), std::move(contradiction));
    assert(!rejected);
    assert(rejected.error() == SnapshotError::internal);
  }
}


void malformed_or_incomplete_authority_fails_closed() {
  const auto now = std::chrono::steady_clock::time_point{30s};
  auto account = account_snapshot(now - 10s);
  account.coverage.open_orders = false;
  FakeAuthority authority;
  authority.current = RiskStateView{
      std::make_shared<const AccountStateSnapshot>(std::move(account)),
      std::make_shared<const MarketStateSnapshot>(
          MarketStateSnapshot{19U, {}}),
      std::make_shared<const DurableRiskLedgerSnapshot>(ledger_snapshot())};
  RiskStateAdapter adapter{authority};
  const std::int64_t assets[] = {0};
  auto unavailable = adapter.snapshot(kAccount, principal("strategy-a"), assets);
  assert(!unavailable);
  assert(unavailable.error() == SnapshotError::internal);

  // Freshness is never invented by the adapter; the authoritative timestamp is
  // passed through for RiskService's policy-age check.
  auto complete = account_snapshot(now - 10s);
  authority.current.account =
      std::make_shared<const AccountStateSnapshot>(std::move(complete));
  auto stale = adapter.snapshot(kAccount, principal("strategy-a"), assets);
  assert(stale);
  assert(stale->account_observed_at == now - 10s);
}

void transaction_and_effects_are_delegated_once() {
  const auto now = std::chrono::steady_clock::time_point{40s};
  FakeAuthority authority;
  authority.current = RiskStateView{
      std::make_shared<const AccountStateSnapshot>(account_snapshot(now)),
      std::make_shared<const MarketStateSnapshot>(MarketStateSnapshot{}),
      std::make_shared<const DurableRiskLedgerSnapshot>(ledger_snapshot())};
  RiskStateAdapter adapter{authority};
  RecordingAudit audit;
  const RiskContext request = context(now);
  const RiskDelta delta{0, quantity("1", DecimalSign::positive),
                        NotionalUnits{10U}, 1U, NotionalUnits{20U}, 1U};
  const auto record = allow_record(request);

  auto permit = adapter.compare_and_reserve(request, 29U, 17U, 19U, 23U,
                                            std::span{&delta, 1U}, record,
                                            audit);
  assert(permit);
  assert(permit->deltas().size() == 1U);
  assert(permit->deltas().front().released_reference_notional == 20U);
  assert(permit->deltas().front().released_open_order_count == 1U);
  assert(authority.reserve_calls == 1U);
  assert(audit.calls == 1U);
  assert(authority.seen_epoch == 29U && authority.seen_account == 17U &&
         authority.seen_market == 19U && authority.seen_ledger == 23U);

  authority.reserve_error = RiskStateTransactionError{
      ReservationError::state_conflict,
      StoreError{StoreErrorCode::stale_fence, TransactionBoundary::risk}};
  auto stale_fence = adapter.compare_and_reserve(
      request, 29U, 17U, 19U, 23U, std::span{&delta, 1U}, record, audit);
  assert(!stale_fence);
  assert(stale_fence.error() == ReservationError::state_conflict);
  assert(authority.reserve_error->store_error->code ==
         StoreErrorCode::stale_fence);

  const auto id = identifier<RiskReservationId>("reservation-new");
  const central::FenceToken full_fence{7U, 11U};
  auto applied = adapter.apply_outcome(
      id, full_fence, outcome(CanonicalOrderOutcome::indeterminate));
  assert(applied);
  assert(authority.outcome_calls == 1U);
  assert(authority.seen_fence == full_fence);

  const ReconciledRecoveryRecord reconciled{
      RequestKey{principal("strategy-a"), identifier<RequestId>("request-1")},
      ClientOrderKey{principal("strategy-a"),
                     identifier<ClientOrderId>("client-1")},
      ReconciliationObservation{CanonicalOrderOutcome::canceled, std::nullopt,
                                OutcomeQuantities{}, std::nullopt, true},
      outcome(CanonicalOrderOutcome::canceled), std::nullopt, true};
  auto reconciled_result = adapter.reconcile(id, full_fence, reconciled);
  assert(reconciled_result);
  assert(authority.reconcile_calls == 1U);
}

void canonical_outcomes_retain_or_release() {
  assert(risk_disposition_after(outcome(CanonicalOrderOutcome::indeterminate)) ==
         RiskDisposition::submission_unknown);
  assert(risk_disposition_after(outcome(CanonicalOrderOutcome::open)) ==
         RiskDisposition::open);
  assert(risk_disposition_after(outcome(CanonicalOrderOutcome::rejected)) ==
         RiskDisposition::released);
  assert(risk_disposition_after(outcome(CanonicalOrderOutcome::canceled)) ==
         RiskDisposition::released);
  assert(retains_risk_exposure(RiskDisposition::reserved));
  assert(retains_risk_exposure(RiskDisposition::submission_unknown));
  assert(!retains_risk_exposure(RiskDisposition::released));
}

}  // namespace

int main() {
  exact_snapshot_uses_feed_and_durable_fallback();
  feed_requires_authoritative_reservation_evidence();
  malformed_or_incomplete_authority_fails_closed();
  transaction_and_effects_are_delegated_once();
  canonical_outcomes_retain_or_release();
}
