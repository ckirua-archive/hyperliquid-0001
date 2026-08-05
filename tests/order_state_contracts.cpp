#include "order_state.hpp"

#include <array>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using hyperliquid::CanonicalOrderOutcome;
using hyperliquid::CommittedOrderProjection;
using hyperliquid::DecimalQuantity;
using hyperliquid::NormalizedOrderOutcome;
using hyperliquid::OutcomeCorrelation;
using hyperliquid::OutcomeFailureCategory;
using hyperliquid::OutcomeQuantities;
using hyperliquid::OutcomeReason;
using hyperliquid::OutcomeSource;
using hyperliquid::PersistedOrderOutcome;
using hyperliquid::ProjectionApplyResult;
using hyperliquid::ProjectionConflictKind;
using hyperliquid::SubmissionPhase;

central::PrincipalId principal(std::string_view value = "desk/alice") {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

std::optional<DecimalQuantity> quantity(std::string_view value) {
  auto parsed = hyperliquid::parse_decimal_quantity(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

struct Failure {
  OutcomeFailureCategory category;
  OutcomeReason reason;
  bool reconciliation_required;
};

Failure failure_for(CanonicalOrderOutcome outcome) {
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
      return {OutcomeFailureCategory::none, OutcomeReason::acknowledged, true};
    case CanonicalOrderOutcome::open:
      return {OutcomeFailureCategory::none, OutcomeReason::resting, false};
    case CanonicalOrderOutcome::partially_filled:
      return {OutcomeFailureCategory::none, OutcomeReason::partial_fill, false};
    case CanonicalOrderOutcome::filled:
      return {OutcomeFailureCategory::none, OutcomeReason::full_fill, false};
    case CanonicalOrderOutcome::canceled:
      return {OutcomeFailureCategory::none,
              OutcomeReason::canceled_by_exchange, false};
    case CanonicalOrderOutcome::rejected:
      return {OutcomeFailureCategory::exchange_rejection,
              OutcomeReason::exchange_rejected, false};
    case CanonicalOrderOutcome::indeterminate:
      return {OutcomeFailureCategory::timeout, OutcomeReason::response_timeout,
              true};
  }
  assert(false);
  return {};
}

OutcomeQuantities quantities_for(CanonicalOrderOutcome outcome,
                                 std::string_view filled = {}) {
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
    case CanonicalOrderOutcome::indeterminate:
    case CanonicalOrderOutcome::rejected:
      return {quantity("10"), std::nullopt, std::nullopt};
    case CanonicalOrderOutcome::open:
      return {quantity("10"), quantity("0"), quantity("10")};
    case CanonicalOrderOutcome::partially_filled: {
      const std::string_view exact_filled = filled.empty() ? "2" : filled;
      const std::string_view remaining = exact_filled == "3" ? "7" : "8";
      return {quantity("10"), quantity(exact_filled), quantity(remaining)};
    }
    case CanonicalOrderOutcome::filled:
      return {quantity("10"), quantity("10"), quantity("0")};
    case CanonicalOrderOutcome::canceled:
      return {quantity("10"), quantity(filled.empty() ? "0" : filled),
              quantity(filled == "2" ? "8" : "10")};
  }
  assert(false);
  return {};
}

PersistedOrderOutcome outcome(
    CanonicalOrderOutcome status, std::uint64_t durable_sequence,
    std::string_view principal_id = "desk/alice",
    std::string_view client_order_id = "client-1",
    OutcomeSource source = OutcomeSource::exchange_response,
    std::optional<std::string> exchange_order_id = std::string{"exchange-1"},
    OutcomeQuantities quantities = {}) {
  const Failure failure = failure_for(status);
  if (!quantities.quantity.has_value() && !quantities.filled.has_value() &&
      !quantities.remaining.has_value()) {
    quantities = quantities_for(status);
  }
  return PersistedOrderOutcome{
      NormalizedOrderOutcome{
          status,
          source,
          failure.category,
          failure.reason,
          OutcomeCorrelation{principal(principal_id), "request-1",
                             std::string{client_order_id},
                             std::move(exchange_order_id), 91U},
          std::move(quantities),
          42U,
          SubmissionPhase::awaiting_reply,
          false,
          failure.reconciliation_required,
          false},
      durable_sequence,
      "{\"committed\":true}"};
}

template <class Projection, class Input>
concept CanApply = requires(Projection& projection, const Input& input) {
  projection.apply(input);
};

static_assert(CanApply<CommittedOrderProjection, PersistedOrderOutcome>);
static_assert(!CanApply<CommittedOrderProjection, hyperliquid::OrderEvent>);

constexpr std::array kStatuses{
    CanonicalOrderOutcome::accepted,
    CanonicalOrderOutcome::open,
    CanonicalOrderOutcome::partially_filled,
    CanonicalOrderOutcome::filled,
    CanonicalOrderOutcome::canceled,
    CanonicalOrderOutcome::rejected,
    CanonicalOrderOutcome::indeterminate,
};

bool legal_transition(CanonicalOrderOutcome from,
                      CanonicalOrderOutcome to) {
  using Status = CanonicalOrderOutcome;
  switch (from) {
    case Status::accepted:
      return to == Status::open || to == Status::partially_filled ||
             to == Status::filled || to == Status::canceled ||
             to == Status::rejected;
    case Status::indeterminate:
      return to == Status::accepted || to == Status::open ||
             to == Status::partially_filled || to == Status::filled ||
             to == Status::canceled || to == Status::rejected;
    case Status::open:
      return to == Status::partially_filled || to == Status::filled ||
             to == Status::canceled;
    case Status::partially_filled:
      return to == Status::partially_filled || to == Status::filled ||
             to == Status::canceled;
    case Status::filled:
    case Status::canceled:
    case Status::rejected:
      return from == to;
  }
  return false;
}

PersistedOrderOutcome transition_target(const PersistedOrderOutcome& first,
                                        CanonicalOrderOutcome to) {
  if ((first.normalized.outcome == CanonicalOrderOutcome::filled ||
       first.normalized.outcome == CanonicalOrderOutcome::canceled ||
       first.normalized.outcome == CanonicalOrderOutcome::rejected) &&
      first.normalized.outcome == to) {
    auto replay = first;
    replay.durable_sequence = 2U;
    return replay;
  }

  const std::string_view filled =
      first.normalized.outcome == CanonicalOrderOutcome::partially_filled
          ? (to == CanonicalOrderOutcome::partially_filled ? "3" : "2")
          : std::string_view{};
  auto next = outcome(to, 2U, "desk/alice", "client-1",
                      OutcomeSource::reconciliation, std::string{"exchange-1"},
                      quantities_for(to, filled));
  next.normalized.correlation.request_id = "request-2";
  return next;
}

void test_every_initial_and_legal_or_illegal_transition() {
  for (const CanonicalOrderOutcome initial_status : kStatuses) {
    CommittedOrderProjection initial_projection;
    const auto first = outcome(initial_status, 1U);
    assert(initial_projection.apply(first) == ProjectionApplyResult::applied);
    const auto record =
        initial_projection.get(principal(), "client-1");
    assert(record.has_value());
    assert(record->normalized.outcome == initial_status);

    for (const CanonicalOrderOutcome next_status : kStatuses) {
      CommittedOrderProjection projection;
      assert(projection.apply(first) == ProjectionApplyResult::applied);
      const auto before = projection.get(principal(), "client-1");
      const auto next = transition_target(first, next_status);
      const auto result = projection.apply(next);
      if (legal_transition(initial_status, next_status)) {
        assert(result == ProjectionApplyResult::applied);
        assert(!projection.quarantined());
        const auto after = projection.get(principal(), "client-1");
        assert(after.has_value());
        assert(after->normalized == next.normalized);
        assert(after->durable_sequence == 2U);
        assert(after->revision == 2U);
      } else {
        assert(result == ProjectionApplyResult::quarantined);
        assert(projection.quarantined());
        assert(projection.get(principal(), "client-1") == before);
        assert(projection.last_durable_sequence() == 1U);
        assert(projection.conflict()->kind ==
               ProjectionConflictKind::illegal_transition);
      }
    }
  }
}

void test_durable_sequence_idempotence_staleness_and_divergence() {
  const auto committed = outcome(CanonicalOrderOutcome::accepted, 10U);

  CommittedOrderProjection idempotent;
  assert(idempotent.apply(committed) == ProjectionApplyResult::applied);
  assert(idempotent.apply(committed) == ProjectionApplyResult::duplicate);
  auto same_normalized = committed;
  same_normalized.response_json = "different replay bytes ignored by projection";
  assert(idempotent.apply(same_normalized) ==
         ProjectionApplyResult::duplicate);
  assert(idempotent.get(principal(), "client-1")->revision == 1U);

  auto stale = outcome(CanonicalOrderOutcome::open, 9U, "desk/bob", "other");
  assert(idempotent.apply(stale) == ProjectionApplyResult::stale);
  assert(idempotent.size() == 1U);
  assert(!idempotent.quarantined());
  assert(idempotent.last_durable_sequence() == 10U);

  CommittedOrderProjection divergent;
  assert(divergent.apply(committed) == ProjectionApplyResult::applied);
  auto different = committed;
  different.normalized.source = OutcomeSource::reconciliation;
  assert(divergent.apply(different) == ProjectionApplyResult::quarantined);
  assert(divergent.conflict()->kind ==
         ProjectionConflictKind::divergent_durable_sequence);
  assert(divergent.conflict()->durable_sequence == 10U);
  assert(divergent.conflict()->existing == committed.normalized);
  assert(divergent.get(principal(), "client-1")->normalized ==
         committed.normalized);

  CommittedOrderProjection reused_sequence;
  assert(reused_sequence.apply(committed) == ProjectionApplyResult::applied);
  const auto other_key =
      outcome(CanonicalOrderOutcome::open, 10U, "desk/bob", "client-2");
  assert(reused_sequence.apply(other_key) ==
         ProjectionApplyResult::quarantined);
  assert(reused_sequence.size() == 1U);
}

void test_account_wide_sequence_orders_multiple_principals() {
  CommittedOrderProjection projection;
  assert(projection.apply(outcome(CanonicalOrderOutcome::open, 21U,
                                  "desk/alice", "alice-order")) ==
         ProjectionApplyResult::applied);
  assert(projection.apply(outcome(CanonicalOrderOutcome::filled, 22U,
                                  "desk/bob", "bob-order")) ==
         ProjectionApplyResult::applied);
  assert(projection.size() == 2U);
  assert(projection.last_durable_sequence() == 22U);
  const auto snapshot = projection.snapshot();
  assert(snapshot.size() == 2U);
  assert(snapshot[0].normalized.correlation.principal_id.value() ==
         "desk/alice");
  assert(snapshot[1].normalized.correlation.principal_id.value() ==
         "desk/bob");
}

void test_exact_immediate_partial_and_full_fill() {
  CommittedOrderProjection partial_projection;
  const auto partial = outcome(
      CanonicalOrderOutcome::partially_filled, 1U, "desk/alice", "partial",
      OutcomeSource::exchange_response, std::string{"000000000123"},
      OutcomeQuantities{quantity("12345678901234567890.123456789"),
                        quantity("0.000000001"),
                        quantity("12345678901234567890.123456788")});
  assert(partial_projection.apply(partial) == ProjectionApplyResult::applied);
  const auto partial_record = partial_projection.get(principal(), "partial");
  assert(partial_record->normalized == partial.normalized);
  assert(partial_record->normalized.quantities.filled->value == "0.000000001");
  assert(*partial_record->normalized.correlation.exchange_order_id ==
         "000000000123");

  CommittedOrderProjection filled_projection;
  const auto filled = outcome(
      CanonicalOrderOutcome::filled, 1U, "desk/alice", "filled",
      OutcomeSource::exchange_response, std::string{"exchange-full"},
      OutcomeQuantities{quantity("999999999999.000000001"),
                        quantity("999999999999.000000001"), quantity("0")});
  assert(filled_projection.apply(filled) == ProjectionApplyResult::applied);
  const auto filled_record = filled_projection.get(principal(), "filled");
  assert(filled_record->normalized == filled.normalized);
  assert(filled_record->normalized.quantities.remaining.has_value());
  assert(filled_record->normalized.quantities.remaining->value == "0");
}

void test_reconciliation_corrects_accepted_and_indeterminate_exactly() {
  CommittedOrderProjection accepted_projection;
  auto accepted = outcome(CanonicalOrderOutcome::accepted, 100U,
                          "desk/alice", "accepted", OutcomeSource::exchange_response,
                          std::nullopt,
                          OutcomeQuantities{quantity("7.25"), std::nullopt,
                                            std::nullopt});
  assert(accepted_projection.apply(accepted) == ProjectionApplyResult::applied);
  assert(accepted_projection.get(principal(), "accepted")
             ->normalized.outcome == CanonicalOrderOutcome::accepted);
  assert(!accepted_projection.get(principal(), "accepted")
              ->normalized.correlation.exchange_order_id.has_value());

  auto immediate_fill = outcome(
      CanonicalOrderOutcome::filled, 101U, "desk/alice", "accepted",
      OutcomeSource::reconciliation, std::string{"exchange-accepted"},
      OutcomeQuantities{quantity("7.25"), quantity("7.25"), quantity("0")});
  immediate_fill.normalized.correlation.request_id = "request-recovery";
  assert(accepted_projection.apply(immediate_fill) ==
         ProjectionApplyResult::applied);
  assert(accepted_projection.get(principal(), "accepted")->normalized ==
         immediate_fill.normalized);

  CommittedOrderProjection uncertain_projection;
  auto uncertain = outcome(CanonicalOrderOutcome::indeterminate, 200U,
                           "desk/alice", "uncertain",
                           OutcomeSource::timeout, std::nullopt,
                           OutcomeQuantities{quantity("3.125"), std::nullopt,
                                             std::nullopt});
  assert(uncertain_projection.apply(uncertain) == ProjectionApplyResult::applied);
  assert(uncertain_projection.get(principal(), "uncertain")
             ->normalized.outcome == CanonicalOrderOutcome::indeterminate);

  auto recovered_partial = outcome(
      CanonicalOrderOutcome::partially_filled, 201U, "desk/alice", "uncertain",
      OutcomeSource::reconciliation, std::string{"exchange-recovered"},
      OutcomeQuantities{quantity("3.125"), quantity("1.005"),
                        quantity("2.12")});
  recovered_partial.normalized.correlation.request_id = "request-recovery";
  assert(uncertain_projection.apply(recovered_partial) ==
         ProjectionApplyResult::applied);
  const auto recovered = uncertain_projection.get(principal(), "uncertain");
  assert(recovered->normalized == recovered_partial.normalized);
  assert(recovered->durable_sequence == 201U);
  assert(recovered->revision == 2U);
}

void test_identity_conflicts_and_quantity_regressions_quarantine() {
  CommittedOrderProjection identifier_projection;
  const auto open = outcome(CanonicalOrderOutcome::open, 1U);
  assert(identifier_projection.apply(open) == ProjectionApplyResult::applied);
  auto conflicting_id = transition_target(open,
                                          CanonicalOrderOutcome::filled);
  conflicting_id.normalized.correlation.exchange_order_id = "other-exchange";
  assert(identifier_projection.apply(conflicting_id) ==
         ProjectionApplyResult::quarantined);
  assert(identifier_projection.conflict()->kind ==
         ProjectionConflictKind::identifier_conflict);
  assert(identifier_projection.get(principal(), "client-1")->normalized ==
         open.normalized);

  CommittedOrderProjection quantity_projection;
  const auto partial = outcome(CanonicalOrderOutcome::partially_filled, 1U);
  assert(quantity_projection.apply(partial) == ProjectionApplyResult::applied);
  auto regressed = outcome(
      CanonicalOrderOutcome::partially_filled, 2U, "desk/alice", "client-1",
      OutcomeSource::reconciliation, std::string{"exchange-1"},
      OutcomeQuantities{quantity("10"), quantity("1"), quantity("9")});
  assert(quantity_projection.apply(regressed) ==
         ProjectionApplyResult::quarantined);
  assert(quantity_projection.conflict()->kind ==
         ProjectionConflictKind::quantity_regression);
  assert(quantity_projection.get(principal(), "client-1")->normalized ==
         partial.normalized);
}

void test_invalid_persisted_input_fails_closed() {
  auto assert_invalid = [](PersistedOrderOutcome invalid) {
    CommittedOrderProjection projection;
    assert(projection.apply(invalid) == ProjectionApplyResult::invalid);
    assert(projection.quarantined());
    assert(projection.size() == 0U);
    assert(projection.conflict()->kind ==
           ProjectionConflictKind::invalid_persisted_outcome);
  };

  auto zero_sequence = outcome(CanonicalOrderOutcome::open, 1U);
  zero_sequence.durable_sequence = 0U;
  assert_invalid(std::move(zero_sequence));

  auto no_commit_response = outcome(CanonicalOrderOutcome::open, 1U);
  no_commit_response.response_json.clear();
  assert_invalid(std::move(no_commit_response));

  auto noncanonical_quantity = outcome(CanonicalOrderOutcome::open, 1U);
  noncanonical_quantity.normalized.quantities.quantity = DecimalQuantity{"01"};
  assert_invalid(std::move(noncanonical_quantity));

  auto false_indeterminate = outcome(CanonicalOrderOutcome::indeterminate, 1U);
  false_indeterminate.normalized.reconciliation_required = false;
  assert_invalid(std::move(false_indeterminate));
}

}  // namespace

int main() {
  test_every_initial_and_legal_or_illegal_transition();
  test_durable_sequence_idempotence_staleness_and_divergence();
  test_account_wide_sequence_orders_multiple_principals();
  test_exact_immediate_partial_and_full_fill();
  test_reconciliation_corrects_accepted_and_indeterminate_exactly();
  test_identity_conflicts_and_quantity_regressions_quarantine();
  test_invalid_persisted_input_fails_closed();
}
