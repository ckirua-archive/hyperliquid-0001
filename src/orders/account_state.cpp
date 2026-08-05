#include "account_state.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace hyperliquid {
namespace {

struct JsonValue {
  std::string_view text;
  std::size_t begin{0};
  std::size_t end{0};
};

enum class Lookup { found, missing, malformed, duplicate };

void whitespace(std::string_view text, std::size_t& pos) {
  while (pos < text.size()) {
    const char c = text[pos];
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') return;
    ++pos;
  }
}

bool string_end(std::string_view text, std::size_t& pos) {
  if (pos >= text.size() || text[pos] != '"') return false;
  ++pos;
  while (pos < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[pos++]);
    if (c == '"') return true;
    if (c < 0x20U) return false;
    if (c != '\\') continue;
    if (pos >= text.size()) return false;
    const char escaped = text[pos++];
    if (escaped == 'u') {
      if (pos + 4 > text.size()) return false;
      for (std::size_t i = 0; i < 4; ++i) {
        const char h = text[pos++];
        const bool hex = (h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                         (h >= 'A' && h <= 'F');
        if (!hex) return false;
      }
    } else if (escaped != '"' && escaped != '\\' && escaped != '/' &&
               escaped != 'b' && escaped != 'f' && escaped != 'n' &&
               escaped != 'r' && escaped != 't') {
      return false;
    }
  }
  return false;
}

bool decode_string(std::string_view text, std::size_t begin, std::size_t end,
                   std::string& output) {
  if (begin >= end || text[begin] != '"' || text[end - 1] != '"') return false;
  output.clear();
  output.reserve(end - begin - 2);
  for (std::size_t i = begin + 1; i + 1 < end; ++i) {
    char c = text[i];
    if (c != '\\') {
      output.push_back(c);
      continue;
    }
    if (++i + 1 >= end) return false;
    c = text[i];
    switch (c) {
      case '"': output.push_back('"'); break;
      case '\\': output.push_back('\\'); break;
      case '/': output.push_back('/'); break;
      case 'b': output.push_back('\b'); break;
      case 'f': output.push_back('\f'); break;
      case 'n': output.push_back('\n'); break;
      case 'r': output.push_back('\r'); break;
      case 't': output.push_back('\t'); break;
      case 'u':
        // Keys used by this module are ASCII. Keep escaped non-ASCII strings
        // valid while deliberately avoiding a partial UTF-16 implementation.
        if (i + 4 >= end) return false;
        i += 4;
        output.push_back('?');
        break;
      default: return false;
    }
  }
  return true;
}

bool skip_value(std::string_view text, std::size_t& pos);

bool skip_object(std::string_view text, std::size_t& pos) {
  if (pos >= text.size() || text[pos] != '{') return false;
  ++pos;
  whitespace(text, pos);
  if (pos < text.size() && text[pos] == '}') {
    ++pos;
    return true;
  }
  while (pos < text.size()) {
    if (!string_end(text, pos)) return false;
    whitespace(text, pos);
    if (pos >= text.size() || text[pos++] != ':') return false;
    whitespace(text, pos);
    if (!skip_value(text, pos)) return false;
    whitespace(text, pos);
    if (pos >= text.size()) return false;
    if (text[pos] == '}') {
      ++pos;
      return true;
    }
    if (text[pos++] != ',') return false;
    whitespace(text, pos);
  }
  return false;
}

bool skip_array(std::string_view text, std::size_t& pos) {
  if (pos >= text.size() || text[pos] != '[') return false;
  ++pos;
  whitespace(text, pos);
  if (pos < text.size() && text[pos] == ']') {
    ++pos;
    return true;
  }
  while (pos < text.size()) {
    if (!skip_value(text, pos)) return false;
    whitespace(text, pos);
    if (pos >= text.size()) return false;
    if (text[pos] == ']') {
      ++pos;
      return true;
    }
    if (text[pos++] != ',') return false;
    whitespace(text, pos);
  }
  return false;
}

bool skip_number(std::string_view text, std::size_t& pos) {
  const std::size_t start = pos;
  if (pos < text.size() && text[pos] == '-') ++pos;
  if (pos >= text.size()) return false;
  if (text[pos] == '0') {
    ++pos;
  } else {
    if (text[pos] < '1' || text[pos] > '9') return false;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
  }
  if (pos < text.size() && text[pos] == '.') {
    ++pos;
    const std::size_t fraction = pos;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
    if (pos == fraction) return false;
  }
  if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
    ++pos;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ++pos;
    const std::size_t exponent = pos;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
    if (pos == exponent) return false;
  }
  return pos != start;
}

bool skip_value(std::string_view text, std::size_t& pos) {
  whitespace(text, pos);
  if (pos >= text.size()) return false;
  switch (text[pos]) {
    case '"': return string_end(text, pos);
    case '{': return skip_object(text, pos);
    case '[': return skip_array(text, pos);
    case 't':
      if (text.substr(pos, 4) != "true") return false;
      pos += 4;
      return true;
    case 'f':
      if (text.substr(pos, 5) != "false") return false;
      pos += 5;
      return true;
    case 'n':
      if (text.substr(pos, 4) != "null") return false;
      pos += 4;
      return true;
    default: return skip_number(text, pos);
  }
}

bool document(std::string_view text, JsonValue& root) {
  std::size_t pos = 0;
  whitespace(text, pos);
  root = JsonValue{text, pos, pos};
  if (!skip_value(text, pos)) return false;
  root.end = pos;
  whitespace(text, pos);
  return pos == text.size();
}

Lookup field(JsonValue object, std::string_view wanted, JsonValue& result) {
  if (object.begin >= object.end || object.text[object.begin] != '{' ||
      object.text[object.end - 1] != '}')
    return Lookup::malformed;
  std::size_t pos = object.begin + 1;
  whitespace(object.text, pos);
  bool found = false;
  if (pos == object.end - 1 && object.text[pos] == '}') return Lookup::missing;
  while (pos < object.end - 1) {
    const std::size_t key_begin = pos;
    if (!string_end(object.text, pos)) return Lookup::malformed;
    const std::size_t key_end = pos;
    std::string key;
    if (!decode_string(object.text, key_begin, key_end, key)) return Lookup::malformed;
    whitespace(object.text, pos);
    if (pos >= object.end || object.text[pos++] != ':') return Lookup::malformed;
    whitespace(object.text, pos);
    const std::size_t value_begin = pos;
    if (!skip_value(object.text, pos) || pos > object.end) return Lookup::malformed;
    if (key == wanted) {
      if (found) return Lookup::duplicate;
      found = true;
      result = JsonValue{object.text, value_begin, pos};
    }
    whitespace(object.text, pos);
    if (pos >= object.end) return Lookup::malformed;
    if (object.text[pos] == '}') {
      ++pos;
      return found ? Lookup::found : Lookup::missing;
    }
    if (object.text[pos++] != ',') return Lookup::malformed;
    whitespace(object.text, pos);
  }
  return Lookup::malformed;
}

bool array_values(JsonValue array, std::vector<JsonValue>& values) {
  if (array.begin >= array.end || array.text[array.begin] != '[' ||
      array.text[array.end - 1] != ']') return false;
  std::size_t pos = array.begin + 1;
  whitespace(array.text, pos);
  if (pos < array.end - 1 && array.text[pos] == ']') return true;
  while (pos < array.end - 1) {
    const std::size_t begin = pos;
    if (!skip_value(array.text, pos) || pos > array.end) return false;
    values.push_back(JsonValue{array.text, begin, pos});
    whitespace(array.text, pos);
    if (pos >= array.end) return false;
    if (array.text[pos] == ']') {
      ++pos;
      return true;
    }
    if (array.text[pos++] != ',') return false;
    whitespace(array.text, pos);
  }
  return false;
}

AccountStateError error(AccountStateErrorCode code, std::string message,
                        std::string endpoint) {
  return AccountStateError{code, std::move(message), std::move(endpoint)};
}

AccountStateError malformed(std::string endpoint) {
  return error(AccountStateErrorCode::malformed_response,
               "response is not valid JSON", std::move(endpoint));
}

bool amount(JsonValue value, long double& output) {
  if (value.begin >= value.end || value.text[value.begin] != '"') return false;
  std::string raw;
  if (!decode_string(value.text, value.begin, value.end, raw) || raw.empty()) return false;
  char* end = nullptr;
  errno = 0;
  output = std::strtold(raw.c_str(), &end);
  return end == raw.c_str() + raw.size() && errno != ERANGE && std::isfinite(output);
}

AccountStateError field_error(Lookup status, std::string name, std::string endpoint) {
  if (status == Lookup::missing)
    return error(AccountStateErrorCode::missing_field, "missing field: " + name,
                 std::move(endpoint));
  if (status == Lookup::duplicate)
    return error(AccountStateErrorCode::malformed_response, "duplicate field: " + name,
                 std::move(endpoint));
  return malformed(std::move(endpoint));
}

PerpStateResult parse_perp_value(JsonValue root, std::string endpoint) {
  JsonValue summary;
  Lookup status = field(root, "marginSummary", summary);
  if (status == Lookup::missing) status = field(root, "crossMarginSummary", summary);
  if (status != Lookup::found)
    return std::unexpected(field_error(status, "marginSummary", endpoint));
  JsonValue account;
  status = field(summary, "accountValue", account);
  if (status != Lookup::found)
    return std::unexpected(field_error(status, "accountValue", endpoint));
  long double account_value = 0.0L;
  if (!amount(account, account_value))
    return std::unexpected(error(AccountStateErrorCode::invalid_number,
                                 "invalid number: accountValue", endpoint));
  JsonValue withdrawable;
  status = field(root, "withdrawable", withdrawable);
  if (status != Lookup::found)
    return std::unexpected(field_error(status, "withdrawable", endpoint));
  long double withdrawable_value = 0.0L;
  if (!amount(withdrawable, withdrawable_value))
    return std::unexpected(error(AccountStateErrorCode::invalid_number,
                                 "invalid number: withdrawable", endpoint));
  return PerpAccountState{account_value, withdrawable_value};
}

SpotStateResult parse_spot_value(JsonValue root, std::string endpoint) {
  JsonValue balances;
  const Lookup status = field(root, "balances", balances);
  if (status != Lookup::found)
    return std::unexpected(field_error(status, "balances", endpoint));
  std::vector<JsonValue> entries;
  if (!array_values(balances, entries)) return std::unexpected(malformed(endpoint));
  bool found = false;
  SpotUsdcState result;
  for (const JsonValue entry : entries) {
    JsonValue coin;
    const Lookup coin_status = field(entry, "coin", coin);
    if (coin_status == Lookup::malformed || coin_status == Lookup::duplicate)
      return std::unexpected(field_error(coin_status, "coin", endpoint));
    if (coin_status == Lookup::missing) continue;
    std::string coin_name;
    if (!decode_string(coin.text, coin.begin, coin.end, coin_name))
      return std::unexpected(error(AccountStateErrorCode::invalid_number,
                                   "invalid string: coin", endpoint));
    if (coin_name != "USDC") continue;
    if (found)
      return std::unexpected(error(AccountStateErrorCode::malformed_response,
                                   "duplicate USDC balance", endpoint));
    found = true;
    JsonValue total;
    Lookup value_status = field(entry, "total", total);
    if (value_status != Lookup::found)
      return std::unexpected(field_error(value_status, "total", endpoint));
    if (!amount(total, result.total))
      return std::unexpected(error(AccountStateErrorCode::invalid_number,
                                   "invalid number: total", endpoint));
    JsonValue hold;
    value_status = field(entry, "hold", hold);
    if (value_status != Lookup::found)
      return std::unexpected(field_error(value_status, "hold", endpoint));
    if (!amount(hold, result.hold))
      return std::unexpected(error(AccountStateErrorCode::invalid_number,
                                   "invalid number: hold", endpoint));
  }
  if (!found)
    return std::unexpected(error(AccountStateErrorCode::missing_field,
                                 "missing USDC balance", endpoint));
  result.available = result.total - result.hold;
  return result;
}

std::string request_body(std::string_view type, std::string_view user) {
  std::string body;
  body.reserve(type.size() + user.size() + 24);
  body = "{\"type\":\"";
  body.append(type);
  body += "\",\"user\":\"";
  for (const char c : user) {
    if (c == '"' || c == '\\') {
      body.push_back('\\');
      body.push_back(c);
    } else if (static_cast<unsigned char>(c) < 0x20U) {
      body += "\\u00";
      constexpr char hex[] = "0123456789abcdef";
      body.push_back(hex[(static_cast<unsigned char>(c) >> 4U) & 0x0fU]);
      body.push_back(hex[static_cast<unsigned char>(c) & 0x0fU]);
    } else {
      body.push_back(c);
    }
  }
  body += "\"}";
  return body;
}

template <typename Unsigned>
bool add_exact(Unsigned& total, const Unsigned& value) {
  const Unsigned maximum = (std::numeric_limits<Unsigned>::max)();
  if (value > maximum - total) return false;
  total += value;
  return true;
}

const AccountAssetExposure* exposure_for(
    const AccountStateSnapshot& snapshot, std::int64_t asset) {
  const auto found = std::lower_bound(
      snapshot.exposure.begin(), snapshot.exposure.end(), asset,
      [](const AccountAssetExposure& entry, std::int64_t wanted) {
        return entry.asset < wanted;
      });
  return found != snapshot.exposure.end() && found->asset == asset
             ? &*found
             : nullptr;
}

AccountAssetExposure* exposure_for(AccountStateSnapshot& snapshot,
                                   std::int64_t asset) {
  const auto found = std::lower_bound(
      snapshot.exposure.begin(), snapshot.exposure.end(), asset,
      [](const AccountAssetExposure& entry, std::int64_t wanted) {
        return entry.asset < wanted;
      });
  return found != snapshot.exposure.end() && found->asset == asset
             ? &*found
             : nullptr;
}

bool sorted_positions(const AccountStateSnapshot& snapshot) {
  for (std::size_t index = 1; index < snapshot.positions.size(); ++index) {
    if (snapshot.positions[index - 1].asset >= snapshot.positions[index].asset)
      return false;
  }
  return true;
}

bool sorted_balances(const AccountStateSnapshot& snapshot) {
  for (const auto& balance : snapshot.balances) {
    if (balance.asset.empty()) return false;
  }
  for (std::size_t index = 1; index < snapshot.balances.size(); ++index) {
    if (snapshot.balances[index - 1].asset >=
        snapshot.balances[index].asset)
      return false;
  }
  return true;
}

bool sorted_exposure(const AccountStateSnapshot& snapshot) {
  for (std::size_t index = 1; index < snapshot.exposure.size(); ++index) {
    if (snapshot.exposure[index - 1].asset >= snapshot.exposure[index].asset)
      return false;
  }
  return true;
}

bool sorted_open_orders(const AccountStateSnapshot& snapshot) {
  for (std::size_t index = 1; index < snapshot.open_orders.size(); ++index) {
    if (snapshot.open_orders[index - 1].client_order >=
        snapshot.open_orders[index].client_order)
      return false;
  }
  for (std::size_t left = 0; left < snapshot.open_orders.size(); ++left) {
    for (std::size_t right = left + 1; right < snapshot.open_orders.size();
         ++right) {
      if (snapshot.open_orders[left].exchange_order_id ==
          snapshot.open_orders[right].exchange_order_id)
        return false;
    }
  }
  return true;
}

bool sorted_reservations(const AccountStateSnapshot& snapshot) {
  for (std::size_t index = 1;
       index < snapshot.indeterminate_submissions.size(); ++index) {
    if (snapshot.indeterminate_submissions[index - 1].reservation_id >=
        snapshot.indeterminate_submissions[index].reservation_id)
      return false;
  }
  return true;
}

bool validate_snapshot_data(const AccountStateSnapshot& snapshot) {
  if (!sorted_positions(snapshot) || !sorted_balances(snapshot) ||
      !sorted_exposure(snapshot) || !sorted_open_orders(snapshot) ||
      !sorted_reservations(snapshot))
    return false;

  for (const auto& balance : snapshot.balances) {
    risk::DecimalUnits accounted = balance.hold.units;
    if (!add_exact(accounted, balance.available.units) ||
        accounted != balance.total.units)
      return false;
  }

  if ((snapshot.margin.account_value.sign() == risk::DecimalSign::negative &&
       snapshot.margin.withdrawable.units != 0) ||
      (snapshot.margin.account_value.sign() != risk::DecimalSign::negative &&
       snapshot.margin.withdrawable >
           snapshot.margin.account_value.magnitude()))
    return false;

  risk::NotionalUnits account_exposure{};
  for (const auto& exposure : snapshot.exposure) {
    risk::NotionalUnits components = exposure.position_reference_notional;
    if (!add_exact(components, exposure.open_order_reference_notional) ||
        !add_exact(components,
                   exposure.unknown_submission_reference_notional) ||
        components != exposure.total_reference_notional ||
        !add_exact(account_exposure, exposure.total_reference_notional))
      return false;

    risk::NotionalUnits open_orders{};
    for (const auto& order : snapshot.open_orders) {
      if (order.asset == exposure.asset &&
          !add_exact(open_orders, order.reserved_reference_notional))
        return false;
    }
    if (open_orders != exposure.open_order_reference_notional) return false;

    risk::NotionalUnits unknown_submissions{};
    for (const auto& reservation : snapshot.indeterminate_submissions) {
      if (reservation.asset == exposure.asset &&
          !add_exact(unknown_submissions,
                     reservation.reserved_reference_notional))
        return false;
    }
    if (unknown_submissions !=
        exposure.unknown_submission_reference_notional)
      return false;
  }
  if (account_exposure != snapshot.margin.total_reference_exposure)
    return false;

  for (const auto& position : snapshot.positions) {
    if (exposure_for(snapshot, position.asset) == nullptr) return false;
  }
  for (const auto& order : snapshot.open_orders) {
    if (order.remaining_quantity.is_zero() ||
        order.reserved_reference_notional == 0 ||
        exposure_for(snapshot, order.asset) == nullptr)
      return false;
  }
  for (const auto& reservation : snapshot.indeterminate_submissions) {
    if (reservation.maximum_quantity.is_zero() ||
        reservation.reserved_reference_notional == 0 ||
        exposure_for(snapshot, reservation.asset) == nullptr)
      return false;
    for (const auto& order : snapshot.open_orders) {
      if (order.client_order == reservation.client_order) return false;
    }
  }
  return true;
}

bool retain_indeterminate(
    const AccountStateSnapshot& prior, AccountStateSnapshot& incoming) {
  for (const auto& retained : prior.indeterminate_submissions) {
    const auto found = std::find_if(
        incoming.indeterminate_submissions.begin(),
        incoming.indeterminate_submissions.end(),
        [&retained](const IndeterminateSubmissionReservation& candidate) {
          return candidate.reservation_id == retained.reservation_id;
        });
    if (found != incoming.indeterminate_submissions.end()) {
      if (*found != retained) return false;
      continue;
    }

    incoming.indeterminate_submissions.push_back(retained);
    AccountAssetExposure* exposure = exposure_for(incoming, retained.asset);
    if (exposure == nullptr) {
      incoming.exposure.push_back(AccountAssetExposure{
          retained.asset, {}, {}, retained.reserved_reference_notional,
          retained.reserved_reference_notional});
    } else {
      if (!add_exact(exposure->unknown_submission_reference_notional,
                     retained.reserved_reference_notional) ||
          !add_exact(exposure->total_reference_notional,
                     retained.reserved_reference_notional))
        return false;
    }
    if (!add_exact(incoming.margin.total_reference_exposure,
                   retained.reserved_reference_notional))
      return false;
  }
  std::sort(incoming.indeterminate_submissions.begin(),
            incoming.indeterminate_submissions.end(),
            [](const IndeterminateSubmissionReservation& left,
               const IndeterminateSubmissionReservation& right) {
              return left.reservation_id < right.reservation_id;
            });
  std::sort(incoming.exposure.begin(), incoming.exposure.end(),
            [](const AccountAssetExposure& left,
               const AccountAssetExposure& right) {
              return left.asset < right.asset;
            });
  return true;
}

}  // namespace
AccountStateProjection::AccountStateProjection(
    std::string expected_account,
    std::chrono::steady_clock::duration maximum_age)
    : expected_account_(std::move(expected_account)),
      maximum_age_(maximum_age) {}

std::expected<AccountStateApplyDisposition, AccountStateProjectionError>
AccountStateProjection::apply(AccountStateSnapshot snapshot,
                              std::chrono::steady_clock::time_point now) {
  if (snapshot.account != expected_account_ || expected_account_.empty())
    return std::unexpected(AccountStateProjectionError::account_mismatch);
  if (snapshot.fetched_at > now)
    return std::unexpected(AccountStateProjectionError::future_snapshot);
  if (maximum_age_ <= std::chrono::steady_clock::duration::zero() ||
      now - snapshot.fetched_at > maximum_age_)
    return std::unexpected(AccountStateProjectionError::stale_snapshot);
  if (!snapshot.coverage.complete())
    return std::unexpected(AccountStateProjectionError::incomplete_snapshot);
  if (snapshot.snapshot_generation == 0 || snapshot.exchange_watermark == 0)
    return std::unexpected(AccountStateProjectionError::contradictory_data);

  if (current_) {
    if (snapshot.snapshot_generation < current_->snapshot_generation ||
        snapshot.exchange_watermark < current_->exchange_watermark)
      return std::unexpected(AccountStateProjectionError::out_of_order);
    if (!validate_snapshot_data(snapshot))
      return std::unexpected(AccountStateProjectionError::contradictory_data);
    if (!retain_indeterminate(*current_, snapshot) ||
        !validate_snapshot_data(snapshot))
      return std::unexpected(AccountStateProjectionError::contradictory_data);

    if (snapshot.snapshot_generation == current_->snapshot_generation) {
      if (snapshot == *current_)
        return AccountStateApplyDisposition::idempotent;
      return std::unexpected(AccountStateProjectionError::contradictory_data);
    }
    if (snapshot.fetched_at <= current_->fetched_at)
      return std::unexpected(AccountStateProjectionError::out_of_order);
  } else if (!validate_snapshot_data(snapshot)) {
    return std::unexpected(AccountStateProjectionError::contradictory_data);
  }

  current_ = std::move(snapshot);
  return AccountStateApplyDisposition::applied;
}

std::expected<std::reference_wrapper<const AccountStateSnapshot>,
              AccountStateProjectionError>
AccountStateProjection::current(
    std::chrono::steady_clock::time_point now) const noexcept {
  if (!current_)
    return std::unexpected(AccountStateProjectionError::unavailable);
  if (now < current_->fetched_at)
    return std::unexpected(AccountStateProjectionError::future_snapshot);
  if (maximum_age_ <= std::chrono::steady_clock::duration::zero() ||
      now - current_->fetched_at > maximum_age_)
    return std::unexpected(AccountStateProjectionError::stale_snapshot);
  return std::cref(*current_);
}

bool AccountStateProjection::ready(
    std::chrono::steady_clock::time_point now) const noexcept {
  return current(now).has_value();
}

AccountStateService::AccountStateService(InfoPost info_post)
    : info_post_(std::move(info_post)) {}

PerpStateResult AccountStateService::parse_clearinghouse_state(std::string_view body) {
  JsonValue root;
  if (!document(body, root) || body[root.begin] != '{')
    return std::unexpected(malformed("clearinghouseState"));
  return parse_perp_value(root, "clearinghouseState");
}

SpotStateResult AccountStateService::parse_spot_clearinghouse_state(std::string_view body) {
  JsonValue root;
  if (!document(body, root) || body[root.begin] != '{')
    return std::unexpected(malformed("spotClearinghouseState"));
  return parse_spot_value(root, "spotClearinghouseState");
}

AccountStateResult AccountStateService::parse_web_data2(std::string_view body) {
  JsonValue root;
  if (!document(body, root) || body[root.begin] != '{')
    return std::unexpected(malformed("webData2"));
  JsonValue perp;
  Lookup status = field(root, "clearinghouseState", perp);
  if (status != Lookup::found)
    return std::unexpected(field_error(status, "clearinghouseState", "webData2"));
  const PerpStateResult perp_result = parse_perp_value(perp, "webData2");
  if (!perp_result) return std::unexpected(perp_result.error());
  JsonValue spot;
  status = field(root, "spotState", spot);
  if (status == Lookup::missing) status = field(root, "spotClearinghouseState", spot);
  if (status == Lookup::missing) {
    // A few API versions put balances directly in the composite object.
    JsonValue balances;
    if (field(root, "balances", balances) == Lookup::found) spot = root;
    else return std::unexpected(field_error(status, "spotState", "webData2"));
  } else if (status != Lookup::found) {
    return std::unexpected(field_error(status, "spotState", "webData2"));
  }
  const SpotStateResult spot_result = parse_spot_value(spot, "webData2");
  if (!spot_result) return std::unexpected(spot_result.error());
  return UnifiedSnapshot{*spot_result, perp_result->account_value,
                         perp_result->withdrawable};
}

AccountStateResult AccountStateService::query(std::string_view user) const {
  return query_web_data2(user);
}

AccountStateResult AccountStateService::query_web_data2(std::string_view user) const {
  if (user.empty())
    return std::unexpected(error(AccountStateErrorCode::invalid_user,
                                 "user must not be empty", "webData2"));
  if (!info_post_)
    return std::unexpected(error(AccountStateErrorCode::callback_unavailable,
                                 "info-post callback is not set", "webData2"));
  try {
    return parse_web_data2(info_post_(request_body("webData2", user)));
  } catch (const std::exception& exception) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 exception.what(), "webData2"));
  } catch (...) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 "info-post callback failed", "webData2"));
  }
}

PerpStateResult AccountStateService::query_clearinghouse_state(std::string_view user) const {
  if (user.empty())
    return std::unexpected(error(AccountStateErrorCode::invalid_user,
                                 "user must not be empty", "clearinghouseState"));
  if (!info_post_)
    return std::unexpected(error(AccountStateErrorCode::callback_unavailable,
                                 "info-post callback is not set", "clearinghouseState"));
  try {
    return parse_clearinghouse_state(info_post_(request_body("clearinghouseState", user)));
  } catch (const std::exception& exception) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 exception.what(), "clearinghouseState"));
  } catch (...) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 "info-post callback failed", "clearinghouseState"));
  }
}

SpotStateResult AccountStateService::query_spot_clearinghouse_state(std::string_view user) const {
  if (user.empty())
    return std::unexpected(error(AccountStateErrorCode::invalid_user,
                                 "user must not be empty", "spotClearinghouseState"));
  if (!info_post_)
    return std::unexpected(error(AccountStateErrorCode::callback_unavailable,
                                 "info-post callback is not set", "spotClearinghouseState"));
  try {
    return parse_spot_clearinghouse_state(
        info_post_(request_body("spotClearinghouseState", user)));
  } catch (const std::exception& exception) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 exception.what(), "spotClearinghouseState"));
  } catch (...) {
    return std::unexpected(error(AccountStateErrorCode::callback_failure,
                                 "info-post callback failed", "spotClearinghouseState"));
  }
}

}  // namespace hyperliquid
