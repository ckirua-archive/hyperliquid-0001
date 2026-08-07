#include "client_outcome_serializer.hpp"
#include "order_gateway_adapter.hpp"

#include <cassert>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr std::string_view kInternalErrorResponse =
    R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"exchange_response","error":"internal_error","failure":{"category":"internal","reason":"internal_error","retryable":false},"quantities":{},"sequences":{},"reconciliation_required":true,"simulated":false})";

central::PrincipalId principal(std::string_view value = "principal-fidelity") {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed);
  return std::move(*parsed);
}

hyperliquid::SubmissionContext context(
    hyperliquid::SubmissionPhase phase =
        hyperliquid::SubmissionPhase::awaiting_reply) {
  return {
      {principal(), "request-fidelity", "client-fidelity", std::nullopt, 77U},
      hyperliquid::OrderGatewayEventKind::placement,
      phase,
      {},
      std::nullopt,
      std::nullopt,
  };
}

hyperliquid::OutcomeQuantities quantities(std::string quantity,
                                          std::string filled,
                                          std::string remaining) {
  return {
      hyperliquid::DecimalQuantity{std::move(quantity)},
      hyperliquid::DecimalQuantity{std::move(filled)},
      hyperliquid::DecimalQuantity{std::move(remaining)},
  };
}

hyperliquid::ParsedExchangeResponse response(
    std::optional<std::string> disposition = std::nullopt) {
  return {
      77U,
      std::move(disposition),
      false,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::optional<std::string>{"exchange-fidelity"},
      {},
      std::optional<std::uint64_t>{19U},
  };
}

void test_decimal_quantity_is_bounded_exact_and_canonical() {
  using hyperliquid::OutcomeReason;
  using hyperliquid::parse_decimal_quantity;

  const auto zero = parse_decimal_quantity("0");
  assert(zero && zero->value == "0");
  const auto normalized = parse_decimal_quantity("00012.34000");
  assert(normalized && normalized->value == "12.34");
  const auto maximum = parse_decimal_quantity(std::string(64U, '9'));
  assert(maximum && maximum->value.size() == 64U);

  for (const std::string invalid :
       {"", "-0", "+1", ".1", "1.", "1e2", "nan", "inf", "1..0"}) {
    const auto parsed = parse_decimal_quantity(invalid);
    assert(!parsed && parsed.error() == OutcomeReason::invalid_quantity);
  }
  const auto overlong = parse_decimal_quantity(std::string(65U, '9'));
  assert(!overlong && overlong.error() == OutcomeReason::invalid_quantity);
}

void test_normalization_preserves_exact_canonical_facts() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OrderGatewayAdapter;
  using hyperliquid::OutcomeFailureCategory;
  using hyperliquid::OutcomeReason;
  using hyperliquid::OutcomeSource;

  auto parsed = response("partially_filled");
  parsed.quantities = quantities("10.000", "3.2500", "6.75000");
  const auto normalized = OrderGatewayAdapter::normalize_exchange(context(), parsed);
  assert(normalized);
  assert(normalized->outcome == CanonicalOrderOutcome::partially_filled);
  assert(normalized->source == OutcomeSource::exchange_response);
  assert(normalized->failure_category == OutcomeFailureCategory::none);
  assert(normalized->reason == OutcomeReason::partial_fill);
  assert(normalized->correlation.principal_id == principal());
  assert(normalized->correlation.request_id == "request-fidelity");
  assert(normalized->correlation.client_order_id == "client-fidelity");
  assert(normalized->correlation.exchange_order_id == "exchange-fidelity");
  assert(normalized->quantities.quantity->value == "10");
  assert(normalized->quantities.filled->value == "3.25");
  assert(normalized->quantities.remaining->value == "6.75");
  assert(normalized->exchange_sequence == 19U);
  assert(!normalized->retryable);
  assert(!normalized->reconciliation_required);

  const hyperliquid::PersistedOrderOutcome persisted{*normalized, 123U, {}};
  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"partially_filled","source":"exchange_response","request_id":"request-fidelity","client_order_id":"client-fidelity","exchange_order_id":"exchange-fidelity","failure":null,"quantities":{"quantity":"10","filled":"3.25","remaining":"6.75"},"sequences":{"exchange":19,"durable":123,"transport":77},"reconciliation_required":false,"simulated":false})");
}

void test_absence_utf8_and_size_bounds_are_exact() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OrderGatewayAdapter;
  using hyperliquid::OutcomeReason;

  auto no_metadata = response();
  no_metadata.exchange_order_id.reset();
  no_metadata.exchange_sequence.reset();
  auto bounded_context = context();
  bounded_context.correlation.request_id = std::string(128U, 'r');
  bounded_context.correlation.client_order_id =
      std::string{"client-"} + "\xe2\x82\xac";
  const auto accepted =
      OrderGatewayAdapter::normalize_exchange(bounded_context, no_metadata);
  assert(accepted && accepted->outcome == CanonicalOrderOutcome::accepted);
  assert(!accepted->correlation.exchange_order_id);
  assert(!accepted->exchange_sequence);
  assert(!accepted->quantities.quantity);
  assert(!accepted->quantities.filled);
  assert(!accepted->quantities.remaining);

  bounded_context.correlation.request_id.push_back('r');
  const auto oversized_context =
      OrderGatewayAdapter::normalize_exchange(bounded_context, no_metadata);
  assert(!oversized_context);
  assert(oversized_context.error().reason == OutcomeReason::invalid_identifier);

  auto invalid_identifier = response("open");
  invalid_identifier.exchange_order_id = std::string{"exchange-\xc0\xaf"};
  const auto invalid =
      OrderGatewayAdapter::normalize_exchange(context(), invalid_identifier);
  assert(invalid && invalid->outcome == CanonicalOrderOutcome::indeterminate);
  assert(invalid->reason == OutcomeReason::invalid_identifier);

  auto oversized_status = response(std::string(65U, 's'));
  const auto unsupported =
      OrderGatewayAdapter::normalize_exchange(context(), oversized_status);
  assert(unsupported &&
         unsupported->outcome == CanonicalOrderOutcome::indeterminate);
  assert(unsupported->reason == OutcomeReason::unsupported_status);
}

void test_exchange_diagnostics_are_reduced_to_closed_reason_tokens() {
  using hyperliquid::CanonicalOrderOutcome;
  using hyperliquid::OrderGatewayAdapter;
  using hyperliquid::OutcomeReason;

  auto rejected = response();
  rejected.explicit_rejection = true;
  rejected.exchange_error_code = "private_key";
  const auto normalized =
      OrderGatewayAdapter::normalize_exchange(context(), rejected);
  assert(normalized && normalized->outcome == CanonicalOrderOutcome::rejected);
  assert(normalized->reason == OutcomeReason::exchange_rejected);

  const std::string serialized = serialize_client_outcome({*normalized, 124U, {}});
  assert(serialized.find("private_key") == std::string::npos);
  assert(serialized.find("exchange_rejected") != std::string::npos);
  assert(serialized.size() <= 4096U);
}

void test_durable_replay_is_byte_identical_and_cannot_bypass_serializer() {
  auto normalized = hyperliquid::OrderGatewayAdapter::normalize_local_rejection(
      context(hyperliquid::SubmissionPhase::reserved),
      hyperliquid::OutcomeFailureCategory::validation,
      hyperliquid::OutcomeReason::invalid_request);
  hyperliquid::PersistedOrderOutcome persisted{std::move(normalized), 125U, {}};
  const std::string committed = serialize_client_outcome(persisted);
  persisted.response_json = committed;
  assert(serialize_client_outcome(persisted) == committed);

  persisted.response_json = R"({"ok":true,"raw":"untrusted"})";
  assert(serialize_client_outcome(persisted) == kInternalErrorResponse);

  persisted.response_json = std::string(4097U, 'x');
  bool threw = false;
  try {
    static_cast<void>(serialize_client_outcome(persisted));
  } catch (const std::length_error&) {
    threw = true;
  }
  assert(threw);
}

}  // namespace

int main() {
  test_decimal_quantity_is_bounded_exact_and_canonical();
  test_normalization_preserves_exact_canonical_facts();
  test_absence_utf8_and_size_bounds_are_exact();
  test_exchange_diagnostics_are_reduced_to_closed_reason_tokens();
  test_durable_replay_is_byte_identical_and_cannot_bypass_serializer();
}
