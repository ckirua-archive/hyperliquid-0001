#include "reconciliation.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace hyperliquid;

constexpr std::string_view kAccount = "0xabc";
constexpr std::uint64_t kTransportGeneration = 7U;
constexpr std::uint64_t kSnapshotGeneration = 11U;
constexpr std::uint64_t kWatermark = 50U;
const auto kFetchedAt =
    std::chrono::steady_clock::time_point{std::chrono::seconds{100}};

central::PrincipalId principal(std::string_view value = "alice") {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed);
  return *parsed;
}

RequestId request_id(std::string_view value) {
  auto parsed = RequestId::parse(value);
  assert(parsed);
  return *parsed;
}

ClientOrderId client_order_id(std::string_view value) {
  auto parsed = ClientOrderId::parse(value);
  assert(parsed);
  return *parsed;
}

ExchangeOrderId exchange_order_id(std::string_view value) {
  auto parsed = ExchangeOrderId::parse(value);
  assert(parsed);
  return *parsed;
}

NetworkId network_id() {
  auto parsed = NetworkId::parse("testnet");
  assert(parsed);
  return *parsed;
}

Sha256Digest digest(std::byte byte) {
  Sha256Digest::Bytes bytes{};
  bytes.fill(byte);
  return Sha256Digest{bytes};
}

AccountBinding account_binding() {
  return AccountBinding{network_id(), digest(std::byte{0x2a})};
}

OutcomeQuantities quantities(std::optional<std::string_view> quantity,
                             std::optional<std::string_view> filled,
                             std::optional<std::string_view> remaining) {
  const auto parse = [](std::optional<std::string_view> value)
      -> std::optional<DecimalQuantity> {
    if (!value) return std::nullopt;
    auto parsed = parse_decimal_quantity(*value);
    assert(parsed);
    return *parsed;
  };
  return OutcomeQuantities{parse(quantity), parse(filled), parse(remaining)};
}

ReconciliationEvidence durable_evidence(
    EvidenceSource source = EvidenceSource::startup_order_history,
    std::byte marker = std::byte{0x11}) {
  return ReconciliationEvidence{source, 1000, digest(marker)};
}

PersistedOrderOutcome prior_indeterminate(std::string_view request,
                                          std::string_view client,
                                          std::string_view exchange,
                                          std::uint64_t sequence) {
  NormalizedOrderOutcome normalized{
      CanonicalOrderOutcome::indeterminate,
      OutcomeSource::reconciliation,
      OutcomeFailureCategory::reconciliation,
      OutcomeReason::reconciliation_unresolved,
      OutcomeCorrelation{principal(), std::string{request}, std::string{client},
                         std::string{exchange}, 91U},
      {},
      sequence,
      SubmissionPhase::awaiting_reply,
      false,
      true,
      false};
  return PersistedOrderOutcome{std::move(normalized), 4U, "{}"};
}

RecoveryRecord recovery_record(
    std::string_view request = "request-1",
    std::string_view client = "client-1",
    std::optional<PersistedOrderOutcome> prior = std::nullopt,
    DurableRequestStatus status = DurableRequestStatus::uncertain) {
  const auto owner = principal();
  return RecoveryRecord{RequestKey{owner, request_id(request)},
                        ClientOrderKey{owner, client_order_id(client)},
                        status,
                        Operation::place_order,
                        digest(std::byte{0x01}),
                        central::FenceToken{3U, 2U},
                        digest(std::byte{0x02}),
                        1U,
                        900,
                        std::nullopt,
                        0U,
                        std::move(prior)};
}

OpenOrderRecord open_order(std::string_view client = "client-1",
                           std::string_view exchange = "exchange-1",
                           OrderStatus status = OrderStatus::open,
                           std::uint64_t sequence = 40U) {
  return OpenOrderRecord{std::string{kAccount}, std::string{client}, status,
                         std::string{exchange}, 1.0L, 0.0L, 1.0L,
                         sequence};
}

OrderEvidence order_evidence(
    CanonicalOrderOutcome outcome,
    std::string_view client = "client-1",
    std::optional<std::string_view> exchange = "exchange-1",
    std::uint64_t sequence = 40U,
    OutcomeQuantities observed_quantities = {}, bool authoritative = true,
    std::byte marker = std::byte{0x11}) {
  std::optional<ExchangeOrderId> typed_exchange;
  if (exchange) typed_exchange = exchange_order_id(*exchange);
  return OrderEvidence{std::string{kAccount},
                       client_order_id(client),
                       std::move(typed_exchange),
                       outcome,
                       std::move(observed_quantities),
                       sequence,
                       authoritative,
                       durable_evidence(EvidenceSource::startup_order_history,
                                        marker)};
}

OpenOrderQuantityFact open_order_quantity_fact(
    std::string_view client, std::string_view exchange,
    OutcomeQuantities exact_quantities) {
  return OpenOrderQuantityFact{client_order_id(client),
                               exchange_order_id(exchange),
                               std::move(exact_quantities)};
}

AccountStateSnapshot account_state(
    const std::vector<OpenOrderRecord>& open_orders,
    std::uint64_t watermark = kWatermark) {
  AccountStateSnapshot result;
  result.account = kAccount;
  result.snapshot_generation = kSnapshotGeneration;
  result.exchange_watermark = watermark;
  result.fetched_at = kFetchedAt;
  result.coverage = AccountSnapshotCoverage{true, true, true, true, true, true};
  for (const OpenOrderRecord& order : open_orders) {
    result.open_orders.push_back(AccountOpenOrderState{
        ClientOrderKey{principal(), client_order_id(order.client_order_id)},
        exchange_order_id(order.exchange_order_id), 1});
  }
  return result;
}

IndeterminateSubmissionReservation unknown_reservation(
    std::string_view reservation, std::string_view client,
    risk::NotionalUnits notional,
    std::string_view owner = "alice") {
  auto parsed_reservation = RiskReservationId::parse(reservation);
  assert(parsed_reservation);
  const auto maximum = risk::SignedDecimal18::from_sign_and_magnitude(
      risk::DecimalSign::positive, risk::Decimal18{1U});
  assert(maximum);
  return IndeterminateSubmissionReservation{
      *parsed_reservation,
      ClientOrderKey{principal(owner), client_order_id(client)},
      1,
      *maximum,
      std::move(notional),
      false};
}

void add_unknown_reservations(
    AccountStateSnapshot& state,
    std::vector<IndeterminateSubmissionReservation> reservations) {
  risk::NotionalUnits total{};
  for (const auto& reservation : reservations) {
    total += reservation.reserved_reference_notional;
  }
  state.exposure = {AccountAssetExposure{1, 0U, 0U, total, total}};
  state.margin.total_reference_exposure = total;
  state.indeterminate_submissions = std::move(reservations);
}

SnapshotBundle bundle(
    std::vector<OpenOrderRecord> open_orders,
    std::vector<OrderEvidence> evidence,
    SnapshotQueryCoverage open_coverage = {32U, 1U, true},
    SnapshotQueryCoverage evidence_coverage = {32U, 1U, true},
    std::uint64_t transport_generation = kTransportGeneration,
    std::optional<std::uint64_t> watermark = kWatermark) {
  AccountStateSnapshot state = account_state(open_orders, watermark.value_or(0U));
  return SnapshotBundle{std::string{kAccount},
                        account_binding(),
                        transport_generation,
                        watermark,
                        kFetchedAt,
                        std::move(open_orders),
                        std::move(evidence),
                        std::move(state),
                        open_coverage,
                        evidence_coverage,
                        durable_evidence(EvidenceSource::startup_open_orders,
                                         std::byte{0x22})};
}

ReconciliationBinding binding(
    std::uint64_t transport_generation = kTransportGeneration) {
  return ReconciliationBinding{std::string{kAccount}, account_binding(),
                               transport_generation, kSnapshotGeneration};
}

void test_startup_resolves_complete_exact_open_evidence() {
  auto snapshot = bundle({open_order()},
                         {order_evidence(CanonicalOrderOutcome::open)});
  const std::array recovery{recovery_record()};

  const auto prepared =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(prepared);
  assert(prepared->snapshot_generation == kSnapshotGeneration);
  assert(prepared->reconciliation_complete);
  assert(prepared->recovered_requests.size() == 1U);
  const auto& result = prepared->recovered_requests.front();
  assert(result.definitive);
  assert(result.outcome.outcome == CanonicalOrderOutcome::open);
  assert(result.outcome.source == OutcomeSource::reconciliation);
  assert(result.outcome.failure_category == OutcomeFailureCategory::none);
  assert(result.outcome.reason == OutcomeReason::resting);
  assert(result.outcome.correlation.client_order_id == "client-1");
  assert(result.outcome.correlation.exchange_order_id == "exchange-1");
  assert(result.outcome.exchange_sequence == 40U);
  assert(result.durable_evidence.has_value());
}

void test_unknown_reservation_blocks_empty_startup_recovery() {
  auto snapshot = bundle({}, {});
  add_unknown_reservations(
      snapshot.account_state,
      {unknown_reservation("reservation-1", "client-unknown", 6U)});
  const auto original_state = snapshot.account_state;
  const std::array<RecoveryRecord, 0U> recovery{};

  const auto prepared =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(prepared);
  assert(!prepared->reconciliation_complete);
  assert(prepared->recovered_requests.empty());
  assert(prepared->account_state.indeterminate_submissions ==
         original_state.indeterminate_submissions);
  assert(prepared->account_state.exposure.front()
             .unknown_submission_reference_notional == 6U);
  assert(snapshot.account_state == original_state);
}

void test_only_exact_definitive_reservations_are_resolved() {
  auto snapshot = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-1",
                          "exchange-1", 45U,
                          quantities("1", "1", "0"))});
  add_unknown_reservations(
      snapshot.account_state,
      {unknown_reservation("reservation-1", "client-1", 6U),
       unknown_reservation("reservation-2", "client-2", 4U),
       unknown_reservation("reservation-3", "client-1", 2U, "bob")});
  const auto original_state = snapshot.account_state;
  const std::array recovery{recovery_record("request-1", "client-1"),
                            recovery_record("request-2", "client-2")};

  const auto prepared =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(prepared);
  assert(!prepared->reconciliation_complete);
  assert(prepared->recovered_requests.size() == 2U);
  assert(prepared->recovered_requests[0].definitive);
  assert(!prepared->recovered_requests[1].definitive);
  assert(prepared->account_state.indeterminate_submissions.size() == 2U);
  assert(prepared->account_state.indeterminate_submissions[0].reservation_id ==
         original_state.indeterminate_submissions[1].reservation_id);
  assert(prepared->account_state.indeterminate_submissions[1].reservation_id ==
         original_state.indeterminate_submissions[2].reservation_id);
  assert(prepared->account_state.exposure.front()
             .unknown_submission_reference_notional == 6U);
  assert(prepared->account_state.exposure.front().total_reference_notional ==
         6U);
  assert(prepared->account_state.margin.total_reference_exposure == 6U);
  assert(snapshot.account_state == original_state);
}

void test_authoritative_partial_fill_carries_exact_snapshot_quantities() {
  auto partial = open_order("client-1", "exchange-1",
                            OrderStatus::partially_filled, 41U);
  partial.quantity = 10.125L;
  partial.filled_quantity = 3.5L;
  partial.remaining_quantity = 6.625L;
  auto snapshot = bundle({partial}, {});
  snapshot.open_order_quantity_facts = {
      open_order_quantity_fact("client-1", "exchange-1",
                               quantities("10.125", "3.5", "6.625"))};
  const std::array recovery{recovery_record()};

  const auto prepared =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(prepared);
  assert(prepared->reconciliation_complete);
  const auto& result = prepared->recovered_requests.front();
  const auto exact = quantities("10.125", "3.5", "6.625");
  assert(result.definitive);
  assert(result.observation.authoritative);
  assert(result.observation.outcome ==
         CanonicalOrderOutcome::partially_filled);
  assert(result.observation.quantities == exact);
  assert(result.outcome.outcome ==
         CanonicalOrderOutcome::partially_filled);
  assert(result.outcome.quantities == exact);
  assert(result.outcome.reason == OutcomeReason::partial_fill);

  snapshot.open_orders_coverage.complete = false;
  const auto guarded =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(guarded);
  assert(!guarded->reconciliation_complete);
  assert(!guarded->recovered_requests.front().definitive);
  assert(guarded->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);

  snapshot.open_orders_coverage.complete = true;
  snapshot.open_order_quantity_facts.clear();
  const auto no_exact_evidence =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(no_exact_evidence);
  assert(!no_exact_evidence->reconciliation_complete);
  assert(!no_exact_evidence->recovered_requests.front().definitive);
  assert(no_exact_evidence->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
}

void test_complete_terminal_and_rejection_evidence_resolve() {
  auto filled_snapshot = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-1",
                          "exchange-1", 45U,
                          quantities("1", "1", "0"))});
  const std::array recovery{recovery_record()};
  const auto filled =
      prepare_initial_reconciliation(filled_snapshot, recovery, binding());
  assert(filled);
  assert(filled->reconciliation_complete);
  assert(filled->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::filled);

  auto rejected_snapshot = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::rejected, "client-1",
                          std::nullopt, 46U)});
  const auto rejected =
      prepare_initial_reconciliation(rejected_snapshot, recovery, binding());
  assert(rejected);
  assert(rejected->reconciliation_complete);
  assert(rejected->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::rejected);
  assert(rejected->recovered_requests.front().outcome.failure_category ==
         OutcomeFailureCategory::exchange_rejection);
}

void test_missing_or_incomplete_evidence_stays_indeterminate() {
  const std::array recovery{recovery_record()};
  auto missing = bundle({}, {});
  const auto missing_result =
      prepare_initial_reconciliation(missing, recovery, binding());
  assert(missing_result);
  assert(!missing_result->reconciliation_complete);
  assert(!missing_result->recovered_requests.front().definitive);
  assert(missing_result->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(missing_result->recovered_requests.front()
             .outcome.reconciliation_required);

  auto incomplete = bundle(
      {open_order()}, {order_evidence(CanonicalOrderOutcome::open)},
      SnapshotQueryCoverage{32U, 1U, false},
      SnapshotQueryCoverage{32U, 1U, true});
  const auto incomplete_result =
      prepare_initial_reconciliation(incomplete, recovery, binding());
  assert(incomplete_result);
  assert(!incomplete_result->reconciliation_complete);
  assert(incomplete_result->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
}

void test_exact_client_and_exchange_identifiers_are_required() {
  const std::array recovery{recovery_record()};
  auto unrelated = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-other",
                          "exchange-other", 45U,
                          quantities("1", "1", "0"))});
  const auto unrelated_result =
      prepare_initial_reconciliation(unrelated, recovery, binding());
  assert(unrelated_result);
  assert(unrelated_result->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);

  auto prior = prior_indeterminate("request-1", "client-1", "exchange-1", 30U);
  const std::array exchange_bound{
      recovery_record("request-1", "client-1", std::move(prior))};
  auto wrong_exchange = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-1",
                          "exchange-2", 45U,
                          quantities("1", "1", "0"))});
  const auto conflict = prepare_initial_reconciliation(
      wrong_exchange, exchange_bound, binding());
  assert(!conflict);
  assert(conflict.error().code ==
         ReconciliationErrorCode::contradictory_evidence);
}

void test_contradictory_open_and_terminal_evidence_is_fatal() {
  auto snapshot = bundle(
      {open_order()},
      {order_evidence(CanonicalOrderOutcome::filled, "client-1",
                      "exchange-1", 45U, quantities("1", "1", "0"))});
  const std::array recovery{recovery_record()};
  const auto result =
      prepare_initial_reconciliation(snapshot, recovery, binding());
  assert(!result);
  assert(result.error().code ==
         ReconciliationErrorCode::contradictory_evidence);
}

void test_sequence_and_watermark_are_monotonic() {
  auto prior = prior_indeterminate("request-1", "client-1", "exchange-1", 51U);
  const std::array recovery{
      recovery_record("request-1", "client-1", std::move(prior))};
  auto stale = bundle({}, {});
  const auto stale_result =
      prepare_initial_reconciliation(stale, recovery, binding());
  assert(!stale_result);
  assert(stale_result.error().code == ReconciliationErrorCode::invalid_sequence);

  auto recent =
      prior_indeterminate("request-2", "client-2", "exchange-2", 40U);
  const std::array lower_sequence_recovery{
      recovery_record("request-2", "client-2", std::move(recent))};
  auto lower_sequence = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-2",
                          "exchange-2", 39U,
                          quantities("1", "1", "0"))});
  const auto lower_sequence_result = prepare_initial_reconciliation(
      lower_sequence, lower_sequence_recovery, binding());
  assert(lower_sequence_result);
  assert(!lower_sequence_result->reconciliation_complete);
  assert(lower_sequence_result->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(lower_sequence_result->recovered_requests.front().outcome.reason ==
         OutcomeReason::stale_sequence);

  auto future = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::filled, "client-1",
                          "exchange-1", 51U,
                          quantities("1", "1", "0"))});
  const std::array no_prior{recovery_record()};
  const auto future_result =
      prepare_initial_reconciliation(future, no_prior, binding());
  assert(!future_result);
  assert(future_result.error().code ==
         ReconciliationErrorCode::invalid_sequence);
}

void test_pagination_is_bounded_and_never_implies_absence() {
  const std::array recovery{recovery_record()};
  auto excessive = bundle(
      {}, {},
      SnapshotQueryCoverage{reconciliation_max_page_limit + 1U, 1U, true},
      SnapshotQueryCoverage{32U, 1U, true});
  const auto excessive_result =
      prepare_initial_reconciliation(excessive, recovery, binding());
  assert(!excessive_result);
  assert(excessive_result.error().code ==
         ReconciliationErrorCode::pagination_limit_exceeded);

  auto incomplete = bundle({}, {}, SnapshotQueryCoverage{1U, 1U, false},
                           SnapshotQueryCoverage{1U, 1U, false});
  const auto incomplete_result =
      prepare_initial_reconciliation(incomplete, recovery, binding());
  assert(incomplete_result);
  assert(incomplete_result->recovered_requests.front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
}

void test_stale_generations_are_rejected_for_startup_and_reconnect() {
  auto snapshot = bundle({}, {}, {32U, 1U, true}, {32U, 1U, true}, 6U);
  const std::array recovery{recovery_record()};
  const auto startup =
      prepare_initial_reconciliation(snapshot, recovery, binding(7U));
  assert(!startup);
  assert(startup.error().code ==
         ReconciliationErrorCode::stale_transport_generation);

  auto stale_snapshot = bundle({}, {});
  stale_snapshot.account_state.snapshot_generation =
      kSnapshotGeneration - 1U;
  const auto stale_snapshot_result = prepare_initial_reconciliation(
      stale_snapshot, recovery, binding());
  assert(!stale_snapshot_result);
  assert(stale_snapshot_result.error().code ==
         ReconciliationErrorCode::invalid_snapshot_generation);

  auto wrong_account = bundle({}, {});
  wrong_account.account = "0xdef";
  const auto account_result = prepare_initial_reconciliation(
      wrong_account, recovery, binding());
  assert(!account_result);
  assert(account_result.error().code ==
         ReconciliationErrorCode::account_mismatch);

  const std::array reconnect{
      ReconnectUncertainRequest{99U, recovery_record()}};
  const auto decisions =
      prepare_reconnect_reconciliation(snapshot, reconnect, binding(7U));
  assert(!decisions);
  assert(decisions.error().code ==
         ReconciliationErrorCode::stale_transport_generation);
}

void test_reconnect_records_complete_outcome_and_holds_incomplete_no_replay() {
  const std::array reconnect{
      ReconnectUncertainRequest{99U, recovery_record()}};
  auto complete = bundle(
      {}, {order_evidence(CanonicalOrderOutcome::canceled, "client-1",
                          "exchange-1", 48U)});
  const auto complete_result =
      prepare_reconnect_reconciliation(complete, reconnect, binding());
  assert(complete_result);
  assert(complete_result->size() == 1U);
  assert(complete_result->front().transport_request_id == 99U);
  assert(complete_result->front().disposition ==
         ReconnectDisposition::record_definitive_outcome);
  assert(complete_result->front().outcome.outcome ==
         CanonicalOrderOutcome::canceled);
  assert(complete_result->front().outcome.correlation.transport_id == 99U);

  auto incomplete = bundle({}, {});
  const auto held =
      prepare_reconnect_reconciliation(incomplete, reconnect, binding());
  assert(held);
  assert(held->front().disposition ==
         ReconnectDisposition::hold_uncertain_no_replay);
  assert(held->front().outcome.outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(held->front().outcome.reconciliation_required);
}

void test_reconnect_partial_fill_converges_with_exact_quantities() {
  auto partial = open_order("client-1", "exchange-1",
                            OrderStatus::partially_filled, 42U);
  partial.quantity = 12.75L;
  partial.filled_quantity = 2.25L;
  partial.remaining_quantity = 10.5L;
  auto snapshot = bundle({partial}, {});
  snapshot.open_order_quantity_facts = {
      open_order_quantity_fact("client-1", "exchange-1",
                               quantities("12.75", "2.25", "10.5"))};
  const std::array reconnect{
      ReconnectUncertainRequest{99U, recovery_record()}};

  const auto decisions =
      prepare_reconnect_reconciliation(snapshot, reconnect, binding());
  assert(decisions);
  assert(decisions->front().disposition ==
         ReconnectDisposition::record_definitive_outcome);
  assert(decisions->front().outcome.outcome ==
         CanonicalOrderOutcome::partially_filled);
  assert(decisions->front().outcome.quantities ==
         quantities("12.75", "2.25", "10.5"));
  assert(decisions->front().observation.quantities ==
         quantities("12.75", "2.25", "10.5"));
}

}  // namespace

int main() {
  test_startup_resolves_complete_exact_open_evidence();
  test_unknown_reservation_blocks_empty_startup_recovery();
  test_only_exact_definitive_reservations_are_resolved();
  test_authoritative_partial_fill_carries_exact_snapshot_quantities();
  test_complete_terminal_and_rejection_evidence_resolve();
  test_missing_or_incomplete_evidence_stays_indeterminate();
  test_exact_client_and_exchange_identifiers_are_required();
  test_contradictory_open_and_terminal_evidence_is_fatal();
  test_sequence_and_watermark_are_monotonic();
  test_pagination_is_bounded_and_never_implies_absence();
  test_stale_generations_are_rejected_for_startup_and_reconnect();
  test_reconnect_records_complete_outcome_and_holds_incomplete_no_replay();
  test_reconnect_partial_fill_converges_with_exact_quantities();
  return 0;
}
