#include "risk.hpp"

#include <barrier>
#include <cassert>
#include <chrono>
#include <deque>
#include <memory>
#include <thread>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace hyperliquid;
using namespace hyperliquid::risk;
using namespace std::chrono_literals;

constexpr std::string_view kAccount =
    "0x1111111111111111111111111111111111111111";

std::string policy_json() {
  return R"json({
    "schema_version":1,
    "policy_id":"risk-contract",
    "account":"0x1111111111111111111111111111111111111111",
    "network":"mainnet",
    "mode":"full",
    "startup_kill_switch":true,
    "max_batch_orders":3,
    "max_account_state_age_ms":1000,
    "max_market_age_ms":1000,
    "reference_source":"oracle",
    "limits":{
      "global":{"max_open_orders":4,"max_reserved_reference_notional":"300","max_gross_reference_exposure":"300"},
      "account":{"max_open_orders":3,"max_reserved_reference_notional":"200","max_gross_reference_exposure":"200"},
      "principal_default":{"max_open_orders":2,"max_reserved_reference_notional":"100","max_gross_reference_exposure":"100"},
      "principal_overrides":{}
    },
    "assets":{
      "0":{
        "max_order_size":"10",
        "max_order_notional":"100",
        "max_abs_position":"10",
        "max_abs_exposure":"100",
        "max_buy_deviation_bps":1000,
        "max_sell_deviation_bps":1000
      },
      "1":{
        "max_order_size":"10",
        "max_order_notional":"100",
        "max_abs_position":"10",
        "max_abs_exposure":"100",
        "max_buy_deviation_bps":1000,
        "max_sell_deviation_bps":1000
      }
    }
  })json";
}

Decimal18 decimal(std::string_view value) {
  auto parsed = parse_nonnegative_decimal18(value);
  assert(parsed);
  return *parsed;
}

SignedDecimal18 quantity(std::string_view magnitude, DecimalSign sign) {
  auto parsed = SignedDecimal18::from_sign_and_magnitude(sign,
                                                         decimal(magnitude));
  assert(parsed);
  return *parsed;
}

struct FakeSnapshots final : RiskSnapshotProvider {
  mutable std::size_t calls{};
  mutable std::deque<std::expected<RiskSnapshot, SnapshotError>> scripted;
  RiskSnapshot current;
  explicit FakeSnapshots(RiskSnapshot initial)
      : current(std::move(initial)) {}

  std::expected<RiskSnapshot, SnapshotError> snapshot(
      std::string_view, const central::PrincipalId&,
      std::span<const std::int64_t>) const override {
    ++calls;
    if (scripted.empty()) return current;
    auto value = std::move(scripted.front());
    scripted.pop_front();
    return value;
  }
};

struct FakeReservations final : RiskReservationStore {
  std::size_t calls{};
  std::deque<ReservationError> failures;
  std::vector<RiskDelta> last_deltas;

  std::expected<RiskPermit, ReservationError> compare_and_reserve(
      const RiskContext&, PolicyEpoch epoch, Revision account_revision,
      Revision, Revision, std::span<const RiskDelta> deltas,
      const hyperliquid::risk::RiskDecisionRecord& allow_record,
      RiskAuditSink& audit) override {
    ++calls;
    last_deltas.assign(deltas.begin(), deltas.end());
    if (!failures.empty()) {
      auto error = failures.front();
      failures.pop_front();
      return std::unexpected(error);
    }
    auto id = RiskReservationId::parse("reservation-1");
    assert(id);
    auto completed = allow_record;
    completed.reservation_id = *id;
    if (!audit.record(completed))
      return std::unexpected(ReservationError::audit_unavailable);
    return RiskPermit{std::move(*id), epoch, account_revision,
                      std::vector<RiskDelta>{deltas.begin(), deltas.end()}};
  }
};

struct FakeAudit final : RiskAuditSink {
  std::size_t calls{};
  bool fail{};
  std::optional<RiskCode> last_rejection;

  std::expected<void, AuditError> record(
      const hyperliquid::risk::RiskDecisionRecord& decision) override {
    ++calls;
    last_rejection = decision.rejection_code;
    if (fail) return std::unexpected(AuditError::unavailable);
    return {};
  }
};

RiskSnapshot clean_snapshot(std::chrono::steady_clock::time_point now) {
  auto principal = central::PrincipalId::parse("strategy-a");
  assert(principal);
  return RiskSnapshot{
      std::string{kAccount},
      7,
      11,
      13,
      now - 1s,
      true,
      true,
      {MarketPrice{0, decimal("10"), now - 1s,
                   std::chrono::system_clock::time_point{}, 8, true}},
      {PositionState{0, SignedDecimal18::zero()}},
      {},
      AggregateRisk{0, 0, 0},
      AggregateRisk{0, 0, 0},
      AggregateRisk{0, 0, 0},
  };
}

RiskContext context_at(std::chrono::steady_clock::time_point now) {
  auto principal = central::PrincipalId::parse("strategy-a");
  auto request = RequestId::parse("request-1");
  auto client_order = ClientOrderId::parse("client-order-1");
  assert(principal && request && client_order);
  return RiskContext{std::string{kAccount}, PolicyNetwork::mainnet,
                     std::move(*principal), std::move(*request),
                     std::move(*client_order), now};
}

OrderRequest order(std::string price = "10", std::string size = "1",
                   bool buy = true, bool reduce_only = false,
                   std::int64_t asset = 0) {
  return OrderRequest{asset, buy, std::move(price), std::move(size),
                      reduce_only, "Gtc"};
}

struct Fixture {
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::time_point{10s};
  RiskPolicyPublisher policies;
  RuntimeRiskControl control;
  FakeSnapshots snapshots{clean_snapshot(now)};
  FakeReservations reservations;
  FakeAudit audit;
  std::unique_ptr<RiskService> service;

  Fixture() {
    const std::int64_t known[] = {0, 1};
    auto published = policies.publish_json(
        policy_json(), PolicyValidationContext{kAccount, PolicyNetwork::mainnet,
                                                false, known});
    assert(published);
    service = std::make_unique<RiskService>(policies, control, snapshots,
                                            reservations, audit);
  }

  void enable() {
    const auto before = control.snapshot();
    auto principal = central::PrincipalId::parse("operator");
    assert(principal);
    auto result = control.disengage(*principal, "contract activation",
                                    before.generation);
    assert(result && !result->engaged);
  }
};

struct ReservationFailureCase {
  ReservationError error;
  RiskCode code;
  std::optional<KillReason> kill_reason;
};

constexpr ReservationFailureCase kReservationFailures[] = {
    {ReservationError::state_conflict, RiskCode::state_conflict, std::nullopt},
    {ReservationError::audit_unavailable, RiskCode::audit_unavailable,
     KillReason::audit_unavailable},
    {ReservationError::unavailable, RiskCode::internal_failure,
     KillReason::store_unavailable},
    {ReservationError::internal, RiskCode::internal_failure,
     KillReason::internal_failure},
};

void assert_reservation_failure(const ReservationFailureCase& expected,
                                bool cancel) {
  Fixture fixture;
  fixture.enable();
  fixture.reservations.failures.push_back(expected.error);
  const std::size_t expected_attempts =
      expected.error == ReservationError::state_conflict ? 2 : 1;
  if (expected_attempts == 2)
    fixture.reservations.failures.push_back(expected.error);

  OrderIntent intent = cancel ? OrderIntent{CancelIntent{77}}
                              : OrderIntent{PlaceIntent{order()}};
  auto result =
      fixture.service->evaluate_and_reserve(intent, context_at(fixture.now));

  assert(!result);
  assert(result.error().code == expected.code);
  assert(fixture.reservations.calls == expected_attempts);
  assert(fixture.snapshots.calls == (cancel ? 0 : expected_attempts));
  assert(fixture.audit.calls == 1);
  assert(fixture.audit.last_rejection == expected.code);
  const KillSwitchSnapshot kill_switch = fixture.control.snapshot();
  assert(kill_switch.engaged == expected.kill_reason.has_value());
  if (expected.kill_reason)
    assert(kill_switch.reason == *expected.kill_reason);
}

void test_fixed_precedence_and_exact_boundaries() {
  Fixture killed;
  killed.snapshots.current.account_healthy = false;
  auto denied = killed.service->evaluate_and_reserve(
      PlaceIntent{order("1000", "1000", true, false, 99)},
      context_at(killed.now));
  assert(!denied && denied.error().code == RiskCode::kill_switch);
  assert(killed.snapshots.calls == 0);
  assert(killed.reservations.calls == 0);

  Fixture static_precedence;
  static_precedence.enable();
  auto two_violations = static_precedence.service->evaluate_and_reserve(
      PlaceIntent{order("20", "11")}, context_at(static_precedence.now));
  assert(!two_violations);
  assert(two_violations.error().code == RiskCode::order_size_limit);
  assert(static_precedence.snapshots.calls == 0);

  Fixture equality;
  equality.enable();
  auto exact = equality.service->evaluate_and_reserve(
      PlaceIntent{order("10", "10")}, context_at(equality.now));
  assert(exact);
  assert(equality.reservations.last_deltas.size() == 1);
  assert(equality.reservations.last_deltas[0].reserved_reference_notional ==
         as_notional(decimal("100")));

  Fixture above;
  above.enable();
  auto one_unit_above = above.service->evaluate_and_reserve(
      PlaceIntent{order("10", "10.000000000000000001")},
      context_at(above.now));
  assert(!one_unit_above);
  assert(one_unit_above.error().code == RiskCode::order_size_limit);
}

void test_stale_state_and_market_precedence() {
  Fixture market;
  market.enable();
  market.snapshots.current.prices[0].observed_at = market.now - 1001ms;
  market.snapshots.current.account_healthy = false;
  auto result = market.service->evaluate_and_reserve(
      PlaceIntent{order()}, context_at(market.now));
  assert(!result && result.error().code == RiskCode::market_data_stale);
  assert(market.reservations.calls == 0);

  Fixture account;
  account.enable();
  account.snapshots.current.account_observed_at = account.now - 1001ms;
  result = account.service->evaluate_and_reserve(
      PlaceIntent{order()}, context_at(account.now));
  assert(!result && result.error().code == RiskCode::account_state_stale);
}

void test_reduce_only_and_unknown_exposure() {
  Fixture reducing;
  reducing.enable();
  reducing.snapshots.current.positions[0].settled_quantity =
      quantity("2", DecimalSign::positive);
  reducing.snapshots.current.principal.gross_reference_exposure =
      as_notional(decimal("20"));
  reducing.snapshots.current.account_total.gross_reference_exposure =
      as_notional(decimal("20"));
  reducing.snapshots.current.global_total.gross_reference_exposure =
      as_notional(decimal("20"));
  auto exact = reducing.service->evaluate_and_reserve(
      PlaceIntent{order("10", "2", false, true)},
      context_at(reducing.now));
  assert(exact);

  Fixture excessive;
  excessive.enable();
  excessive.snapshots.current.positions[0].settled_quantity =
      quantity("2", DecimalSign::positive);
  auto result = excessive.service->evaluate_and_reserve(
      PlaceIntent{order("10", "2.000000000000000001", false, true)},
      context_at(excessive.now));
  assert(!result &&
         result.error().code == RiskCode::reduce_only_exceeds_position);

  Fixture wrong_side;
  wrong_side.enable();
  wrong_side.snapshots.current.positions[0].settled_quantity =
      quantity("2", DecimalSign::positive);
  result = wrong_side.service->evaluate_and_reserve(
      PlaceIntent{order("10", "1", true, true)}, context_at(wrong_side.now));
  assert(!result && result.error().code == RiskCode::reduce_only_wrong_side);

  Fixture unknown;
  unknown.enable();
  auto owner = central::PrincipalId::parse("strategy-a");
  assert(owner);
  unknown.snapshots.current.open_risk.push_back(OpenRisk{
      0, *owner, "unknown-order", 42, quantity("5", DecimalSign::positive),
      as_notional(decimal("50")), false, RiskDisposition::submission_unknown});
  unknown.snapshots.current.principal =
      AggregateRisk{1, as_notional(decimal("50")),
                    as_notional(decimal("50"))};
  unknown.snapshots.current.account_total = unknown.snapshots.current.principal;
  unknown.snapshots.current.global_total = unknown.snapshots.current.principal;
  result = unknown.service->evaluate_and_reserve(
      PlaceIntent{order("10", "6")}, context_at(unknown.now));
  assert(!result && result.error().code == RiskCode::position_limit);
  assert(unknown.reservations.calls == 0);

  Fixture remediation;
  remediation.enable();
  remediation.snapshots.current.positions[0].settled_quantity =
      quantity("12", DecimalSign::positive);
  remediation.snapshots.current.principal.gross_reference_exposure =
      as_notional(decimal("120"));
  remediation.snapshots.current.account_total.gross_reference_exposure =
      as_notional(decimal("220"));
  remediation.snapshots.current.global_total.gross_reference_exposure =
      as_notional(decimal("320"));
  auto over_limit_reduction = remediation.service->evaluate_and_reserve(
      PlaceIntent{order("10", "1", false, true)},
      context_at(remediation.now));
  assert(over_limit_reduction);
  assert(remediation.reservations.last_deltas.size() == 1);
  assert(remediation.reservations.last_deltas[0].worst_case_quantity ==
         quantity("1", DecimalSign::negative));

  Fixture non_reduce_escape;
  non_reduce_escape.enable();
  non_reduce_escape.snapshots.current.positions[0].settled_quantity =
      quantity("12", DecimalSign::positive);
  auto ordinary_reduction = non_reduce_escape.service->evaluate_and_reserve(
      PlaceIntent{order("10", "1", false, false)},
      context_at(non_reduce_escape.now));
  assert(!ordinary_reduction);
  assert(ordinary_reduction.error().code == RiskCode::position_limit);
  assert(non_reduce_escape.reservations.calls == 0);
}

void test_cancel_bypasses_kill_and_snapshots() {
  Fixture fixture;
  auto result = fixture.service->evaluate_and_reserve(
      CancelIntent{77}, context_at(fixture.now));
  assert(result);
  assert(fixture.snapshots.calls == 0);
  assert(fixture.reservations.calls == 1);
  assert(fixture.reservations.last_deltas.empty());
}

void test_amend_and_batch_are_atomic() {
  Fixture amend;
  amend.enable();
  auto owner = central::PrincipalId::parse("strategy-a");
  assert(owner);
  amend.snapshots.current.open_risk.push_back(OpenRisk{
      0, *owner, "old", 77, quantity("1", DecimalSign::positive),
      as_notional(decimal("10")), false, RiskDisposition::open});
  amend.snapshots.current.principal =
      AggregateRisk{1, as_notional(decimal("10")),
                    as_notional(decimal("10"))};
  amend.snapshots.current.account_total = amend.snapshots.current.principal;
  amend.snapshots.current.global_total = amend.snapshots.current.principal;
  auto replacement = amend.service->evaluate_and_reserve(
      AmendIntent{77, order("10", "2")}, context_at(amend.now));
  assert(replacement);
  assert(amend.reservations.last_deltas.size() == 1);
  assert(amend.reservations.last_deltas[0].released_open_order_count == 1);
  assert(amend.reservations.last_deltas[0].released_reference_notional ==
         as_notional(decimal("10")));

  Fixture missing;
  missing.enable();
  auto missing_result = missing.service->evaluate_and_reserve(
      AmendIntent{77, order()}, context_at(missing.now));
  assert(!missing_result &&
         missing_result.error().code == RiskCode::amend_target_unknown);
  assert(missing.reservations.calls == 0);


  Fixture cross_asset;
  cross_asset.enable();
  cross_asset.snapshots.current.prices.push_back(
      MarketPrice{1, decimal("10"), cross_asset.now - 1s,
                  std::chrono::system_clock::time_point{}, 9, true});
  cross_asset.snapshots.current.positions.push_back(
      PositionState{1, SignedDecimal18::zero()});
  cross_asset.snapshots.current.open_risk.push_back(OpenRisk{
      0, *owner, "asset-zero", 88, quantity("1", DecimalSign::positive),
      as_notional(decimal("10")), false, RiskDisposition::open});
  cross_asset.snapshots.current.principal =
      AggregateRisk{1, as_notional(decimal("10")),
                    as_notional(decimal("10"))};
  cross_asset.snapshots.current.account_total =
      cross_asset.snapshots.current.principal;
  cross_asset.snapshots.current.global_total =
      cross_asset.snapshots.current.principal;
  auto mismatched_asset = cross_asset.service->evaluate_and_reserve(
      AmendIntent{88, order("10", "2", true, false, 1)},
      context_at(cross_asset.now));
  assert(!mismatched_asset);
  assert(mismatched_asset.error().code == RiskCode::amend_target_unknown);
  assert(mismatched_asset.error().asset == 1);
  assert(cross_asset.reservations.calls == 0);
  assert(cross_asset.reservations.last_deltas.empty());
  Fixture batch;
  batch.enable();
  auto batch_result = batch.service->evaluate_and_reserve(
      BatchPlaceIntent{{order("10", "1"), order("10", "1"),
                        order("10", "1")}},
      context_at(batch.now));
  assert(!batch_result);
  assert(batch_result.error().code == RiskCode::principal_open_order_limit);
  assert(batch_result.error().item_index == 2);
  assert(batch.reservations.calls == 0);  // No partial batch reservation.
}

void test_conflict_has_one_bounded_reevaluation() {
  Fixture recovered;
  recovered.enable();
  recovered.reservations.failures.push_back(ReservationError::state_conflict);
  auto result = recovered.service->evaluate_and_reserve(
      PlaceIntent{order()}, context_at(recovered.now));
  assert(result);
  assert(recovered.snapshots.calls == 2);
  assert(recovered.reservations.calls == 2);

  Fixture exhausted;
  exhausted.enable();
  exhausted.reservations.failures.push_back(ReservationError::state_conflict);
  exhausted.reservations.failures.push_back(ReservationError::state_conflict);
  result = exhausted.service->evaluate_and_reserve(
      PlaceIntent{order()}, context_at(exhausted.now));
  assert(!result && result.error().code == RiskCode::state_conflict);
  assert(exhausted.snapshots.calls == 2);
  assert(exhausted.reservations.calls == 2);
  assert(!exhausted.control.snapshot().engaged);
}

void test_reservation_error_mappings_and_kill_side_effects() {
  for (const ReservationFailureCase& expected : kReservationFailures) {
    assert_reservation_failure(expected, false);
    assert_reservation_failure(expected, true);
  }
}

void test_failures_engage_kill_before_signing_boundary() {
  Fixture fixture;
  fixture.enable();
  fixture.audit.fail = true;
  auto result = fixture.service->evaluate_and_reserve(
      PlaceIntent{order()}, context_at(fixture.now));
  assert(!result && result.error().code == RiskCode::audit_unavailable);
  const KillSwitchSnapshot kill_switch = fixture.control.snapshot();
  assert(kill_switch.engaged);
  assert(kill_switch.reason == KillReason::audit_unavailable);
  assert(fixture.reservations.calls == 1);
  assert(fixture.audit.calls == 2);
}


void test_kill_switch_transitions_are_atomic() {
  auto principal = central::PrincipalId::parse("operator");
  assert(principal);
  RuntimeRiskControl control;

  const KillSwitchSnapshot startup = control.snapshot();
  control.engage(KillReason::provider_unhealthy);
  const KillSwitchSnapshot still_startup = control.snapshot();
  assert(still_startup.engaged == startup.engaged);
  assert(still_startup.generation == startup.generation);
  assert(still_startup.reason == startup.reason);

  auto enabled =
      control.disengage(*principal, "enable risk", startup.generation);
  assert(enabled && !enabled->engaged);

  std::barrier start{3};
  std::expected<KillSwitchSnapshot, KillSwitchError> stale_disengage =
      std::unexpected(KillSwitchError::invalid_reason);
  std::thread engager{[&] {
    start.arrive_and_wait();
    control.engage(KillReason::provider_unhealthy);
  }};
  std::thread disengager{[&] {
    start.arrive_and_wait();
    stale_disengage = control.disengage(
        *principal, "stale concurrent enable", enabled->generation);
  }};
  start.arrive_and_wait();
  engager.join();
  disengager.join();

  assert(!stale_disengage);
  assert(stale_disengage.error() == KillSwitchError::generation_conflict);
  const KillSwitchSnapshot engaged = control.snapshot();
  assert(engaged.engaged);
  assert(engaged.generation == enabled->generation + 1);
  assert(engaged.reason == KillReason::provider_unhealthy);

  control.engage(KillReason::arithmetic_failure);
  const KillSwitchSnapshot still_engaged = control.snapshot();
  assert(still_engaged.engaged == engaged.engaged);
  assert(still_engaged.generation == engaged.generation);
  assert(still_engaged.reason == engaged.reason);

  constexpr int kTransitions = 1000;
  std::barrier observe_start{2};
  std::thread writer{[&] {
    observe_start.arrive_and_wait();
    auto current = engaged;
    for (int index = 0; index < kTransitions; ++index) {
      auto disabled =
          control.disengage(*principal, "atomic snapshot", current.generation);
      assert(disabled && !disabled->engaged);
      control.engage(KillReason::provider_unhealthy);
      current = control.snapshot();
      assert(current.engaged);
    }
  }};
  observe_start.arrive_and_wait();
  for (int index = 0; index < kTransitions * 4; ++index) {
    const KillSwitchSnapshot observed = control.snapshot();
    if (observed.engaged) {
      assert(observed.reason == KillReason::provider_unhealthy);
      assert(observed.generation % 2 == 1);
    } else {
      assert(observed.reason == KillReason::operator_request);
      assert(observed.generation % 2 == 0);
    }
  }
  writer.join();
}
}  // namespace

void test_two_principals_cannot_exceed_account_open_order_ceiling() {
  // Account ceiling is 3 open orders. Each principal fair-share is 2, so the
  // sum of principal quotas (4) exceeds the account hard ceiling.
  Fixture fixture;
  fixture.enable();
  fixture.snapshots.current.account_total =
      AggregateRisk{3, as_notional(decimal("0")), as_notional(decimal("0"))};
  fixture.snapshots.current.principal =
      AggregateRisk{0, as_notional(decimal("0")), as_notional(decimal("0"))};
  fixture.snapshots.current.global_total = fixture.snapshots.current.account_total;

  auto principal_b = central::PrincipalId::parse("strategy-b");
  auto request = RequestId::parse("request-b-1");
  auto client_order = ClientOrderId::parse("client-order-b-1");
  assert(principal_b && request && client_order);
  RiskContext other{std::string{kAccount}, PolicyNetwork::mainnet,
                    std::move(*principal_b), std::move(*request),
                    std::move(*client_order), fixture.now};

  auto denied = fixture.service->evaluate_and_reserve(PlaceIntent{order()},
                                                      other);
  assert(!denied);
  assert(denied.error().code == RiskCode::account_open_order_limit);
  assert(fixture.reservations.calls == 0);
}

int main() {
  test_fixed_precedence_and_exact_boundaries();
  test_stale_state_and_market_precedence();
  test_reduce_only_and_unknown_exposure();
  test_cancel_bypasses_kill_and_snapshots();
  test_amend_and_batch_are_atomic();
  test_conflict_has_one_bounded_reevaluation();
  test_reservation_error_mappings_and_kill_side_effects();
  test_failures_engage_kill_before_signing_boundary();
  test_kill_switch_transitions_are_atomic();
  test_two_principals_cannot_exceed_account_open_order_ceiling();
  return 0;
}
