#include "client_outcome_serializer.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

central::PrincipalId principal(std::string_view value = "desk/alice") {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

hyperliquid::DecimalQuantity quantity(std::string_view value) {
  auto parsed = hyperliquid::parse_decimal_quantity(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

hyperliquid::PersistedOrderOutcome baseline() {
  return {
      {
          hyperliquid::CanonicalOrderOutcome::accepted,
          hyperliquid::OutcomeSource::exchange_response,
          hyperliquid::OutcomeFailureCategory::none,
          hyperliquid::OutcomeReason::acknowledged,
          {principal(), "request-1", "client-1", std::nullopt, 91U},
          {},
          std::nullopt,
          hyperliquid::SubmissionPhase::awaiting_reply,
          false,
          true,
          false,
      },
      1007U,
      {},
  };
}

constexpr std::string_view internal_error_response() {
  return R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"exchange_response","error":"internal_error","failure":{"category":"internal","reason":"internal_error","retryable":false},"quantities":{},"sequences":{},"reconciliation_required":true,"simulated":false})";
}

void test_all_canonical_outcomes_have_exact_golden_responses() {
  using Outcome = hyperliquid::CanonicalOrderOutcome;
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;

  struct Golden {
    Outcome outcome;
    Category category;
    Reason reason;
    bool reconciliation_required;
    std::string_view response;
  };
  constexpr std::array goldens{
      Golden{
          Outcome::accepted,
          Category::none,
          Reason::acknowledged,
          true,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})",
      },
      Golden{
          Outcome::open,
          Category::none,
          Reason::resting,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"open","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Outcome::partially_filled,
          Category::none,
          Reason::partial_fill,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"partially_filled","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Outcome::filled,
          Category::none,
          Reason::full_fill,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"filled","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Outcome::canceled,
          Category::none,
          Reason::canceled_by_exchange,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"canceled","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Outcome::rejected,
          Category::exchange_rejection,
          Reason::exchange_rejected,
          false,
          R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"rejected","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","error":"exchange_rejected","failure":{"category":"exchange_rejection","reason":"exchange_rejected","retryable":false},"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Outcome::indeterminate,
          Category::timeout,
          Reason::response_timeout,
          true,
          R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"timeout","request_id":"request-1","client_order_id":"client-1","error":"response_timeout","failure":{"category":"timeout","reason":"response_timeout","retryable":false},"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})",
      },
  };

  for (const auto& golden : goldens) {
    auto persisted = baseline();
    persisted.normalized.outcome = golden.outcome;
    if (golden.outcome == Outcome::indeterminate) {
      persisted.normalized.source = hyperliquid::OutcomeSource::timeout;
    }
    persisted.normalized.failure_category = golden.category;
    persisted.normalized.reason = golden.reason;
    persisted.normalized.reconciliation_required =
        golden.reconciliation_required;
    assert(serialize_client_outcome(persisted) == golden.response);
  }
}

void test_all_sources_have_exact_golden_responses() {
  using Outcome = hyperliquid::CanonicalOrderOutcome;
  using Source = hyperliquid::OutcomeSource;
  using Category = hyperliquid::OutcomeFailureCategory;
  using Reason = hyperliquid::OutcomeReason;
  struct Golden {
    Source source;
    Outcome outcome;
    Category category;
    Reason reason;
    bool reconciliation_required;
    bool simulated;
    std::string_view response;
  };
  constexpr std::array goldens{
      Golden{
          Source::exchange_response,
          Outcome::accepted,
          Category::none,
          Reason::acknowledged,
          true,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})",
      },
      Golden{
          Source::local_pre_submit,
          Outcome::rejected,
          Category::validation,
          Reason::invalid_request,
          false,
          false,
          R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"rejected","source":"local_pre_submit","request_id":"request-1","client_order_id":"client-1","error":"invalid_request","failure":{"category":"validation","reason":"invalid_request","retryable":false},"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
      Golden{
          Source::transport_failure,
          Outcome::indeterminate,
          Category::websocket,
          Reason::websocket_failure,
          true,
          false,
          R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"transport_failure","request_id":"request-1","client_order_id":"client-1","error":"websocket_failure","failure":{"category":"websocket","reason":"websocket_failure","retryable":false},"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})",
      },
      Golden{
          Source::timeout,
          Outcome::indeterminate,
          Category::timeout,
          Reason::response_timeout,
          true,
          false,
          R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"indeterminate","source":"timeout","request_id":"request-1","client_order_id":"client-1","error":"response_timeout","failure":{"category":"timeout","reason":"response_timeout","retryable":false},"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})",
      },
      Golden{
          Source::simulation,
          Outcome::accepted,
          Category::none,
          Reason::acknowledged,
          false,
          true,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"simulation","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":true})",
      },
      Golden{
          Source::reconciliation,
          Outcome::open,
          Category::none,
          Reason::resting,
          false,
          false,
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"open","source":"reconciliation","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})",
      },
  };

  for (const auto& golden : goldens) {
    auto persisted = baseline();
    persisted.normalized.source = golden.source;
    persisted.normalized.outcome = golden.outcome;
    persisted.normalized.failure_category = golden.category;
    persisted.normalized.reason = golden.reason;
    persisted.normalized.reconciliation_required =
        golden.reconciliation_required;
    persisted.normalized.simulated = golden.simulated;
    assert(serialize_client_outcome(persisted) == golden.response);
  }
}

void test_optional_fields_and_exact_decimal_text() {
  auto persisted = baseline();
  persisted.normalized.outcome =
      hyperliquid::CanonicalOrderOutcome::partially_filled;
  persisted.normalized.reason = hyperliquid::OutcomeReason::partial_fill;
  persisted.normalized.reconciliation_required = false;
  persisted.normalized.correlation.exchange_order_id = "789";
  persisted.normalized.quantities.quantity = quantity("10");
  persisted.normalized.quantities.filled = quantity("3.25");
  persisted.normalized.quantities.remaining = quantity("6.75");
  persisted.normalized.exchange_sequence = 42U;

  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"partially_filled","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","exchange_order_id":"789","failure":null,"quantities":{"quantity":"10","filled":"3.25","remaining":"6.75"},"sequences":{"exchange":42,"durable":1007,"transport":91},"reconciliation_required":false,"simulated":false})");

  persisted = baseline();
  persisted.normalized.quantities.quantity = quantity("0");
  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{"quantity":"0"},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})");

  persisted = baseline();
  persisted.normalized.quantities.filled = quantity("0.000000000000000001");
  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{"filled":"0.000000000000000001"},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})");

  persisted = baseline();
  persisted.normalized.quantities.remaining =
      quantity("9999999999999999999999999999999999999999999999999999999999999999");
  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-1","client_order_id":"client-1","failure":null,"quantities":{"remaining":"9999999999999999999999999999999999999999999999999999999999999999"},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})");
}

void test_valid_utf8_identifiers_and_json_escaping_are_preserved() {
  auto persisted = baseline();
  persisted.normalized.correlation.request_id = "request\"\\";
  persisted.normalized.correlation.client_order_id =
      std::string{"client-"} + "\xe2\x82\xac";
  persisted.normalized.correlation.exchange_order_id = "exchange/order";

  const auto serialized = serialize_client_outcome(persisted);
  assert(serialized ==
         std::string{
             R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request\"\\","client_order_id":"client-)"}
             + "\xe2\x82\xac" +
             R"(","exchange_order_id":"exchange/order","failure":null,"quantities":{},"sequences":{"durable":1007,"transport":91},"reconciliation_required":true,"simulated":false})");
}

void test_invalid_utf8_and_control_identifiers_fail_closed() {
  auto persisted = baseline();
  persisted.normalized.correlation.request_id = "\xc0\xaf";
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.request_id = "\xe2\x82";
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.request_id = "request\n";
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.client_order_id = "client\x7f";
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.exchange_order_id = "exchange\xc2\x80";
  assert(serialize_client_outcome(persisted) == internal_error_response());
}

void test_failure_parity_and_unsigned_sequence_boundaries() {
  auto persisted = baseline();
  persisted.normalized.source =
      hyperliquid::OutcomeSource::transport_failure;
  persisted.normalized.outcome =
      hyperliquid::CanonicalOrderOutcome::rejected;
  persisted.normalized.failure_category =
      hyperliquid::OutcomeFailureCategory::capacity;
  persisted.normalized.reason =
      hyperliquid::OutcomeReason::gateway_capacity;
  persisted.normalized.retryable = true;
  persisted.normalized.reconciliation_required = false;
  persisted.normalized.correlation.exchange_order_id = "exchange-maximum";
  persisted.normalized.correlation.transport_id =
      std::numeric_limits<std::uint64_t>::max();
  persisted.normalized.exchange_sequence =
      std::numeric_limits<std::uint64_t>::max();
  persisted.durable_sequence = std::numeric_limits<std::uint64_t>::max();

  assert(serialize_client_outcome(persisted) ==
         R"({"schema_version":2,"ok":false,"accepted":false,"outcome":"rejected","source":"transport_failure","request_id":"request-1","client_order_id":"client-1","exchange_order_id":"exchange-maximum","error":"gateway_capacity","failure":{"category":"capacity","reason":"gateway_capacity","retryable":true},"quantities":{},"sequences":{"exchange":18446744073709551615,"durable":18446744073709551615,"transport":18446744073709551615},"reconciliation_required":false,"simulated":false})");
}

void test_bounds_and_canonical_values_are_enforced() {
  auto persisted = baseline();
  persisted.normalized.correlation.request_id = std::string(128U, 'r');
  const auto bounded = serialize_client_outcome(persisted);
  assert(bounded.find(std::string(128U, 'r')) != std::string::npos);

  persisted.normalized.correlation.request_id.push_back('r');
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.quantities.quantity =
      hyperliquid::DecimalQuantity{"10.00"};
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.exchange_order_id = std::string{};
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.correlation.transport_id = 0U;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.exchange_sequence = 0U;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.durable_sequence = 0U;
  assert(serialize_client_outcome(persisted) == internal_error_response());
}

void test_contradictory_outcome_category_reason_and_source_fail_closed() {
  using Category = hyperliquid::OutcomeFailureCategory;
  using Outcome = hyperliquid::CanonicalOrderOutcome;
  using Reason = hyperliquid::OutcomeReason;
  using Source = hyperliquid::OutcomeSource;

  auto persisted = baseline();
  persisted.normalized.outcome = Outcome::open;
  persisted.normalized.reason = Reason::acknowledged;
  persisted.normalized.reconciliation_required = false;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.outcome = Outcome::rejected;
  persisted.normalized.source = Source::local_pre_submit;
  persisted.normalized.failure_category = Category::timeout;
  persisted.normalized.reason = Reason::full_fill;
  persisted.normalized.reconciliation_required = false;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.outcome = Outcome::rejected;
  persisted.normalized.failure_category = Category::malformed_response;
  persisted.normalized.reason = Reason::invalid_quantity;
  persisted.normalized.reconciliation_required = false;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.outcome = Outcome::indeterminate;
  persisted.normalized.failure_category = Category::exchange_rejection;
  persisted.normalized.reason = Reason::exchange_rejected;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.source = Source::local_pre_submit;
  assert(serialize_client_outcome(persisted) == internal_error_response());

  persisted = baseline();
  persisted.normalized.outcome = Outcome::indeterminate;
  persisted.normalized.source = Source::timeout;
  persisted.normalized.failure_category = Category::websocket;
  persisted.normalized.reason = Reason::websocket_failure;
  assert(serialize_client_outcome(persisted) == internal_error_response());
}

void test_committed_replay_is_byte_for_byte_authoritative() {
  auto persisted = baseline();
  const std::string committed = serialize_client_outcome(persisted);
  persisted.response_json = committed;
  assert(serialize_client_outcome(persisted) == committed);

  const auto replayed = persisted;
  assert(serialize_client_outcome(replayed) == committed);

  persisted.response_json = R"({"ok":true,"raw":"untrusted"})";
  assert(serialize_client_outcome(persisted) == internal_error_response());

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
  test_all_canonical_outcomes_have_exact_golden_responses();
  test_all_sources_have_exact_golden_responses();
  test_optional_fields_and_exact_decimal_text();
  test_valid_utf8_identifiers_and_json_escaping_are_preserved();
  test_invalid_utf8_and_control_identifiers_fail_closed();
  test_failure_parity_and_unsigned_sequence_boundaries();
  test_bounds_and_canonical_values_are_enforced();
  test_contradictory_outcome_category_reason_and_source_fail_closed();
  test_committed_replay_is_byte_for_byte_authoritative();
}
