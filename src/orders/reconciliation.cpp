#include "reconciliation.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <unordered_set>

namespace hyperliquid {
namespace {
using Json = nlohmann::json;

constexpr std::size_t kMaxBodyBytes = 1024U * 1024U;
constexpr std::size_t kMaxOrders = 4096U;
constexpr std::size_t kMaxStringBytes = 1024U;

[[nodiscard]] OpenOrderSnapshotError error(OpenOrderSnapshotErrorCode code,
                                            std::string_view message) {
  OpenOrderSnapshotError result;
  result.code = code;
  constexpr std::size_t kMaxMessageBytes = 160U;
  result.message.assign(message.substr(0U, kMaxMessageBytes));
  return result;
}

[[nodiscard]] bool blank(std::string_view value) noexcept {
  if (value.empty()) return true;
  return std::all_of(value.begin(), value.end(), [](const char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  });
}

[[nodiscard]] std::string lower(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char c : value) {
    result.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c));
  }
  return result;
}

[[nodiscard]] std::optional<std::string> id_value(const Json& value) {
  if (value.is_string()) {
    const std::string result = value.get<std::string>();
    if (result.empty() || result.size() > kMaxStringBytes || blank(result))
      return std::nullopt;
    return result;
  }
  if (!value.is_number()) return std::nullopt;
  try {
    const std::string result = value.dump();
    if (result.empty() || result.size() > kMaxStringBytes) return std::nullopt;
    return result;
  } catch (...) {
    return std::nullopt;
  }
}

struct NumberValue {
  bool present{false};
  bool valid{true};
  long double value{0.0L};
};

[[nodiscard]] NumberValue number_value(const Json& value) noexcept {
  NumberValue result;
  result.present = true;
  if (value.is_number()) {
    try {
      result.value = value.get<long double>();
    } catch (...) {
      result.valid = false;
      return result;
    }
  } else if (value.is_string()) {
    const std::string text = value.get<std::string>();
    if (text.empty() || text.size() > kMaxStringBytes || blank(text) ||
        std::any_of(text.begin(), text.end(), [](const char c) {
          return std::isspace(static_cast<unsigned char>(c)) != 0;
        })) {
      result.valid = false;
      return result;
    }
    char* end = nullptr;
    errno = 0;
    result.value = std::strtold(text.c_str(), &end);
    if (end != text.c_str() + text.size() || errno == ERANGE) {
      result.valid = false;
      return result;
    }
  } else {
    result.valid = false;
    return result;
  }
  if (!std::isfinite(result.value)) result.valid = false;
  return result;
}

[[nodiscard]] bool close_enough(long double left, long double right) noexcept {
  const long double scale = std::max({1.0L, std::fabs(left), std::fabs(right)});
  return std::fabs(left - right) <= 1.0e-12L * scale;
}

[[nodiscard]] std::optional<std::string> identity_alias(
    const Json& object, std::initializer_list<std::string_view> names,
    bool& invalid) {
  std::optional<std::string> result;
  for (const std::string_view name : names) {
    const auto it = object.find(std::string(name));
    if (it == object.end()) continue;
    const auto value = id_value(*it);
    if (!value.has_value()) {
      invalid = true;
      continue;
    }
    if (result.has_value() && *result != *value) invalid = true;
    else result = value;
  }
  return result;
}

[[nodiscard]] NumberValue quantity_alias(
    const Json& object, std::initializer_list<std::string_view> names,
    bool& conflict) {
  NumberValue result;
  for (const std::string_view name : names) {
    const auto it = object.find(std::string(name));
    if (it == object.end()) continue;
    const NumberValue current = number_value(*it);
    if (!current.valid) {
      result.present = true;
      result.valid = false;
      continue;
    }
    if (result.present && (!result.valid || !close_enough(result.value, current.value)))
      conflict = true;
    if (!result.present) result = current;
  }
  return result;
}

[[nodiscard]] std::optional<std::string> status_alias(const Json& object,
                                                       bool& invalid) {
  std::optional<std::string> result;
  for (const std::string_view name : {std::string_view{"status"},
                                      std::string_view{"order_status"}}) {
    const auto it = object.find(std::string(name));
    if (it == object.end()) continue;
    if (!it->is_string()) {
      invalid = true;
      continue;
    }
    const std::string current = it->get<std::string>();
    if (current.empty() || current.size() > kMaxStringBytes || blank(current)) {
      invalid = true;
      continue;
    }
    if (result.has_value() && lower(*result) != lower(current)) invalid = true;
    else result = current;
  }
  return result;
}

[[nodiscard]] bool active_status(std::string_view value,
                                 OrderStatus& status) noexcept {
  const std::string normalized = lower(value);
  if (normalized == "open" || normalized == "active" ||
      normalized == "resting" || normalized == "working" ||
      normalized == "live") {
    status = OrderStatus::open;
    return true;
  }
  if (normalized == "partial" || normalized == "partially_filled" ||
      normalized == "partially-filled" || normalized == "partiallyfilled") {
    status = OrderStatus::partially_filled;
    return true;
  }
  return false;
}

[[nodiscard]] std::string request_body(std::string_view account) {
  std::string result;
  result.reserve(account.size() + 40U);
  result = R"({"type":"frontendOpenOrders","user":")";
  for (const char c : account) {
    if (c == '"' || c == '\\') {
      result.push_back('\\');
      result.push_back(c);
    } else if (static_cast<unsigned char>(c) < 0x20U) {
      result += "\\u00";
      constexpr char hex[] = "0123456789abcdef";
      const auto byte = static_cast<unsigned char>(c);
      result.push_back(hex[(byte >> 4U) & 0x0fU]);
      result.push_back(hex[byte & 0x0fU]);
    } else {
      result.push_back(c);
    }
  }
  result += "\"}";
  return result;
}

}  // namespace

OpenOrderSnapshotParseResult parse_open_orders_snapshot(
    std::string_view body, std::string_view account) {
  if (body.size() > kMaxBodyBytes)
    return std::unexpected(error(OpenOrderSnapshotErrorCode::oversized_response,
                                  "snapshot exceeds size limit"));
  if (blank(account) || account.size() > kMaxStringBytes)
    return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_identity,
                                  "account is empty or invalid"));

  Json root = Json::parse(body.begin(), body.end(), nullptr, false);
  if (root.is_discarded())
    return std::unexpected(error(OpenOrderSnapshotErrorCode::malformed_json,
                                  "snapshot is malformed JSON"));

  const Json* orders = nullptr;
  if (root.is_array()) {
    orders = &root;
  } else if (root.is_object()) {
    const auto ok = root.find("ok");
    const auto wrapped = root.find("open_orders");
    const auto frontend = root.find("frontendOpenOrders");
    if (ok == root.end() || !ok->is_boolean() || !ok->get<bool>() ||
        (wrapped == root.end() && frontend == root.end())) {
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_root,
                                    "snapshot wrapper is invalid"));
    }
    orders = wrapped != root.end() ? &*wrapped : &*frontend;
  } else {
    return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_root,
                                  "snapshot root must be an array or wrapper"));
  }
  if (!orders->is_array())
    return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_root,
                                  "open_orders must be an array"));
  if (orders->size() > kMaxOrders)
    return std::unexpected(error(OpenOrderSnapshotErrorCode::oversized_response,
                                  "snapshot has too many orders"));

  std::vector<OpenOrderSnapshotRecord> result;
  result.reserve(orders->size());
  for (const Json& object : *orders) {
    if (!object.is_object())
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_root,
                                    "order entry must be an object"));

    bool invalid_identity = false;
    const auto client = identity_alias(
        object, {"cloid", "clientOrderId", "client_order_id"},
        invalid_identity);
    const auto exchange = identity_alias(
        object, {"oid", "exchangeOrderId", "exchange_order_id"},
        invalid_identity);
    if (invalid_identity || !client.has_value() || !exchange.has_value())
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_identity,
                                    "order identity is missing or invalid"));

    bool quantity_conflict = false;
    const NumberValue original = quantity_alias(
        object, {"origSz", "orig_sz", "quantity", "original_quantity"},
        quantity_conflict);
    const NumberValue remaining = quantity_alias(
        object, {"sz", "remaining_sz", "remaining_quantity", "remaining"},
        quantity_conflict);
    const NumberValue filled = quantity_alias(
        object, {"filledSz", "filled_sz", "filled_quantity", "filled"},
        quantity_conflict);
    if (quantity_conflict || !original.present || !remaining.present ||
        !original.valid || !remaining.valid || (filled.present && !filled.valid))
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_quantity,
                                    "order quantity is missing or invalid"));
    if (original.value < 0.0L || remaining.value < 0.0L ||
        (filled.present && filled.value < 0.0L) ||
        original.value < remaining.value) {
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_quantity,
                                    "order quantity is negative or inconsistent"));
    }
    const long double derived_filled = original.value - remaining.value;
    const long double filled_value = filled.present ? filled.value : derived_filled;
    if (filled_value < 0.0L || filled_value > original.value ||
        !close_enough(filled_value + remaining.value, original.value))
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_quantity,
                                    "filled and remaining quantities disagree"));

    bool invalid_status = false;
    const auto status_text = status_alias(object, invalid_status);
    OrderStatus status = OrderStatus::open;
    if (invalid_status ||
        (status_text.has_value() && !active_status(*status_text, status)))
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_status,
                                    "order status is invalid or terminal"));

    OpenOrderSnapshotRecord record;
    record.account = account;
    record.client_order_id = *client;
    record.exchange_order_id = *exchange;
    record.status = status;
    record.quantity = original.value;
    record.filled_quantity = filled_value;
    record.remaining_quantity = remaining.value;

    bool invalid_sequence = false;
    const NumberValue sequence = quantity_alias(object, {"sequence", "seq"},
                                                quantity_conflict);
    if (sequence.present) {
      if (!sequence.valid || sequence.value < 0.0L ||
          sequence.value > static_cast<long double>(std::numeric_limits<std::uint64_t>::max()) ||
          std::floor(sequence.value) != sequence.value)
        invalid_sequence = true;
      else
        record.sequence = static_cast<std::uint64_t>(sequence.value);
    }
    if (invalid_sequence)
      return std::unexpected(error(OpenOrderSnapshotErrorCode::invalid_quantity,
                                    "order sequence is invalid"));
    result.push_back(std::move(record));
  }

  for (std::size_t index = 0U; index < result.size(); ++index) {
    for (std::size_t next = index + 1U; next < result.size(); ++next) {
      if (result[index].client_order_id == result[next].client_order_id ||
          result[index].exchange_order_id == result[next].exchange_order_id) {
        const bool same =
            result[index].account == result[next].account &&
            result[index].client_order_id == result[next].client_order_id &&
            result[index].status == result[next].status &&
            result[index].exchange_order_id == result[next].exchange_order_id &&
            result[index].quantity == result[next].quantity &&
            result[index].filled_quantity == result[next].filled_quantity &&
            result[index].remaining_quantity == result[next].remaining_quantity &&
            result[index].sequence == result[next].sequence;
        if (!same)
          return std::unexpected(error(OpenOrderSnapshotErrorCode::duplicate_identity,
                                        "snapshot contains conflicting identities"));
        return std::unexpected(error(OpenOrderSnapshotErrorCode::duplicate_identity,
                                      "snapshot contains duplicate identities"));
      }
    }
  }
  return result;
}


namespace {

[[nodiscard]] ReconciliationError reconciliation_error(
    ReconciliationErrorCode code, std::string_view message,
    std::optional<std::size_t> recovery_index = std::nullopt) {
  constexpr std::size_t kMaxReconciliationMessageBytes = 160U;
  return ReconciliationError{
      code, recovery_index,
      std::string{message.substr(0U, kMaxReconciliationMessageBytes)}};
}

[[nodiscard]] bool valid_coverage(const SnapshotQueryCoverage& coverage,
                                  std::size_t records) noexcept {
  if (coverage.page_limit == 0U ||
      coverage.page_limit > reconciliation_max_page_limit ||
      coverage.page_count == 0U ||
      coverage.page_count > reconciliation_max_pages) {
    return false;
  }
  return records <= coverage.page_limit * coverage.page_count;
}


[[nodiscard]] bool terminal_outcome(CanonicalOrderOutcome outcome) noexcept {
  return outcome == CanonicalOrderOutcome::filled ||
         outcome == CanonicalOrderOutcome::canceled ||
         outcome == CanonicalOrderOutcome::rejected;
}

[[nodiscard]] bool allowed_evidence_transition(
    CanonicalOrderOutcome before, CanonicalOrderOutcome after) noexcept {
  if (before == after) return true;
  if (before == CanonicalOrderOutcome::accepted ||
      before == CanonicalOrderOutcome::indeterminate) {
    return after != CanonicalOrderOutcome::indeterminate;
  }
  if (before == CanonicalOrderOutcome::open) {
    return after == CanonicalOrderOutcome::partially_filled ||
           after == CanonicalOrderOutcome::filled ||
           after == CanonicalOrderOutcome::canceled;
  }
  if (before == CanonicalOrderOutcome::partially_filled) {
    return after == CanonicalOrderOutcome::partially_filled ||
           after == CanonicalOrderOutcome::filled ||
           after == CanonicalOrderOutcome::canceled;
  }
  return false;
}

[[nodiscard]] bool same_evidence_fact(const OrderEvidence& left,
                                      const OrderEvidence& right) {
  return left.exchange_order_id == right.exchange_order_id &&
         left.outcome == right.outcome && left.quantities == right.quantities &&
         left.exchange_sequence == right.exchange_sequence &&
         left.authoritative == right.authoritative;
}

struct ValidatedBundle {
  std::unordered_map<std::string_view, std::size_t> evidence_by_client;
  std::unordered_map<std::string_view, std::size_t> open_by_client;
  std::unordered_map<std::string_view, std::size_t>
      open_quantities_by_client;
};

[[nodiscard]] std::expected<ValidatedBundle, ReconciliationError>
validate_bundle(const SnapshotBundle& bundle,
                const ReconciliationBinding& expected) {
  if (blank(expected.account) || expected.transport_generation == 0U ||
      expected.snapshot_generation == 0U) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::invalid_binding,
        "expected reconciliation binding is invalid"));
  }
  if (bundle.account != expected.account ||
      !(bundle.account_binding == expected.account_binding) ||
      bundle.account_state.account != expected.account) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::account_mismatch,
        "snapshot account binding does not match the current account"));
  }
  if (bundle.transport_generation != expected.transport_generation) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::stale_transport_generation,
        "snapshot transport generation is stale"));
  }
  if (bundle.account_state.snapshot_generation !=
      expected.snapshot_generation) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::invalid_snapshot_generation,
        "snapshot generation is stale"));
  }
  if (!bundle.account_state.coverage.complete() ||
      bundle.account_state.fetched_at != bundle.fetched_at) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::incomplete_snapshot,
        "account snapshot is incomplete or from another fetch"));
  }
  if ((bundle.exchange_watermark && *bundle.exchange_watermark == 0U) ||
      bundle.account_state.exchange_watermark !=
          bundle.exchange_watermark.value_or(0U)) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::invalid_sequence,
        "snapshot components disagree on exchange watermark"));
  }
  if (bundle.open_orders.size() > reconciliation_max_records ||
      bundle.order_evidence.size() > reconciliation_max_records ||
      bundle.open_order_quantity_facts.size() > reconciliation_max_records) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::oversized_bundle,
        "snapshot component exceeds the record limit"));
  }
  if (!valid_coverage(bundle.open_orders_coverage,
                      bundle.open_orders.size()) ||
      !valid_coverage(bundle.order_evidence_coverage,
                      bundle.order_evidence.size())) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::pagination_limit_exceeded,
        "snapshot pagination proof exceeds configured bounds"));
  }

  ValidatedBundle validated;
  validated.evidence_by_client.reserve(bundle.order_evidence.size());
  validated.open_quantities_by_client.reserve(
      bundle.open_order_quantity_facts.size());
  validated.open_by_client.reserve(bundle.open_orders.size());
  std::unordered_map<std::string_view, std::string_view> evidence_by_exchange;
  evidence_by_exchange.reserve(bundle.order_evidence.size());

  for (std::size_t index = 0U; index < bundle.order_evidence.size(); ++index) {
    const OrderEvidence& current = bundle.order_evidence[index];
    if (current.account != bundle.account) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::account_mismatch,
          "order evidence belongs to another account"));
    }
    if (current.exchange_sequence &&
        (*current.exchange_sequence == 0U ||
         (bundle.exchange_watermark &&
          *current.exchange_sequence > *bundle.exchange_watermark))) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_sequence,
          "order evidence sequence exceeds the snapshot watermark"));
    }
    if (current.outcome &&
        *current.outcome == CanonicalOrderOutcome::indeterminate) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "authoritative evidence cannot assert an indeterminate state"));
    }

    const std::string_view client = current.client_order_id.value();
    if (current.exchange_order_id) {
      const std::string_view exchange = current.exchange_order_id->value();
      const auto [exchange_it, exchange_inserted] =
          evidence_by_exchange.emplace(exchange, client);
      if (!exchange_inserted && exchange_it->second != client) {
        return std::unexpected(reconciliation_error(
            ReconciliationErrorCode::contradictory_evidence,
            "exchange order identity maps to multiple client orders"));
      }
    }

    const auto [client_it, client_inserted] =
        validated.evidence_by_client.emplace(client, index);
    if (client_inserted) continue;
    const OrderEvidence& previous =
        bundle.order_evidence[client_it->second];
    if (previous.exchange_order_id != current.exchange_order_id) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "client order identity maps to multiple exchange orders"));
    }

    if (same_evidence_fact(previous, current)) continue;
    if (!previous.exchange_sequence || !current.exchange_sequence ||
        *previous.exchange_sequence == *current.exchange_sequence) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "order evidence conflicts at an indistinguishable sequence"));
    }
    const bool current_is_newer =
        *current.exchange_sequence > *previous.exchange_sequence;
    const OrderEvidence& older = current_is_newer ? previous : current;
    const OrderEvidence& newer = current_is_newer ? current : previous;
    if (!older.outcome || !newer.outcome ||
        !allowed_evidence_transition(*older.outcome, *newer.outcome)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "order evidence violates monotonic state progression"));
    }
    if (current_is_newer) client_it->second = index;
  }

  std::unordered_map<std::string_view, std::string_view> open_by_exchange;
  open_by_exchange.reserve(bundle.open_orders.size());
  for (std::size_t index = 0U; index < bundle.open_orders.size(); ++index) {
    const OpenOrderSnapshotRecord& current = bundle.open_orders[index];
    const auto client = ClientOrderId::parse(current.client_order_id);
    const auto exchange = ExchangeOrderId::parse(current.exchange_order_id);
    if (current.account != bundle.account || !client || !exchange ||
        (current.status != OrderStatus::open &&
         current.status != OrderStatus::partially_filled)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_snapshot_identity,
          "open-order snapshot contains an invalid typed record"));
    }
    if (current.sequence != 0U && bundle.exchange_watermark &&
        current.sequence > *bundle.exchange_watermark) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_sequence,
          "open-order sequence exceeds the snapshot watermark"));
    }

    const bool client_inserted =
        validated.open_by_client.emplace(current.client_order_id, index).second;
    const auto [exchange_it, exchange_inserted] =
        open_by_exchange.emplace(current.exchange_order_id,
                                 current.client_order_id);
    if (!client_inserted || (!exchange_inserted &&
                             exchange_it->second != current.client_order_id)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "open-order snapshot contains duplicate identities"));
    }

    const auto evidence_it =
        validated.evidence_by_client.find(current.client_order_id);
    if (evidence_it == validated.evidence_by_client.end()) continue;
    const OrderEvidence& evidence =
        bundle.order_evidence[evidence_it->second];
    if (evidence.exchange_order_id &&
        evidence.exchange_order_id->value() != current.exchange_order_id) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "open order and status evidence disagree on exchange identity"));
    }
    if (evidence.outcome && terminal_outcome(*evidence.outcome)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "open and terminal evidence coexist for one order"));
    }
  }
  for (std::size_t index = 0U;
       index < bundle.open_order_quantity_facts.size(); ++index) {
    const OpenOrderQuantityFact& fact =
        bundle.open_order_quantity_facts[index];
    const auto open_it =
        validated.open_by_client.find(fact.client_order_id.value());
    const auto canonical = [](const std::optional<DecimalQuantity>& value) {
      if (!value) return false;
      const auto parsed = parse_decimal_quantity(value->value);
      return parsed && *parsed == *value;
    };
    if (open_it == validated.open_by_client.end() ||
        bundle.open_orders[open_it->second].exchange_order_id !=
            fact.exchange_order_id.value() ||
        bundle.open_orders[open_it->second].status !=
            OrderStatus::partially_filled ||
        !canonical(fact.quantities.quantity) ||
        !canonical(fact.quantities.filled) ||
        !canonical(fact.quantities.remaining)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_snapshot_identity,
          "partial-fill quantity fact is incomplete or unbound"));
    }
    if (!validated.open_quantities_by_client
             .emplace(fact.client_order_id.value(), index)
             .second) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "partial-fill quantity facts contain duplicate identities"));
    }
  }
  if (bundle.account_state.open_orders.size() != bundle.open_orders.size()) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::contradictory_evidence,
        "account and order snapshots contain different open-order sets"));
  }
  for (const AccountOpenOrderState& account_order :
       bundle.account_state.open_orders) {
    const auto open_it = validated.open_by_client.find(
        account_order.client_order.client_order_id.value());
    if (open_it == validated.open_by_client.end() ||
        bundle.open_orders[open_it->second].exchange_order_id !=
            account_order.exchange_order_id.value()) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "account and order snapshots disagree on durable order identity"));
    }
  }
  return validated;
}

[[nodiscard]] std::expected<void, ReconciliationError>
validate_recovery(std::span<const RecoveryRecord> recovery) {
  if (recovery.size() > reconciliation_max_records) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::oversized_bundle,
        "recovery batch exceeds the record limit"));
  }
  std::unordered_set<std::string> requests;
  std::unordered_set<std::string> clients;
  requests.reserve(recovery.size());
  clients.reserve(recovery.size());
  for (std::size_t index = 0U; index < recovery.size(); ++index) {
    const RecoveryRecord& record = recovery[index];
    const bool eligible =
        record.status == DurableRequestStatus::submit_armed ||
        record.status == DurableRequestStatus::uncertain ||
        record.status == DurableRequestStatus::accepted;
    const bool correlation_matches =
        record.request.principal_id == record.client_order.principal_id;
    const bool submission_proven =
        record.action_hash.has_value() && record.attempt_no == 1U &&
        record.submitted_at_ms.has_value();
    bool outcome_matches = true;
    if (record.outcome) {
      const NormalizedOrderOutcome& outcome = record.outcome->normalized;
      outcome_matches =
          outcome.correlation.principal_id == record.request.principal_id &&
          outcome.correlation.request_id == record.request.request_id.value() &&
          outcome.correlation.client_order_id ==
              record.client_order.client_order_id.value() &&
          (outcome.outcome == CanonicalOrderOutcome::accepted ||
           outcome.outcome == CanonicalOrderOutcome::indeterminate);
    }
    if (!eligible || !correlation_matches || !submission_proven ||
        !outcome_matches ||
        (record.status == DurableRequestStatus::submit_armed &&
         record.outcome.has_value()) ||
        (record.status == DurableRequestStatus::accepted &&
         (!record.outcome ||
          record.outcome->normalized.outcome !=
              CanonicalOrderOutcome::accepted)) ||
        (record.status == DurableRequestStatus::uncertain &&
         record.outcome &&
         record.outcome->normalized.outcome !=
             CanonicalOrderOutcome::indeterminate)) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_recovery_record,
          "durable recovery record violates the submitted-work contract",
          index));
    }

    std::string request_key{record.request.principal_id.value()};
    request_key.push_back('\0');
    request_key.append(record.request.request_id.value());
    std::string client_key{record.client_order.principal_id.value()};
    client_key.push_back('\0');
    client_key.append(record.client_order.client_order_id.value());
    if (!requests.insert(std::move(request_key)).second ||
        !clients.insert(std::move(client_key)).second) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::duplicate_recovery_record,
          "recovery batch contains duplicate durable ownership", index));
    }
  }
  return {};
}

[[nodiscard]] SubmissionContext recovery_context(
    const RecoveryRecord& recovery,
    std::optional<std::uint64_t> transport_id_override) {
  std::optional<std::string> exchange_order_id;
  std::optional<std::uint64_t> last_sequence;
  std::optional<NormalizedOrderOutcome> last_outcome;
  std::uint64_t transport_id = transport_id_override.value_or(0U);
  if (recovery.outcome) {
    last_outcome = recovery.outcome->normalized;
    exchange_order_id = last_outcome->correlation.exchange_order_id;
    last_sequence = last_outcome->exchange_sequence;
    if (!transport_id_override)
      transport_id = last_outcome->correlation.transport_id;
  }
  return SubmissionContext{
      OutcomeCorrelation{recovery.request.principal_id,
                         std::string{recovery.request.request_id.value()},
                         std::string{
                             recovery.client_order.client_order_id.value()},
                         std::move(exchange_order_id), transport_id},
      recovery.operation == Operation::place_order
          ? OrderGatewayEventKind::placement
          : OrderGatewayEventKind::cancel,
      recovery.status == DurableRequestStatus::submit_armed
          ? SubmissionPhase::write_started
          : SubmissionPhase::awaiting_reply,
      {},
      last_sequence,
      std::move(last_outcome)};
}

[[nodiscard]] std::expected<ReconciledRecoveryRecord, ReconciliationError>
classify_recovery(const SnapshotBundle& bundle,
                  const ValidatedBundle& validated,
                  const RecoveryRecord& recovery, std::size_t recovery_index,
                  std::optional<std::uint64_t> transport_id_override) {
  SubmissionContext context =
      recovery_context(recovery, transport_id_override);
  const std::string_view client =
      recovery.client_order.client_order_id.value();
  const auto evidence_it = validated.evidence_by_client.find(client);
  const auto open_it = validated.open_by_client.find(client);
  const OrderEvidence* evidence =
      evidence_it == validated.evidence_by_client.end()
          ? nullptr
          : &bundle.order_evidence[evidence_it->second];
  const OpenOrderSnapshotRecord* open =
      open_it == validated.open_by_client.end()
          ? nullptr
          : &bundle.open_orders[open_it->second];
  const auto open_quantities_it =
      validated.open_quantities_by_client.find(client);
  const OpenOrderQuantityFact* open_quantities =
      open_quantities_it == validated.open_quantities_by_client.end()
          ? nullptr
          : &bundle.open_order_quantity_facts[open_quantities_it->second];

  const std::optional<std::string>& expected_exchange =
      context.correlation.exchange_order_id;
  if (expected_exchange &&
      ((evidence && evidence->exchange_order_id &&
        evidence->exchange_order_id->value() != *expected_exchange) ||
       (open && open->exchange_order_id != *expected_exchange))) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::contradictory_evidence,
        "recovery evidence conflicts with the durable exchange identity",
        recovery_index));
  }
  if (bundle.exchange_watermark && context.last_exchange_sequence &&
      *context.last_exchange_sequence > *bundle.exchange_watermark) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::invalid_sequence,
        "snapshot watermark predates the durable exchange sequence",
        recovery_index));
  }

  ReconciliationObservation observation{
      std::nullopt, expected_exchange, {}, std::nullopt, false};
  std::optional<ReconciliationEvidence> durable_evidence;
  const bool queries_complete =
      bundle.open_orders_coverage.complete &&
      bundle.order_evidence_coverage.complete;

  if (evidence) {
    if (evidence->exchange_order_id) {
      observation.exchange_order_id =
          std::string{evidence->exchange_order_id->value()};
    } else if (open) {
      observation.exchange_order_id = open->exchange_order_id;
    }
    observation.outcome = evidence->outcome;
    observation.quantities = evidence->quantities;
    observation.exchange_sequence = evidence->exchange_sequence;
    observation.authoritative =
        queries_complete && evidence->authoritative &&
        evidence->outcome.has_value() &&
        *evidence->outcome != CanonicalOrderOutcome::accepted;
    durable_evidence = evidence->durable_evidence;
  } else if (open) {
    observation.exchange_order_id = open->exchange_order_id;
    if (open->status == OrderStatus::open) {
      observation.outcome = CanonicalOrderOutcome::open;
      observation.authoritative =
          queries_complete && bundle.open_orders_evidence.has_value();
    } else if (open->status == OrderStatus::partially_filled) {
      observation.outcome = CanonicalOrderOutcome::partially_filled;
      if (open_quantities) {
        observation.quantities = open_quantities->quantities;
        observation.authoritative =
            queries_complete && bundle.open_orders_evidence.has_value();
      }
    }
    if (open->sequence != 0U)
      observation.exchange_sequence = open->sequence;
    durable_evidence = bundle.open_orders_evidence;
  }

  if (context.last_exchange_sequence &&
      !observation.exchange_sequence) {
    observation.authoritative = false;
  }
  const auto normalized =
      OrderGatewayAdapter::normalize_reconciliation(context, observation);
  if (!normalized) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::normalization_failure,
        "recovery context violates canonical normalization invariants",
        recovery_index));
  }
  const bool definitive =
      observation.authoritative &&
      normalized->outcome != CanonicalOrderOutcome::accepted &&
      normalized->outcome != CanonicalOrderOutcome::indeterminate;
  return ReconciledRecoveryRecord{recovery.request,
                                  recovery.client_order,
                                  std::move(observation),
                                  *normalized,
                                  std::move(durable_evidence),
                                  definitive};
}

}  // namespace

std::expected<InitialReconciliation, ReconciliationError>
prepare_initial_reconciliation(const SnapshotBundle& bundle,
                               std::span<const RecoveryRecord> recovery,
                               const ReconciliationBinding& expected) {
  const auto validated = validate_bundle(bundle, expected);
  if (!validated) return std::unexpected(validated.error());
  const auto recovery_valid = validate_recovery(recovery);
  if (!recovery_valid) return std::unexpected(recovery_valid.error());

  std::vector<ReconciledRecoveryRecord> reconciled;
  reconciled.reserve(recovery.size());
  bool complete = bundle.open_orders_coverage.complete &&
                  bundle.order_evidence_coverage.complete;
  for (std::size_t index = 0U; index < recovery.size(); ++index) {
    auto current =
        classify_recovery(bundle, *validated, recovery[index], index,
                          std::nullopt);
    if (!current) return std::unexpected(current.error());
    complete = complete && current->definitive;
    reconciled.push_back(std::move(*current));
  }

  AccountStateSnapshot account_state = bundle.account_state;
  std::vector<bool> resolved_reservations(
      account_state.indeterminate_submissions.size(), false);
  for (std::size_t reservation_index = 0U;
       reservation_index < account_state.indeterminate_submissions.size();
       ++reservation_index) {
    const IndeterminateSubmissionReservation& reservation =
        account_state.indeterminate_submissions[reservation_index];
    std::optional<std::size_t> recovery_index;
    for (std::size_t index = 0U; index < recovery.size(); ++index) {
      if (recovery[index].operation == Operation::place_order &&
          recovery[index].client_order == reservation.client_order) {
        recovery_index = index;
        break;
      }
    }
    if (!recovery_index || !reconciled[*recovery_index].definitive) {
      complete = false;
      continue;
    }

    const CanonicalOrderOutcome resolved_outcome =
        reconciled[*recovery_index].outcome.outcome;
    if (resolved_outcome == CanonicalOrderOutcome::open ||
        resolved_outcome == CanonicalOrderOutcome::partially_filled) {
      const auto open_order = std::find_if(
          account_state.open_orders.begin(), account_state.open_orders.end(),
          [&reservation](const AccountOpenOrderState& candidate) {
            return candidate.client_order == reservation.client_order;
          });
      if (open_order == account_state.open_orders.end()) {
        complete = false;
        continue;
      }
    }

    auto exposure = std::find_if(
        account_state.exposure.begin(), account_state.exposure.end(),
        [&reservation](const AccountAssetExposure& candidate) {
          return candidate.asset == reservation.asset;
        });
    const risk::NotionalUnits reserved =
        reservation.reserved_reference_notional;
    if (exposure == account_state.exposure.end() ||
        exposure->unknown_submission_reference_notional < reserved ||
        exposure->total_reference_notional < reserved ||
        account_state.margin.total_reference_exposure < reserved) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::contradictory_evidence,
          "resolved reservation exceeds snapshot unknown exposure",
          *recovery_index));
    }
    exposure->unknown_submission_reference_notional -= reserved;
    exposure->total_reference_notional -= reserved;
    account_state.margin.total_reference_exposure -= reserved;
    resolved_reservations[reservation_index] = true;
  }
  std::size_t reservation_index = 0U;
  std::erase_if(
      account_state.indeterminate_submissions,
      [&resolved_reservations,
       &reservation_index](const IndeterminateSubmissionReservation&) {
        return resolved_reservations[reservation_index++];
      });

  return InitialReconciliation{
      std::move(account_state), std::move(reconciled),
      bundle.account_state.snapshot_generation, complete};
}

std::expected<InitialReconciliation, ReconciliationError>
prepare_initial_reconciliation(const SnapshotBundle& bundle,
                               std::span<const RecoveryRecord> recovery) {
  return prepare_initial_reconciliation(
      bundle, recovery,
      ReconciliationBinding{bundle.account, bundle.account_binding,
                            bundle.transport_generation,
                            bundle.account_state.snapshot_generation});
}

std::expected<std::vector<ReconnectRecoveryDecision>, ReconciliationError>
prepare_reconnect_reconciliation(
    const SnapshotBundle& bundle,
    std::span<const ReconnectUncertainRequest> uncertain,
    const ReconciliationBinding& expected) {
  if (uncertain.size() > reconciliation_max_records) {
    return std::unexpected(reconciliation_error(
        ReconciliationErrorCode::oversized_bundle,
        "reconnect recovery batch exceeds the record limit"));
  }
  const auto validated = validate_bundle(bundle, expected);
  if (!validated) return std::unexpected(validated.error());

  std::vector<RecoveryRecord> recovery;
  recovery.reserve(uncertain.size());
  std::unordered_set<std::uint64_t> transport_ids;
  transport_ids.reserve(uncertain.size());
  for (std::size_t index = 0U; index < uncertain.size(); ++index) {
    if (uncertain[index].transport_request_id == 0U ||
        !transport_ids.insert(uncertain[index].transport_request_id).second) {
      return std::unexpected(reconciliation_error(
          ReconciliationErrorCode::invalid_recovery_record,
          "reconnect transport identity is zero or duplicated", index));
    }
    recovery.push_back(uncertain[index].recovery);
  }
  const auto recovery_valid = validate_recovery(recovery);
  if (!recovery_valid) return std::unexpected(recovery_valid.error());

  std::vector<ReconnectRecoveryDecision> decisions;
  decisions.reserve(uncertain.size());
  for (std::size_t index = 0U; index < uncertain.size(); ++index) {
    auto current = classify_recovery(
        bundle, *validated, recovery[index], index,
        uncertain[index].transport_request_id);
    if (!current) return std::unexpected(current.error());
    decisions.push_back(ReconnectRecoveryDecision{
        uncertain[index].transport_request_id,
        current->definitive
            ? ReconnectDisposition::record_definitive_outcome
            : ReconnectDisposition::hold_uncertain_no_replay,
        std::move(current->outcome), std::move(current->observation),
        std::move(current->durable_evidence)});
  }
  return decisions;
}
ReconciliationCoordinator::ReconciliationCoordinator(OrderStateModel& model,
                                                     InfoPost info_post)
    : model_(model), info_post_(std::move(info_post)) {}

std::optional<ReconciliationResult> ReconciliationCoordinator::reconcile(
    std::string_view account) const {
  last_error_.reset();
  if (!info_post_) {
    last_error_ = error(OpenOrderSnapshotErrorCode::callback_unavailable,
                        "snapshot callback is unavailable");
    return std::nullopt;
  }
  if (blank(account)) {
    last_error_ = error(OpenOrderSnapshotErrorCode::invalid_identity,
                        "account is empty or invalid");
    return std::nullopt;
  }

  std::string body;
  try {
    body = info_post_(request_body(account));
  } catch (...) {
    last_error_ = error(OpenOrderSnapshotErrorCode::callback_failure,
                        "snapshot callback failed");
    return std::nullopt;
  }
  const auto parsed = parse_open_orders_snapshot(body, account);
  if (!parsed) {
    last_error_ = parsed.error();
    return std::nullopt;
  }
  // Parsing and validation complete before state mutation. The legacy binary
  // snapshot is projected directly here; canonical recovery uses the exact
  // decimal observations above through normalize_reconciliation().
  std::vector<OrderRecord> records;
  records.reserve(parsed->size());
  for (const auto& open_order : *parsed) {
    OrderRecord record;
    record.account = open_order.account;
    record.client_order_id = open_order.client_order_id;
    record.status = open_order.status;
    record.exchange_order_id = open_order.exchange_order_id;
    record.quantity = open_order.quantity;
    record.filled_quantity = open_order.filled_quantity;
    record.remaining_quantity = open_order.remaining_quantity;
    record.sequence = open_order.sequence;
    records.push_back(std::move(record));
  }
  return model_.reconcile(records);
}

}  // namespace hyperliquid
