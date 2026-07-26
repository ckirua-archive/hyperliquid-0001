#include "reconciliation.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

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

  std::vector<OpenOrderRecord> result;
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

    OpenOrderRecord record;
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
  // Parsing and all validation completed before this call, so a failed parse
  // can never partially mutate the state model.
  return OrderGatewayAdapter::reconcile(model_, *parsed);
}

}  // namespace hyperliquid
