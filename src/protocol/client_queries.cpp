#include "client_queries.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace hyperliquid {
namespace {

struct JsonSlice {
  std::string_view text;
  std::size_t begin{0};
  std::size_t end{0};
};

void skip_space(std::string_view text, std::size_t& pos) noexcept {
  while (pos < text.size()) {
    const char c = text[pos];
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return;
    ++pos;
  }
}

bool skip_string(std::string_view text, std::size_t& pos) noexcept {
  if (pos >= text.size() || text[pos] != '"') return false;
  ++pos;
  while (pos < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[pos++]);
    if (c == '"') return true;
    if (c < 0x20U) return false;
    if (c != '\\') continue;
    if (pos >= text.size()) return false;
    const char escaped = text[pos++];
    if (escaped != 'u') {
      if (escaped != '"' && escaped != '\\' && escaped != '/' &&
          escaped != 'b' && escaped != 'f' && escaped != 'n' &&
          escaped != 'r' && escaped != 't')
        return false;
      continue;
    }
    if (pos + 4 > text.size()) return false;
    for (std::size_t i = 0; i != 4; ++i) {
      const char h = text[pos++];
      const bool hex = (h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                       (h >= 'A' && h <= 'F');
      if (!hex) return false;
    }
  }
  return false;
}

bool skip_number(std::string_view text, std::size_t& pos) noexcept {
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

bool skip_value(std::string_view text, std::size_t& pos) noexcept {
  skip_space(text, pos);
  if (pos >= text.size()) return false;
  if (text[pos] == '"') return skip_string(text, pos);
  if (text[pos] == '{') {
    ++pos;
    skip_space(text, pos);
    if (pos < text.size() && text[pos] == '}') {
      ++pos;
      return true;
    }
    while (pos < text.size()) {
      if (!skip_string(text, pos)) return false;
      skip_space(text, pos);
      if (pos >= text.size() || text[pos++] != ':') return false;
      if (!skip_value(text, pos)) return false;
      skip_space(text, pos);
      if (pos >= text.size()) return false;
      if (text[pos] == '}') {
        ++pos;
        return true;
      }
      if (text[pos++] != ',') return false;
      skip_space(text, pos);
    }
    return false;
  }
  if (text[pos] == '[') {
    ++pos;
    skip_space(text, pos);
    if (pos < text.size() && text[pos] == ']') {
      ++pos;
      return true;
    }
    while (pos < text.size()) {
      if (!skip_value(text, pos)) return false;
      skip_space(text, pos);
      if (pos >= text.size()) return false;
      if (text[pos] == ']') {
        ++pos;
        return true;
      }
      if (text[pos++] != ',') return false;
      skip_space(text, pos);
    }
    return false;
  }
  if (text.substr(pos, 4) == "true") {
    pos += 4;
    return true;
  }
  if (text.substr(pos, 5) == "false") {
    pos += 5;
    return true;
  }
  if (text.substr(pos, 4) == "null") {
    pos += 4;
    return true;
  }
  return skip_number(text, pos);
}

bool valid_document(std::string_view text, JsonSlice* root = nullptr) noexcept {
  std::size_t pos = 0;
  skip_space(text, pos);
  const std::size_t begin = pos;
  if (!skip_value(text, pos)) return false;
  const std::size_t end = pos;
  skip_space(text, pos);
  if (pos != text.size()) return false;
  if (root != nullptr) *root = JsonSlice{text, begin, end};
  return true;
}

std::optional<std::string_view> top_field(std::string_view text,
                                           std::string_view wanted) noexcept {
  JsonSlice root;
  if (!valid_document(text, &root) || root.begin >= root.end ||
      text[root.begin] != '{')
    return std::nullopt;
  std::size_t pos = root.begin + 1;
  skip_space(text, pos);
  if (pos < root.end && text[pos] == '}') return std::nullopt;
  while (pos < root.end - 1) {
    const std::size_t key_begin = pos;
    if (!skip_string(text, pos)) return std::nullopt;
    const std::size_t key_end = pos;
    skip_space(text, pos);
    if (pos >= root.end || text[pos++] != ':') return std::nullopt;
    skip_space(text, pos);
    const std::size_t value_begin = pos;
    if (!skip_value(text, pos) || pos > root.end) return std::nullopt;
    bool key_matches = false;
    if (key_end > key_begin + 1) {
      // Query keys are ASCII and therefore need no general UTF-16 decoding.
      key_matches = text.substr(key_begin + 1, key_end - key_begin - 2) == wanted;
    }
    if (key_matches) return text.substr(value_begin, pos - value_begin);
    skip_space(text, pos);
    if (pos >= root.end) return std::nullopt;
    if (text[pos] == '}') return std::nullopt;
    if (text[pos++] != ',') return std::nullopt;
    skip_space(text, pos);
  }
  return std::nullopt;
}

std::optional<std::string> json_string(std::string_view value) {
  if (value.size() < 2 || value.front() != '"' || value.back() != '"')
    return std::nullopt;
  std::string output;
  output.reserve(value.size() - 2);
  std::size_t pos = 0;
  if (!skip_string(value, pos) || pos != value.size()) return std::nullopt;
  for (pos = 1; pos + 1 < value.size(); ++pos) {
    const char c = value[pos];
    if (c != '\\') {
      output.push_back(c);
      continue;
    }
    if (++pos + 1 >= value.size()) return std::nullopt;
    switch (value[pos]) {
      case '"': output.push_back('"'); break;
      case '\\': output.push_back('\\'); break;
      case '/': output.push_back('/'); break;
      case 'b': output.push_back('\b'); break;
      case 'f': output.push_back('\f'); break;
      case 'n': output.push_back('\n'); break;
      case 'r': output.push_back('\r'); break;
      case 't': output.push_back('\t'); break;
      case 'u':
        if (pos + 4 >= value.size()) return std::nullopt;
        pos += 4;
        output.push_back('?');
        break;
      default: return std::nullopt;
    }
  }
  return output;
}

std::string trim_json(std::string_view value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && (value[begin] == ' ' || value[begin] == '\t' ||
                         value[begin] == '\r' || value[begin] == '\n'))
    ++begin;
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' ||
                         value[end - 1] == '\r' || value[end - 1] == '\n'))
    --end;
  return std::string{value.substr(begin, end - begin)};
}

std::string escape_json(std::string_view value) {
  std::string output;
  output.reserve(value.size() + 2);
  output.push_back('"');
  constexpr char hex[] = "0123456789abcdef";
  for (const unsigned char c : value) {
    switch (c) {
      case '"': output += "\\\""; break;
      case '\\': output += "\\\\"; break;
      case '\b': output += "\\b"; break;
      case '\f': output += "\\f"; break;
      case '\n': output += "\\n"; break;
      case '\r': output += "\\r"; break;
      case '\t': output += "\\t"; break;
      default:
        if (c < 0x20U) {
          output += "\\u00";
          output.push_back(hex[c >> 4U]);
          output.push_back(hex[c & 0x0fU]);
        } else {
          output.push_back(static_cast<char>(c));
        }
    }
  }
  output.push_back('"');
  return output;
}

bool valid_user(std::string_view user) noexcept {
  if (user.empty() || user.size() > 128) return false;
  for (const unsigned char c : user) {
    if (c < 0x21U || c == '"' || c == '\\') return false;
  }
  return true;
}

std::string account_error_name(AccountStateErrorCode code) {
  switch (code) {
    case AccountStateErrorCode::invalid_user: return "invalid_user";
    case AccountStateErrorCode::callback_unavailable: return "callback_unavailable";
    case AccountStateErrorCode::callback_failure: return "upstream_error";
    case AccountStateErrorCode::malformed_response: return "malformed_response";
    case AccountStateErrorCode::missing_field: return "missing_field";
    case AccountStateErrorCode::invalid_number: return "invalid_number";
  }
  return "query_error";
}

std::string error_response(std::string_view code, std::string_view message = {}) {
  std::string output = "{\"ok\":false,\"error\":";
  output += escape_json(code);
  if (!message.empty()) {
    output += ",\"message\":";
    output += escape_json(message);
  }
  output += '}';
  return output;
}

std::string account_error_response(const AccountStateError& error) {
  std::string output = "{\"ok\":false,\"error\":";
  output += escape_json(account_error_name(error.code));
  output += ",\"message\":";
  output += escape_json(error.message);
  output += ",\"endpoint\":";
  output += escape_json(error.endpoint);
  output += '}';
  return output;
}

std::string request_body(std::string_view type, std::string_view user) {
  std::string output;
  output.reserve(type.size() + user.size() + 24);
  output = "{\"type\":\"";
  output += type;
  output += "\",\"user\":";
  output += escape_json(user);
  output += '}';
  return output;
}

bool upstream_error(std::string_view body) {
  const auto status = top_field(body, "status");
  if (status.has_value()) {
    const auto value = json_string(*status);
    if (value.has_value() && (*value == "err" || *value == "error")) return true;
  }
  const auto type = top_field(body, "type");
  if (type.has_value()) {
    const auto value = json_string(*type);
    if (value.has_value() && (*value == "error" || *value == "err")) return true;
  }
  return top_field(body, "error").has_value();
}

std::string format_amount(long double value) {
  if (!std::isfinite(value)) return "0";
  if (std::abs(value) < std::numeric_limits<long double>::epsilon()) value = 0.0L;
  std::ostringstream stream;
  stream << std::setprecision(std::numeric_limits<long double>::max_digits10)
         << std::defaultfloat << value;
  std::string output = stream.str();
  const std::size_t exponent = output.find_first_of("eE");
  const std::size_t finish = exponent == std::string::npos ? output.size() : exponent;
  const std::size_t dot = output.find('.', 0);
  if (dot != std::string::npos && dot < finish) {
    std::size_t end = finish;
    while (end > dot + 1 && output[end - 1] == '0') --end;
    if (end == dot + 1) --end;
    output.erase(end, finish - end);
  }
  if (output == "-0") output = "0";
  return output;
}

std::string callback_body(const ClientQueryHandlers::InfoPost& callback,
                          std::string_view type, std::string_view user,
                          std::string& error) {
  if (!callback) {
    error = "callback_unavailable";
    return {};
  }
  try {
    std::string body = callback(request_body(type, user));
    if (body.empty()) {
      error = "upstream_invalid_response";
      return {};
    }
    if (!valid_document(body)) {
      error = "upstream_invalid_response";
      return {};
    }
    return body;
  } catch (const std::exception&) {
    error = "upstream_error";
    return {};
  } catch (...) {
    error = "upstream_error";
    return {};
  }
}

}  // namespace

ClientQueryHandlers::ClientQueryHandlers(InfoPost info_post)
    : info_post_(std::move(info_post)) {}

std::string ClientQueryHandlers::balances(std::string_view user) const {
  if (!valid_user(user)) return error_response("invalid_user", "user is invalid");
  std::string callback_error;
  const std::string body = callback_body(info_post_, "webData2", user,
                                         callback_error);
  if (body.empty()) return error_response(callback_error, callback_error == "callback_unavailable"
                                                        ? "info-post callback is not set"
                                                        : "info-post callback failed");
  if (upstream_error(body)) return trim_json(body);

  const AccountStateResult state = AccountStateService::parse_web_data2(body);
  if (!state) return account_error_response(state.error());
  std::string output = "{\"ok\":true,\"spot_usdc\":{\"total\":";
  output += escape_json(format_amount(state->spot_usdc.total));
  output += ",\"hold\":";
  output += escape_json(format_amount(state->spot_usdc.hold));
  output += ",\"available\":";
  output += escape_json(format_amount(state->spot_usdc.available));
  output += "},\"perp_margin\":{\"account_value\":";
  output += escape_json(format_amount(state->perp_account_value));
  output += ",\"withdrawable\":";
  output += escape_json(format_amount(state->perp_withdrawable));
  output += "}}";
  return output;
}

std::string ClientQueryHandlers::positions(std::string_view user) const {
  if (!valid_user(user)) return error_response("invalid_user", "user is invalid");
  std::string callback_error;
  const std::string body = callback_body(info_post_, "clearinghouseState", user,
                                         callback_error);
  if (body.empty()) return error_response(callback_error, callback_error == "callback_unavailable"
                                                        ? "info-post callback is not set"
                                                        : "info-post callback failed");
  if (upstream_error(body)) return trim_json(body);
  const auto positions_value = top_field(body, "assetPositions");
  if (!positions_value.has_value() || positions_value->front() != '[')
    return error_response("upstream_invalid_response", "missing field: assetPositions");
  std::string output = "{\"ok\":true,\"positions\":";
  output += trim_json(*positions_value);
  output += '}';
  return output;
}

std::string ClientQueryHandlers::open_orders(std::string_view user) const {
  if (!valid_user(user)) return error_response("invalid_user", "user is invalid");
  std::string callback_error;
  const std::string body = callback_body(info_post_, "frontendOpenOrders", user,
                                         callback_error);
  if (body.empty()) return error_response(callback_error, callback_error == "callback_unavailable"
                                                        ? "info-post callback is not set"
                                                        : "info-post callback failed");
  if (upstream_error(body)) return trim_json(body);
  JsonSlice root;
  if (!valid_document(body, &root) || root.begin >= root.end || body[root.begin] != '[')
    return error_response("upstream_invalid_response", "open orders response must be an array");
  std::string output = "{\"ok\":true,\"open_orders\":";
  output += trim_json(body);
  output += '}';
  return output;
}

std::string ClientQueryHandlers::handle(std::string_view request) const {
  JsonSlice root;
  if (!valid_document(request, &root) || root.begin >= root.end ||
      request[root.begin] != '{')
    return error_response("malformed_json");
  const auto op_value = top_field(request, "op");
  const auto user_value = top_field(request, "user");
  if (!op_value.has_value()) return error_response("missing_op");
  const auto op = json_string(*op_value);
  if (!op.has_value()) return error_response("invalid_op");
  if (!user_value.has_value()) return error_response("invalid_user", "user is invalid");
  const auto user = json_string(*user_value);
  if (!user.has_value()) return error_response("invalid_user", "user is invalid");
  if (*op == "balances") return balances(*user);
  if (*op == "positions") return positions(*user);
  if (*op == "open_orders") return open_orders(*user);
  return error_response("unknown_query");
}

}  // namespace hyperliquid
