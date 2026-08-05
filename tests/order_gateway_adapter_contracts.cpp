#include "order_gateway_adapter.hpp"

#include <cassert>
#include <array>
#include <string>
#include <utility>

namespace {

using hyperliquid::OrderGatewayAdapter;
using hyperliquid::OrderGatewayEventKind;
using hyperliquid::OrderGatewayRequestMetadata;
using hyperliquid::OrderEventResult;
using hyperliquid::OrderStateModel;
using hyperliquid::OrderStatus;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeResponse;

ExchangeResponse accepted_response(const char* request_id) {
  ExchangeResponse response;
  response.id = request_id;
  response.accepted = true;
  response.error_category = ExchangeErrorCategory::none;
  response.decision.kind =
      hyperliquid::transport::ExchangeDecision::Kind::accepted;
  return response;
}

ExchangeResponse rejected_response(const char* request_id) {
  ExchangeResponse response;
  response.id = request_id;
  response.accepted = false;
  response.error_category = ExchangeErrorCategory::none;
  response.decision.kind =
      hyperliquid::transport::ExchangeDecision::Kind::rejected;
  return response;
}

OrderGatewayRequestMetadata base_metadata() {
  OrderGatewayRequestMetadata metadata;
  metadata.account = "account-1";
  metadata.client_order_id = "client-1";
  metadata.exchange_order_id = "exchange-1";
  return metadata;
}

void test_placement_maps_to_open() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::placement;
  metadata.sequence = 4U;

  const auto event = OrderGatewayAdapter::to_event(
      accepted_response("request-7"), metadata);
  assert(event.status == OrderStatus::open);
  assert(event.event_id == "gateway:request-7:placement:seq=4:accepted");
}

void test_fill_maps_to_partial_and_full() {
  auto partial_metadata = base_metadata();
  partial_metadata.kind = OrderGatewayEventKind::fill;
  partial_metadata.quantity = 10.0L;
  partial_metadata.filled_quantity = 3.0L;
  partial_metadata.remaining_quantity = 7.0L;
  partial_metadata.sequence = 5U;
  const auto partial = OrderGatewayAdapter::to_event(
      accepted_response("request-8"), partial_metadata);
  assert(partial.status == OrderStatus::partially_filled);
  assert(partial.event_id == "gateway:request-8:fill:seq=5:accepted");

  auto full_metadata = partial_metadata;
  full_metadata.filled_quantity = 10.0L;
  full_metadata.remaining_quantity = 0.0L;
  full_metadata.sequence = 6U;
  const auto full = OrderGatewayAdapter::to_event(
      accepted_response("request-8"), full_metadata);
  assert(full.status == OrderStatus::filled);
  assert(full.event_id == "gateway:request-8:fill:seq=6:accepted");
}

void test_cancel_maps_to_canceled() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::cancel;
  metadata.sequence = 9U;

  const auto event = OrderGatewayAdapter::to_event(
      accepted_response("request-9"), metadata);
  assert(event.status == OrderStatus::canceled);
  assert(event.event_id == "gateway:request-9:cancel:seq=9:accepted");
}

void test_rejection_preserves_rejected_mapping() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::fill;
  metadata.quantity = 10.0L;
  metadata.filled_quantity = 10.0L;
  metadata.sequence = 10U;

  const auto event = OrderGatewayAdapter::to_event(
      rejected_response("request-10"), metadata);
  assert(event.status == OrderStatus::rejected);
  assert(event.event_id == "gateway:request-10:fill:seq=10:rejected");
}

void test_event_ids_are_deterministic_and_model_deduplicates() {
  auto metadata = base_metadata();
  metadata.kind = OrderGatewayEventKind::placement;
  metadata.sequence = 11U;
  const auto response = accepted_response("request-11");
  const auto first = OrderGatewayAdapter::to_event(response, metadata);
  const auto second = OrderGatewayAdapter::to_event(response, metadata);
  assert(first.event_id == second.event_id);

  OrderStateModel model;
  assert(model.apply(first) == OrderEventResult::applied);
  assert(model.apply(second) == OrderEventResult::duplicate);

  auto next_metadata = metadata;
  next_metadata.sequence = 12U;
  const auto next = OrderGatewayAdapter::to_event(response, next_metadata);
  assert(next.event_id != first.event_id);
}

hyperliquid::SubmissionContext canonical_context(
    hyperliquid::SubmissionPhase phase =
        hyperliquid::SubmissionPhase::awaiting_reply) {
  auto principal = central::PrincipalId::parse("principal-1");
  assert(principal);
  return hyperliquid::SubmissionContext{
      hyperliquid::OutcomeCorrelation{
          std::move(*principal), "request-1", "client-1", std::nullopt, 42U},
      OrderGatewayEventKind::placement,
      phase,
      hyperliquid::OutcomeQuantities{
          hyperliquid::DecimalQuantity{"10"}, std::nullopt, std::nullopt},
      std::nullopt,
  };
}

hyperliquid::ParsedExchangeResponse canonical_response(
    std::optional<std::string> disposition) {
  return hyperliquid::ParsedExchangeResponse{
      42U,
      std::move(disposition),
      false,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::optional<std::string>{"exchange-1"},
      {},
      std::optional<std::uint64_t>{7U},
  };
}

hyperliquid::OutcomeQuantities exact_quantities(
    std::string quantity, std::string filled, std::string remaining) {
  return hyperliquid::OutcomeQuantities{
      hyperliquid::DecimalQuantity{std::move(quantity)},
      hyperliquid::DecimalQuantity{std::move(filled)},
      hyperliquid::DecimalQuantity{std::move(remaining)},
  };
}

void test_exact_disposition_table_and_immediate_fills() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;

  auto accepted_response = canonical_response(std::nullopt);
  const auto accepted = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), accepted_response);
  assert(accepted);
  assert(accepted->outcome == CanonicalOrderOutcome::accepted);
  assert(accepted->failure_category == OutcomeFailureCategory::none);
  assert(accepted->reason == OutcomeReason::acknowledged);
  assert(accepted->reconciliation_required);

  auto open_response = canonical_response("resting");
  open_response.quantities = exact_quantities("10", "0", "10");
  const auto open = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), open_response);
  assert(open);
  assert(open->outcome == CanonicalOrderOutcome::open);
  assert(open->reason == OutcomeReason::resting);
  assert(!open->reconciliation_required);

  auto partial_response = canonical_response("partially_filled");
  partial_response.quantities = exact_quantities("10", "3.2500", "6.7500");
  const auto partial = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), partial_response);
  assert(partial);
  assert(partial->outcome == CanonicalOrderOutcome::partially_filled);
  assert(partial->reason == OutcomeReason::partial_fill);
  assert(partial->quantities.filled->value == "3.25");
  assert(partial->quantities.remaining->value == "6.75");

  auto filled_response = canonical_response("filled");
  filled_response.quantities = exact_quantities("10.0", "10.000", "0.00");
  const auto filled = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), filled_response);
  assert(filled);
  assert(filled->outcome == CanonicalOrderOutcome::filled);
  assert(filled->reason == OutcomeReason::full_fill);
  assert(filled->quantities.quantity->value == "10");
  assert(filled->quantities.remaining->value == "0");

  auto canceled_response = canonical_response("canceled");
  canceled_response.quantities = exact_quantities("10", "3", "7");
  const auto canceled = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), canceled_response);
  assert(canceled);
  assert(canceled->outcome == CanonicalOrderOutcome::canceled);
  assert(canceled->reason == OutcomeReason::canceled_by_exchange);

  auto rejected_response = canonical_response(std::nullopt);
  rejected_response.explicit_rejection = true;
  rejected_response.exchange_error_code = "insufficient_margin";
  const auto rejected = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), rejected_response);
  assert(rejected);
  assert(rejected->outcome == CanonicalOrderOutcome::rejected);
  assert(rejected->failure_category ==
         OutcomeFailureCategory::exchange_rejection);
  assert(rejected->reason == OutcomeReason::exchange_rejected);
}

void test_unknown_contradictory_and_mixed_batch_evidence_is_ambiguous() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;

  auto unknown_response = canonical_response("fulfilled");
  const auto unknown = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), unknown_response);
  assert(unknown);
  assert(unknown->outcome == CanonicalOrderOutcome::indeterminate);
  assert(unknown->failure_category ==
         OutcomeFailureCategory::malformed_response);
  assert(unknown->reason == OutcomeReason::unsupported_status);
  assert(unknown->reconciliation_required);
  assert(!unknown->retryable);

  auto contradictory_response = canonical_response("filled");
  contradictory_response.explicit_rejection = true;
  contradictory_response.exchange_error_code = "rejected";
  const auto contradictory = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), contradictory_response);
  assert(contradictory);
  assert(contradictory->outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(contradictory->reason == OutcomeReason::unsupported_status);

  const auto mixed_batch = OrderGatewayAdapter::normalize_wire_failure(
      canonical_context(),
      hyperliquid::WireParseFailure{OutcomeReason::malformed_json, 42U});
  assert(mixed_batch.outcome == CanonicalOrderOutcome::indeterminate);
  assert(mixed_batch.failure_category ==
         OutcomeFailureCategory::malformed_response);
  assert(mixed_batch.reason == OutcomeReason::malformed_json);
}

void test_exact_quantities_sequences_and_reserved_correlation() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;

  auto mismatch = canonical_response("open");
  mismatch.body_request_id = "other-request";
  const auto mismatched = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), mismatch);
  assert(mismatched);
  assert(mismatched->outcome == CanonicalOrderOutcome::indeterminate);
  assert(mismatched->failure_category ==
         OutcomeFailureCategory::correlation);
  assert(mismatched->reason == OutcomeReason::correlation_mismatch);
  assert(mismatched->correlation.request_id == "request-1");

  auto invalid_quantity = canonical_response("filled");
  invalid_quantity.quantities =
      exact_quantities("10", "1e1", "0");
  const auto invalid = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), invalid_quantity);
  assert(invalid);
  assert(invalid->outcome == CanonicalOrderOutcome::indeterminate);
  assert(invalid->reason == OutcomeReason::invalid_quantity);

  auto contradictory_quantity = canonical_response("partial");
  contradictory_quantity.quantities =
      exact_quantities("10", "3", "8");
  const auto contradictory = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), contradictory_quantity);
  assert(contradictory);
  assert(contradictory->reason ==
         OutcomeReason::quantity_status_conflict);

  auto zero_sequence = canonical_response("open");
  zero_sequence.exchange_sequence = 0U;
  const auto invalid_sequence = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), zero_sequence);
  assert(invalid_sequence);
  assert(invalid_sequence->reason == OutcomeReason::invalid_sequence);

  auto committed_response = canonical_response("resting");
  committed_response.exchange_sequence = 8U;
  committed_response.quantities = exact_quantities("10", "0", "10");
  const auto committed = OrderGatewayAdapter::normalize_exchange(
      canonical_context(), committed_response);
  assert(committed);
  assert(committed->outcome == CanonicalOrderOutcome::open);

  auto sequenced_context = canonical_context();
  sequenced_context.last_exchange_sequence = 8U;
  sequenced_context.last_committed_outcome = *committed;

  auto lower_response = canonical_response("open");
  lower_response.exchange_sequence = 7U;
  lower_response.quantities = exact_quantities("10", "0", "10");
  const auto lower = OrderGatewayAdapter::normalize_exchange(
      sequenced_context, lower_response);
  assert(lower);
  assert(lower->outcome == CanonicalOrderOutcome::indeterminate);
  assert(lower->failure_category ==
         OutcomeFailureCategory::malformed_response);
  assert(lower->reason == OutcomeReason::stale_sequence);

  auto equal_identical_response = canonical_response("open");
  equal_identical_response.exchange_sequence = 8U;
  equal_identical_response.quantities =
      exact_quantities("10.0", "0.00", "10.000");
  const auto equal_identical = OrderGatewayAdapter::normalize_exchange(
      sequenced_context, equal_identical_response);
  assert(equal_identical);
  assert(equal_identical->outcome == CanonicalOrderOutcome::open);
  assert(equal_identical->failure_category == OutcomeFailureCategory::none);
  assert(equal_identical->reason == OutcomeReason::resting);
  assert(*equal_identical == *committed);

  auto equal_divergent_response = canonical_response("filled");
  equal_divergent_response.exchange_sequence = 8U;
  equal_divergent_response.quantities =
      exact_quantities("10", "10", "0");
  const auto equal_divergent = OrderGatewayAdapter::normalize_exchange(
      sequenced_context, equal_divergent_response);
  assert(equal_divergent);
  assert(equal_divergent->outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(equal_divergent->failure_category ==
         OutcomeFailureCategory::reconciliation);
  assert(equal_divergent->reason ==
         OutcomeReason::conflicting_terminal_state);
  assert(equal_divergent->exchange_sequence == 8U);
  assert(equal_divergent->reconciliation_required);

  auto higher_response = canonical_response("filled");
  higher_response.exchange_sequence = 9U;
  higher_response.quantities = exact_quantities("10", "10", "0");
  const auto higher = OrderGatewayAdapter::normalize_exchange(
      sequenced_context, higher_response);
  assert(higher);
  assert(higher->outcome == CanonicalOrderOutcome::filled);
  assert(higher->failure_category == OutcomeFailureCategory::none);
  assert(higher->reason == OutcomeReason::full_fill);
  assert(higher->exchange_sequence == 9U);

  auto invalid_context = canonical_context();
  invalid_context.correlation.request_id.clear();
  const auto invariant = OrderGatewayAdapter::normalize_exchange(
      invalid_context, canonical_response("open"));
  assert(!invariant);
  assert(invariant.error().reason == OutcomeReason::invalid_identifier);
}

void test_phase_sensitive_transport_and_local_failures() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::FailureCategory;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;
  using hyperliquid::SubmissionPhase;

  struct TransportCase {
    FailureCategory legacy_category;
    OutcomeFailureCategory category;
    OutcomeReason reason;
  };
  constexpr std::array<TransportCase, 7> cases{{
      {FailureCategory::capacity, OutcomeFailureCategory::capacity,
       OutcomeReason::gateway_capacity},
      {FailureCategory::shutdown, OutcomeFailureCategory::shutdown,
       OutcomeReason::gateway_shutdown},
      {FailureCategory::dns, OutcomeFailureCategory::dns,
       OutcomeReason::dns_failure},
      {FailureCategory::tcp, OutcomeFailureCategory::tcp,
       OutcomeReason::tcp_failure},
      {FailureCategory::tls, OutcomeFailureCategory::tls,
       OutcomeReason::tls_failure},
      {FailureCategory::websocket, OutcomeFailureCategory::websocket,
       OutcomeReason::websocket_failure},
      {FailureCategory::timeout, OutcomeFailureCategory::timeout,
       OutcomeReason::response_timeout},
  }};
  for (const auto& item : cases) {
    const auto prewrite = OrderGatewayAdapter::normalize_transport_failure(
        canonical_context(SubmissionPhase::queued), item.legacy_category,
        item.reason);
    assert(prewrite.outcome == CanonicalOrderOutcome::rejected);
    assert(prewrite.failure_category == item.category);
    assert(prewrite.source ==
           (item.category == OutcomeFailureCategory::timeout
                ? hyperliquid::OutcomeSource::timeout
                : hyperliquid::OutcomeSource::transport_failure));
    assert(prewrite.retryable);
    assert(!prewrite.reconciliation_required);

    const auto postwrite = OrderGatewayAdapter::normalize_transport_failure(
        canonical_context(SubmissionPhase::write_started),
        item.legacy_category, item.reason);
    assert(postwrite.outcome == CanonicalOrderOutcome::indeterminate);
    assert(postwrite.failure_category == item.category);
    assert(postwrite.source ==
           (item.category == OutcomeFailureCategory::timeout
                ? hyperliquid::OutcomeSource::timeout
                : hyperliquid::OutcomeSource::transport_failure));
    assert(!postwrite.retryable);
    assert(postwrite.reconciliation_required);
  }

  struct LocalCase {
    OutcomeFailureCategory category;
    OutcomeReason reason;
  };
  constexpr std::array<LocalCase, 8> local_cases{{
      {OutcomeFailureCategory::validation, OutcomeReason::invalid_request},
      {OutcomeFailureCategory::identity,
       OutcomeReason::unauthorized_principal},
      {OutcomeFailureCategory::reservation,
       OutcomeReason::duplicate_request},
      {OutcomeFailureCategory::reservation,
       OutcomeReason::ownership_conflict},
      {OutcomeFailureCategory::risk, OutcomeReason::risk_rejected},
      {OutcomeFailureCategory::signing, OutcomeReason::signer_unavailable},
      {OutcomeFailureCategory::signing, OutcomeReason::signing_failed},
      {OutcomeFailureCategory::internal, OutcomeReason::internal_error},
  }};
  for (const auto& item : local_cases) {
    const auto outcome = OrderGatewayAdapter::normalize_local_rejection(
        canonical_context(SubmissionPhase::reserved), item.category,
        item.reason);
    assert(outcome.outcome == CanonicalOrderOutcome::rejected);
    assert(outcome.source == hyperliquid::OutcomeSource::local_pre_submit);
    assert(outcome.failure_category == item.category);
    assert(outcome.reason == item.reason);
  }
}

void test_late_reply_and_reconciliation_are_typed() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;
  using hyperliquid::OutcomeSource;

  auto observation = hyperliquid::ReconciliationObservation{
      CanonicalOrderOutcome::filled,
      std::optional<std::string>{"exchange-1"},
      exact_quantities("10", "10", "0"),
      std::optional<std::uint64_t>{9U},
      true,
  };
  const auto late =
      OrderGatewayAdapter::normalize_reconciliation(canonical_context(),
                                                    observation);
  assert(late);
  assert(late->source == OutcomeSource::reconciliation);
  assert(late->outcome == CanonicalOrderOutcome::filled);
  assert(late->reason == OutcomeReason::full_fill);

  observation.outcome.reset();
  const auto unresolved =
      OrderGatewayAdapter::normalize_reconciliation(canonical_context(),
                                                    observation);
  assert(unresolved);
  assert(unresolved->outcome == CanonicalOrderOutcome::indeterminate);
  assert(unresolved->failure_category ==
         OutcomeFailureCategory::reconciliation);
  assert(unresolved->reason == OutcomeReason::reconciliation_unresolved);
  assert(unresolved->reconciliation_required);
}

void test_frozen_enum_tokens_are_total() {
  using hyperliquid::to_string;
  using CO = hyperliquid::CanonicalOrderOutcome;
  using OS = hyperliquid::OutcomeSource;
  using SP = hyperliquid::SubmissionPhase;
  using FC = hyperliquid::OutcomeFailureCategory;
  using OR = hyperliquid::OutcomeReason;

  constexpr std::array canonical_outcomes{
      CO::accepted, CO::open, CO::partially_filled, CO::filled,
      CO::canceled, CO::rejected, CO::indeterminate};
  constexpr std::array outcome_sources{
      OS::exchange_response, OS::local_pre_submit, OS::transport_failure,
      OS::timeout, OS::simulation, OS::reconciliation};
  constexpr std::array phases{SP::reserved, SP::queued, SP::write_started,
                              SP::awaiting_reply};
  constexpr std::array categories{
      FC::none, FC::validation, FC::identity, FC::reservation, FC::risk,
      FC::signing, FC::capacity, FC::dns, FC::tcp, FC::tls, FC::websocket,
      FC::timeout, FC::shutdown, FC::exchange_rejection,
      FC::malformed_response, FC::correlation, FC::persistence,
      FC::reconciliation, FC::internal};
  constexpr std::array reasons{
      OR::none,
      OR::acknowledged,
      OR::resting,
      OR::partial_fill,
      OR::full_fill,
      OR::canceled_by_exchange,
      OR::exchange_rejected,
      OR::invalid_request,
      OR::unauthorized_principal,
      OR::duplicate_request,
      OR::ownership_conflict,
      OR::risk_rejected,
      OR::signer_unavailable,
      OR::signing_failed,
      OR::gateway_capacity,
      OR::gateway_shutdown,
      OR::dns_failure,
      OR::tcp_failure,
      OR::tls_failure,
      OR::websocket_failure,
      OR::response_timeout,
      OR::malformed_json,
      OR::missing_transport_id,
      OR::unknown_transport_id,
      OR::correlation_mismatch,
      OR::unsupported_status,
      OR::invalid_identifier,
      OR::invalid_quantity,
      OR::quantity_status_conflict,
      OR::invalid_sequence,
      OR::stale_sequence,
      OR::conflicting_terminal_state,
      OR::persistence_unavailable,
      OR::reconciliation_unresolved,
      OR::internal_error};
  for (const auto value : canonical_outcomes) assert(!to_string(value).empty());
  for (const auto value : outcome_sources) assert(!to_string(value).empty());
  for (const auto value : phases) assert(!to_string(value).empty());
  for (const auto value : categories) assert(!to_string(value).empty());
  for (const auto value : reasons) assert(!to_string(value).empty());
}

}  // namespace

int main() {
  test_placement_maps_to_open();
  test_fill_maps_to_partial_and_full();
  test_cancel_maps_to_canceled();
  test_rejection_preserves_rejected_mapping();
  test_event_ids_are_deterministic_and_model_deduplicates();
  test_exact_disposition_table_and_immediate_fills();
  test_unknown_contradictory_and_mixed_batch_evidence_is_ambiguous();
  test_exact_quantities_sequences_and_reserved_correlation();
  test_phase_sensitive_transport_and_local_failures();
  test_late_reply_and_reconciliation_are_typed();
  test_frozen_enum_tokens_are_total();
}
