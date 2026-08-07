#include "hyperliquid_ws.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>

#include <openssl/sha.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <expected>
#include <limits>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <type_traits>
#include <vector>

namespace hyperliquid {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using WsStream = websocket::stream<asio::ssl::stream<tcp::socket>>;

constexpr std::size_t kIdentifierBytes = 128U;
constexpr std::size_t kTokenBytes = 64U;
constexpr std::size_t kMaxJsonMembers = 32U;
constexpr std::size_t kIdProbeBytes = 1024U;
constexpr auto kMinimumTombstoneRetention = std::chrono::minutes{15};


[[nodiscard]] OutcomeReason reason_for(FailureCategory category) noexcept {
  switch (category) {
    case FailureCategory::timeout:
      return OutcomeReason::response_timeout;
    case FailureCategory::dns:
      return OutcomeReason::dns_failure;
    case FailureCategory::tcp:
      return OutcomeReason::tcp_failure;
    case FailureCategory::tls:
      return OutcomeReason::tls_failure;
    case FailureCategory::websocket:
      return OutcomeReason::websocket_failure;
    case FailureCategory::shutdown:
      return OutcomeReason::gateway_shutdown;
    case FailureCategory::capacity:
      return OutcomeReason::gateway_capacity;
    default:
      return OutcomeReason::internal_error;
  }
}


void skip_whitespace(std::string_view text, std::size_t& cursor) noexcept {
  while (cursor < text.size()) {
    const char value = text[cursor];
    if (value != ' ' && value != '\t' && value != '\n' && value != '\r') return;
    ++cursor;
  }
}

[[nodiscard]] bool skip_string(std::string_view text,
                               std::size_t& cursor) noexcept {
  if (cursor >= text.size() || text[cursor] != '"') return false;
  ++cursor;
  while (cursor < text.size()) {
    const unsigned char value = static_cast<unsigned char>(text[cursor++]);
    if (value < 0x20U) return false;
    if (value == static_cast<unsigned char>('"')) return true;
    if (value != static_cast<unsigned char>('\\')) continue;
    if (cursor >= text.size()) return false;
    const char escaped = text[cursor++];
    if (escaped == 'u') {
      for (std::size_t count = 0; count < 4U; ++count) {
        if (cursor >= text.size()) return false;
        const char digit = text[cursor++];
        if (!((digit >= '0' && digit <= '9') ||
              (digit >= 'a' && digit <= 'f') ||
              (digit >= 'A' && digit <= 'F'))) {
          return false;
        }
      }
    } else if (escaped != '"' && escaped != '\\' && escaped != '/' &&
               escaped != 'b' && escaped != 'f' && escaped != 'n' &&
               escaped != 'r' && escaped != 't') {
      return false;
    }
  }
  return false;
}

[[nodiscard]] bool skip_value(std::string_view text, std::size_t& cursor,
                              std::size_t depth = 0U) noexcept {
  if (cursor >= text.size() || depth > 32U) return false;
  if (text[cursor] == '"') return skip_string(text, cursor);
  if (text[cursor] == '{') {
    ++cursor;
    skip_whitespace(text, cursor);
    if (cursor < text.size() && text[cursor] == '}') {
      ++cursor;
      return true;
    }
    for (;;) {
      if (!skip_string(text, cursor)) return false;
      skip_whitespace(text, cursor);
      if (cursor >= text.size() || text[cursor++] != ':') return false;
      skip_whitespace(text, cursor);
      if (!skip_value(text, cursor, depth + 1U)) return false;
      skip_whitespace(text, cursor);
      if (cursor >= text.size()) return false;
      if (text[cursor] == '}') {
        ++cursor;
        return true;
      }
      if (text[cursor++] != ',') return false;
      skip_whitespace(text, cursor);
    }
  }
  if (text[cursor] == '[') {
    ++cursor;
    skip_whitespace(text, cursor);
    if (cursor < text.size() && text[cursor] == ']') {
      ++cursor;
      return true;
    }
    for (;;) {
      if (!skip_value(text, cursor, depth + 1U)) return false;
      skip_whitespace(text, cursor);
      if (cursor >= text.size()) return false;
      if (text[cursor] == ']') {
        ++cursor;
        return true;
      }
      if (text[cursor++] != ',') return false;
      skip_whitespace(text, cursor);
    }
  }
  for (const std::string_view literal : {"true", "false", "null"}) {
    if (text.substr(cursor, literal.size()) == literal) {
      cursor += literal.size();
      return true;
    }
  }
  const std::size_t begin = cursor;
  if (text[cursor] == '-') ++cursor;
  if (cursor >= text.size()) return false;
  if (text[cursor] == '0') {
    ++cursor;
    if (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9')
      return false;
  } else {
    if (text[cursor] < '1' || text[cursor] > '9') return false;
    while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9')
      ++cursor;
  }
  if (cursor < text.size() && text[cursor] == '.') {
    ++cursor;
    const std::size_t fraction = cursor;
    while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9')
      ++cursor;
    if (cursor == fraction) return false;
  }
  if (cursor < text.size() &&
      (text[cursor] == 'e' || text[cursor] == 'E')) {
    ++cursor;
    if (cursor < text.size() &&
        (text[cursor] == '+' || text[cursor] == '-'))
      ++cursor;
    const std::size_t exponent = cursor;
    while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9')
      ++cursor;
    if (cursor == exponent) return false;
  }
  return cursor != begin;
}

struct JsonMember {
  std::string_view key;
  std::string_view value;
};

[[nodiscard]] std::expected<std::vector<JsonMember>, OutcomeReason>
parse_object(std::string_view text) {
  std::size_t cursor = 0U;
  skip_whitespace(text, cursor);
  if (cursor >= text.size() || text[cursor++] != '{') {
    return std::unexpected(OutcomeReason::malformed_json);
  }
  std::vector<JsonMember> members;
  members.reserve(12U);
  skip_whitespace(text, cursor);
  if (cursor < text.size() && text[cursor] == '}') {
    ++cursor;
    skip_whitespace(text, cursor);
    if (cursor != text.size())
      return std::unexpected(OutcomeReason::malformed_json);
    return members;
  }
  while (cursor < text.size()) {
    if (members.size() == kMaxJsonMembers)
      return std::unexpected(OutcomeReason::malformed_json);
    if (text[cursor] != '"')
      return std::unexpected(OutcomeReason::malformed_json);
    const std::size_t key_begin = ++cursor;
    while (cursor < text.size() && text[cursor] != '"') {
      const unsigned char value = static_cast<unsigned char>(text[cursor]);
      if (value < 0x20U || text[cursor] == '\\')
        return std::unexpected(OutcomeReason::malformed_json);
      ++cursor;
    }
    if (cursor >= text.size())
      return std::unexpected(OutcomeReason::malformed_json);
    const std::string_view key = text.substr(key_begin, cursor - key_begin);
    ++cursor;
    skip_whitespace(text, cursor);
    if (cursor >= text.size() || text[cursor++] != ':')
      return std::unexpected(OutcomeReason::malformed_json);
    skip_whitespace(text, cursor);
    const std::size_t value_begin = cursor;
    if (!skip_value(text, cursor))
      return std::unexpected(OutcomeReason::malformed_json);
    const std::string_view value = text.substr(value_begin, cursor - value_begin);
    if (std::ranges::any_of(members,
                            [key](const JsonMember& member) {
                              return member.key == key;
                            })) {
      return std::unexpected(OutcomeReason::malformed_json);
    }
    members.push_back(JsonMember{key, value});
    skip_whitespace(text, cursor);
    if (cursor >= text.size())
      return std::unexpected(OutcomeReason::malformed_json);
    if (text[cursor] == '}') {
      ++cursor;
      skip_whitespace(text, cursor);
      if (cursor != text.size())
        return std::unexpected(OutcomeReason::malformed_json);
      return members;
    }
    if (text[cursor++] != ',')
      return std::unexpected(OutcomeReason::malformed_json);
    skip_whitespace(text, cursor);
  }
  return std::unexpected(OutcomeReason::malformed_json);
}

[[nodiscard]] const JsonMember* find_member(
    const std::vector<JsonMember>& members, std::string_view key) noexcept {
  const auto found = std::ranges::find(members, key, &JsonMember::key);
  return found == members.end() ? nullptr : &*found;
}

[[nodiscard]] std::optional<std::uint16_t> decode_hex_quad(
    std::string_view token, std::size_t offset) noexcept {
  if (offset + 4U > token.size()) return std::nullopt;
  std::uint16_t value = 0U;
  for (std::size_t index = 0U; index < 4U; ++index) {
    const char digit = token[offset + index];
    std::uint16_t nibble{};
    if (digit >= '0' && digit <= '9') {
      nibble = static_cast<std::uint16_t>(digit - '0');
    } else if (digit >= 'a' && digit <= 'f') {
      nibble = static_cast<std::uint16_t>(digit - 'a' + 10);
    } else if (digit >= 'A' && digit <= 'F') {
      nibble = static_cast<std::uint16_t>(digit - 'A' + 10);
    } else {
      return std::nullopt;
    }
    value = static_cast<std::uint16_t>((value << 4U) | nibble);
  }
  return value;
}

[[nodiscard]] bool append_utf8(std::string& output, std::uint32_t scalar,
                               std::size_t maximum) {
  std::array<char, 4U> encoded{};
  std::size_t size{};
  if (scalar <= 0x7FU) {
    encoded[0] = static_cast<char>(scalar);
    size = 1U;
  } else if (scalar <= 0x7FFU) {
    encoded[0] = static_cast<char>(0xC0U | (scalar >> 6U));
    encoded[1] = static_cast<char>(0x80U | (scalar & 0x3FU));
    size = 2U;
  } else if (scalar <= 0xFFFFU && (scalar < 0xD800U || scalar > 0xDFFFU)) {
    encoded[0] = static_cast<char>(0xE0U | (scalar >> 12U));
    encoded[1] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
    encoded[2] = static_cast<char>(0x80U | (scalar & 0x3FU));
    size = 3U;
  } else if (scalar >= 0x10000U && scalar <= 0x10FFFFU) {
    encoded[0] = static_cast<char>(0xF0U | (scalar >> 18U));
    encoded[1] = static_cast<char>(0x80U | ((scalar >> 12U) & 0x3FU));
    encoded[2] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
    encoded[3] = static_cast<char>(0x80U | (scalar & 0x3FU));
    size = 4U;
  } else {
    return false;
  }
  if (size > maximum - std::min(maximum, output.size())) return false;
  output.append(encoded.data(), size);
  return true;
}

[[nodiscard]] std::expected<std::string, OutcomeReason> decode_string(
    std::string_view token, std::size_t maximum) {
  if (token.size() < 2U || token.front() != '"' || token.back() != '"')
    return std::unexpected(OutcomeReason::malformed_json);
  std::string result;
  result.reserve(std::min(maximum, token.size() - 2U));
  std::size_t cursor = 1U;
  while (cursor + 1U < token.size()) {
    const unsigned char first = static_cast<unsigned char>(token[cursor++]);
    if (first < 0x20U || first == static_cast<unsigned char>('"'))
      return std::unexpected(OutcomeReason::malformed_json);
    if (first == static_cast<unsigned char>('\\')) {
      if (cursor + 1U >= token.size())
        return std::unexpected(OutcomeReason::malformed_json);
      const char escaped = token[cursor++];
      std::uint32_t scalar{};
      switch (escaped) {
        case '"':
        case '\\':
        case '/':
          scalar = static_cast<unsigned char>(escaped);
          break;
        case 'b':
          scalar = '\b';
          break;
        case 'f':
          scalar = '\f';
          break;
        case 'n':
          scalar = '\n';
          break;
        case 'r':
          scalar = '\r';
          break;
        case 't':
          scalar = '\t';
          break;
        case 'u': {
          const auto first_quad = decode_hex_quad(token, cursor);
          if (!first_quad)
            return std::unexpected(OutcomeReason::malformed_json);
          cursor += 4U;
          scalar = *first_quad;
          if (scalar >= 0xD800U && scalar <= 0xDBFFU) {
            if (cursor + 6U > token.size() || token[cursor] != '\\' ||
                token[cursor + 1U] != 'u') {
              return std::unexpected(OutcomeReason::invalid_identifier);
            }
            const auto second_quad = decode_hex_quad(token, cursor + 2U);
            if (!second_quad || *second_quad < 0xDC00U ||
                *second_quad > 0xDFFFU) {
              return std::unexpected(OutcomeReason::invalid_identifier);
            }
            cursor += 6U;
            scalar = 0x10000U +
                     ((scalar - 0xD800U) << 10U) +
                     (static_cast<std::uint32_t>(*second_quad) - 0xDC00U);
          } else if (scalar >= 0xDC00U && scalar <= 0xDFFFU) {
            return std::unexpected(OutcomeReason::invalid_identifier);
          }
          break;
        }
        default:
          return std::unexpected(OutcomeReason::malformed_json);
      }
      if (!append_utf8(result, scalar, maximum))
        return std::unexpected(OutcomeReason::invalid_identifier);
      continue;
    }

    std::uint32_t scalar = first;
    std::size_t continuation_count = 0U;
    std::uint32_t minimum = 0U;
    if (first >= 0xC2U && first <= 0xDFU) {
      scalar &= 0x1FU;
      continuation_count = 1U;
      minimum = 0x80U;
    } else if (first >= 0xE0U && first <= 0xEFU) {
      scalar &= 0x0FU;
      continuation_count = 2U;
      minimum = 0x800U;
    } else if (first >= 0xF0U && first <= 0xF4U) {
      scalar &= 0x07U;
      continuation_count = 3U;
      minimum = 0x10000U;
    } else if (first >= 0x80U) {
      return std::unexpected(OutcomeReason::invalid_identifier);
    }
    if (cursor + continuation_count >= token.size())
      return std::unexpected(OutcomeReason::invalid_identifier);
    for (std::size_t count = 0U; count < continuation_count; ++count) {
      const unsigned char continuation =
          static_cast<unsigned char>(token[cursor++]);
      if ((continuation & 0xC0U) != 0x80U)
        return std::unexpected(OutcomeReason::invalid_identifier);
      scalar = (scalar << 6U) | (continuation & 0x3FU);
    }
    if (scalar < minimum ||
        (scalar >= 0xD800U && scalar <= 0xDFFFU) ||
        scalar > 0x10FFFFU || !append_utf8(result, scalar, maximum)) {
      return std::unexpected(OutcomeReason::invalid_identifier);
    }
  }
  return result;
}

[[nodiscard]] std::expected<std::uint64_t, OutcomeReason> parse_u64(
    std::string_view token) noexcept {
  if (token.empty() || token.size() > kTokenBytes || token.front() == '"')
    return std::unexpected(OutcomeReason::invalid_sequence);
  std::uint64_t value{};
  const auto parsed =
      std::from_chars(token.data(), token.data() + token.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size())
    return std::unexpected(OutcomeReason::invalid_sequence);
  return value;
}

[[nodiscard]] std::optional<std::uint64_t> probe_transport_id(
    std::string_view text) noexcept {
  const std::string_view probe =
      text.substr(0, std::min(text.size(), kIdProbeBytes));
  std::size_t cursor = 0U;
  skip_whitespace(probe, cursor);
  if (cursor >= probe.size() || probe[cursor++] != '{') return std::nullopt;
  skip_whitespace(probe, cursor);
  while (cursor < probe.size() && probe[cursor] != '}') {
    const std::size_t key_begin = cursor;
    if (!skip_string(probe, cursor)) return std::nullopt;
    const bool is_id = probe.substr(key_begin, cursor - key_begin) == R"("id")";
    skip_whitespace(probe, cursor);
    if (cursor >= probe.size() || probe[cursor++] != ':') return std::nullopt;
    skip_whitespace(probe, cursor);
    if (is_id) {
      const std::size_t begin = cursor;
      while (cursor < probe.size() && probe[cursor] >= '0' &&
             probe[cursor] <= '9') {
        ++cursor;
      }
      if (begin == cursor || cursor - begin > kTokenBytes) return std::nullopt;
      std::uint64_t value{};
      const auto parsed = std::from_chars(probe.data() + begin,
                                          probe.data() + cursor, value);
      if (parsed.ec != std::errc{} || parsed.ptr != probe.data() + cursor ||
          value == 0U) {
        return std::nullopt;
      }
      return value;
    }
    if (!skip_value(probe, cursor)) return std::nullopt;
    skip_whitespace(probe, cursor);
    if (cursor >= probe.size() || probe[cursor] != ',') return std::nullopt;
    ++cursor;
    skip_whitespace(probe, cursor);
  }
  return std::nullopt;
}

[[nodiscard]] bool allowlisted_code(std::string_view value) noexcept {
  if (value.empty() || value.size() > kTokenBytes) return false;
  return std::ranges::all_of(value, [](unsigned char character) {
    return (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '_' ||
           character == '-' || character == '.' || character == ':';
  });
}

struct ParsedFrame {
  ParsedExchangeResponse response;
};

using ParsedFrameResult = std::expected<ParsedFrame, WireParseFailure>;

[[nodiscard]] std::expected<std::vector<std::string_view>, OutcomeReason>
parse_array_elements(std::string_view text, std::size_t maximum) {
  std::size_t cursor = 0U;
  skip_whitespace(text, cursor);
  if (cursor >= text.size() || text[cursor++] != '[') {
    return std::unexpected(OutcomeReason::malformed_json);
  }
  std::vector<std::string_view> elements;
  skip_whitespace(text, cursor);
  if (cursor < text.size() && text[cursor] == ']') {
    ++cursor;
    skip_whitespace(text, cursor);
    if (cursor != text.size())
      return std::unexpected(OutcomeReason::malformed_json);
    return elements;
  }
  while (cursor < text.size()) {
    if (elements.size() == maximum)
      return std::unexpected(OutcomeReason::malformed_json);
    const std::size_t begin = cursor;
    if (!skip_value(text, cursor))
      return std::unexpected(OutcomeReason::malformed_json);
    elements.push_back(text.substr(begin, cursor - begin));
    skip_whitespace(text, cursor);
    if (cursor >= text.size())
      return std::unexpected(OutcomeReason::malformed_json);
    if (text[cursor] == ']') {
      ++cursor;
      skip_whitespace(text, cursor);
      if (cursor != text.size())
        return std::unexpected(OutcomeReason::malformed_json);
      return elements;
    }
    if (text[cursor++] != ',')
      return std::unexpected(OutcomeReason::malformed_json);
    skip_whitespace(text, cursor);
  }
  return std::unexpected(OutcomeReason::malformed_json);
}

[[nodiscard]] std::optional<std::string> oid_to_exchange_id(
    std::string_view token) {
  if (token.empty() || token.front() == '"') return std::nullopt;
  const auto parsed = parse_u64(token);
  if (!parsed || *parsed == 0U) return std::nullopt;
  return std::to_string(*parsed);
}

// Hyperliquid production WS replies look like:
// {"channel":"post","data":{"id":N,"response":{...}}}
// The historical flat contract frames remain supported below.
[[nodiscard]] ParsedFrameResult parse_native_post_frame(
    const std::vector<JsonMember>& root, std::optional<std::uint64_t> probed_id) {
  const JsonMember* channel = find_member(root, "channel");
  const JsonMember* data_member = find_member(root, "data");
  if (channel == nullptr || data_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::missing_transport_id, probed_id});
  }
  auto channel_name = decode_string(channel->value, kTokenBytes);
  if (!channel_name)
    return std::unexpected(WireParseFailure{channel_name.error(), probed_id});
  if (*channel_name != "post") {
    return std::unexpected(
        WireParseFailure{OutcomeReason::missing_transport_id, std::nullopt});
  }
  const auto data = parse_object(data_member->value);
  if (!data)
    return std::unexpected(WireParseFailure{data.error(), probed_id});
  const JsonMember* id_member = find_member(*data, "id");
  if (id_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::missing_transport_id, std::nullopt});
  }
  const auto id = parse_u64(id_member->value);
  if (!id || *id == 0U) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::missing_transport_id, std::nullopt});
  }

  ParsedFrame frame;
  frame.response.transport_id = *id;
  frame.response.explicit_rejection = false;

  const JsonMember* response_member = find_member(*data, "response");
  if (response_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  const auto response = parse_object(response_member->value);
  if (!response)
    return std::unexpected(WireParseFailure{response.error(), *id});

  const JsonMember* type_member = find_member(*response, "type");
  if (type_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  auto type = decode_string(type_member->value, kTokenBytes);
  if (!type)
    return std::unexpected(WireParseFailure{type.error(), *id});

  if (*type == "error") {
    frame.response.explicit_rejection = true;
    frame.response.exchange_error_code = "exchange_rejected";
    return frame;
  }
  if (*type != "action") {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }

  const JsonMember* payload_member = find_member(*response, "payload");
  if (payload_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  // payload may be a string error body when status is err-shaped at the edge.
  if (!payload_member->value.empty() && payload_member->value.front() == '"') {
    frame.response.explicit_rejection = true;
    frame.response.exchange_error_code = "exchange_rejected";
    return frame;
  }
  const auto payload = parse_object(payload_member->value);
  if (!payload)
    return std::unexpected(WireParseFailure{payload.error(), *id});

  const JsonMember* status_member = find_member(*payload, "status");
  if (status_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  auto status = decode_string(status_member->value, kTokenBytes);
  if (!status)
    return std::unexpected(WireParseFailure{status.error(), *id});
  if (*status == "err" || *status == "error" || *status == "rejected") {
    frame.response.explicit_rejection = true;
    frame.response.exchange_error_code = "exchange_rejected";
    return frame;
  }
  if (*status != "ok") {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }

  const JsonMember* inner_response = find_member(*payload, "response");
  if (inner_response == nullptr) {
    frame.response.disposition = "accepted";
    return frame;
  }
  if (!inner_response->value.empty() && inner_response->value.front() == '"') {
    frame.response.explicit_rejection = true;
    frame.response.exchange_error_code = "exchange_rejected";
    return frame;
  }
  const auto inner = parse_object(inner_response->value);
  if (!inner)
    return std::unexpected(WireParseFailure{inner.error(), *id});

  const JsonMember* inner_type_member = find_member(*inner, "type");
  std::string inner_type;
  if (inner_type_member != nullptr) {
    auto decoded = decode_string(inner_type_member->value, kTokenBytes);
    if (!decoded)
      return std::unexpected(WireParseFailure{decoded.error(), *id});
    inner_type = std::move(*decoded);
  }

  const JsonMember* inner_data_member = find_member(*inner, "data");
  if (inner_data_member == nullptr) {
    frame.response.disposition =
        inner_type == "cancel" ? "canceled" : "accepted";
    return frame;
  }
  const auto inner_data = parse_object(inner_data_member->value);
  if (!inner_data)
    return std::unexpected(WireParseFailure{inner_data.error(), *id});
  const JsonMember* statuses_member = find_member(*inner_data, "statuses");
  if (statuses_member == nullptr) {
    frame.response.disposition =
        inner_type == "cancel" ? "canceled" : "accepted";
    return frame;
  }
  const auto statuses = parse_array_elements(statuses_member->value, 16U);
  if (!statuses)
    return std::unexpected(WireParseFailure{statuses.error(), *id});
  if (statuses->empty()) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }

  // Single-order canary / engine path: classify the first status entry.
  const std::string_view entry = (*statuses)[0];
  if (!entry.empty() && entry.front() == '"') {
    auto token = decode_string(entry, kTokenBytes);
    if (!token)
      return std::unexpected(WireParseFailure{token.error(), *id});
    if (*token == "success") {
      frame.response.disposition = "canceled";
      return frame;
    }
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  if (entry.empty() || entry.front() != '{') {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  const auto status_object = parse_object(entry);
  if (!status_object)
    return std::unexpected(WireParseFailure{status_object.error(), *id});

  if (const JsonMember* error = find_member(*status_object, "error");
      error != nullptr) {
    frame.response.explicit_rejection = true;
    frame.response.exchange_error_code = "exchange_rejected";
    return frame;
  }
  if (const JsonMember* resting = find_member(*status_object, "resting");
      resting != nullptr) {
    const auto resting_object = parse_object(resting->value);
    if (!resting_object)
      return std::unexpected(WireParseFailure{resting_object.error(), *id});
    if (const JsonMember* oid = find_member(*resting_object, "oid");
        oid != nullptr) {
      auto exchange_id = oid_to_exchange_id(oid->value);
      if (!exchange_id) {
        return std::unexpected(
            WireParseFailure{OutcomeReason::invalid_identifier, *id});
      }
      frame.response.exchange_order_id = std::move(*exchange_id);
    }
    frame.response.disposition = "resting";
    return frame;
  }
  if (const JsonMember* filled = find_member(*status_object, "filled");
      filled != nullptr) {
    const auto filled_object = parse_object(filled->value);
    if (!filled_object)
      return std::unexpected(WireParseFailure{filled_object.error(), *id});
    if (const JsonMember* oid = find_member(*filled_object, "oid");
        oid != nullptr) {
      auto exchange_id = oid_to_exchange_id(oid->value);
      if (!exchange_id) {
        return std::unexpected(
            WireParseFailure{OutcomeReason::invalid_identifier, *id});
      }
      frame.response.exchange_order_id = std::move(*exchange_id);
    }
    frame.response.disposition = "filled";
    if (const JsonMember* total = find_member(*filled_object, "totalSz");
        total != nullptr) {
      std::string owned;
      std::string_view token = total->value;
      if (!token.empty() && token.front() == '"') {
        auto decoded = decode_string(token, kTokenBytes);
        if (!decoded)
          return std::unexpected(
              WireParseFailure{OutcomeReason::invalid_quantity, *id});
        owned = std::move(*decoded);
        token = owned;
      }
      auto quantity = parse_decimal_quantity(token);
      if (!quantity)
        return std::unexpected(WireParseFailure{quantity.error(), *id});
      frame.response.quantities.quantity = *quantity;
      frame.response.quantities.filled = *quantity;
      frame.response.quantities.remaining = DecimalQuantity{"0"};
    }
    return frame;
  }

  return std::unexpected(
      WireParseFailure{OutcomeReason::unsupported_status, *id});
}

[[nodiscard]] ParsedFrameResult parse_frame(std::string_view text,
                                            std::size_t maximum_bytes) {
  const auto probed_id = probe_transport_id(text);
  if (text.size() > maximum_bytes) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::malformed_json, probed_id});
  }
  const auto object = parse_object(text);
  if (!object) {
    return std::unexpected(WireParseFailure{object.error(), probed_id});
  }
  if (find_member(*object, "channel") != nullptr) {
    return parse_native_post_frame(*object, probed_id);
  }
  const JsonMember* id_member = find_member(*object, "id");
  if (id_member == nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::missing_transport_id, std::nullopt});
  }
  const auto id = parse_u64(id_member->value);
  if (!id || *id == 0U) {
    return std::unexpected(WireParseFailure{OutcomeReason::missing_transport_id,
                                            std::nullopt});
  }

  ParsedFrame frame;
  frame.response.transport_id = *id;
  frame.response.explicit_rejection = false;

  const auto optional_string = [&](std::string_view name, std::size_t limit)
      -> std::expected<std::optional<std::string>, OutcomeReason> {
    const JsonMember* member = find_member(*object, name);
    if (member == nullptr) return std::optional<std::string>{};
    auto value = decode_string(member->value, limit);
    if (!value) return std::unexpected(value.error());
    return std::optional<std::string>{std::move(*value)};
  };

  auto status = optional_string("status", kTokenBytes);
  if (!status) {
    return std::unexpected(WireParseFailure{
        status.error() == OutcomeReason::invalid_identifier
            ? OutcomeReason::unsupported_status
            : status.error(),
        *id});
  }
  auto reason = optional_string("reason", kIdentifierBytes);
  if (!reason)
    return std::unexpected(WireParseFailure{reason.error(), *id});
  auto category = optional_string("category", kTokenBytes);
  if (!category)
    return std::unexpected(WireParseFailure{category.error(), *id});
  auto type = optional_string("type", kTokenBytes);
  if (!type) return std::unexpected(WireParseFailure{type.error(), *id});

  bool response_ok = false;
  if (const JsonMember* ok = find_member(*object, "ok"); ok != nullptr) {
    if (ok->value == "true") {
      response_ok = true;
    } else if (ok->value == "false") {
      frame.response.explicit_rejection = true;
    } else {
      return std::unexpected(
          WireParseFailure{OutcomeReason::malformed_json, *id});
    }
  }
  if (*type && **type == "error") frame.response.explicit_rejection = true;

  if (*status) {
    const std::string& token = **status;
    if (token == "err" || token == "error" || token == "rejected") {
      frame.response.explicit_rejection = true;
    } else if (token == "ok") {
      response_ok = true;
    } else {
      frame.response.disposition = token;
    }
  }
  if (frame.response.explicit_rejection && response_ok) {
    frame.response.disposition = "accepted";
  }
  if (!frame.response.explicit_rejection && !response_ok &&
      !frame.response.disposition) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }

  auto error_code = optional_string("error_code", kTokenBytes);
  if (!error_code)
    return std::unexpected(WireParseFailure{error_code.error(), *id});
  if (*error_code) {
    if (!allowlisted_code(**error_code)) {
      return std::unexpected(
          WireParseFailure{OutcomeReason::unsupported_status, *id});
    }
    frame.response.exchange_error_code = std::move(**error_code);
    frame.response.explicit_rejection = true;
  }

  auto request_id = optional_string("request_id", kIdentifierBytes);
  if (!request_id)
    return std::unexpected(WireParseFailure{request_id.error(), *id});
  if (!*request_id) {
    request_id = optional_string("correlation_id", kIdentifierBytes);
    if (!request_id)
      return std::unexpected(WireParseFailure{request_id.error(), *id});
  }
  frame.response.body_request_id = std::move(*request_id);

  auto client_order_id = optional_string("client_order_id", kIdentifierBytes);
  if (!client_order_id)
    return std::unexpected(WireParseFailure{client_order_id.error(), *id});
  frame.response.body_client_order_id = std::move(*client_order_id);

  auto exchange_order_id = optional_string("exchange_order_id", kIdentifierBytes);
  if (!exchange_order_id)
    return std::unexpected(WireParseFailure{exchange_order_id.error(), *id});
  frame.response.exchange_order_id = std::move(*exchange_order_id);

  const auto quantity = [&](std::string_view name)
      -> std::expected<std::optional<DecimalQuantity>, OutcomeReason> {
    const JsonMember* member = find_member(*object, name);
    if (member == nullptr) return std::optional<DecimalQuantity>{};
    std::string owned;
    std::string_view token = member->value;
    if (!token.empty() && token.front() == '"') {
      auto decoded = decode_string(token, kTokenBytes);
      if (!decoded) return std::unexpected(OutcomeReason::invalid_quantity);
      owned = std::move(*decoded);
      token = owned;
    }
    if (token.size() > kTokenBytes)
      return std::unexpected(OutcomeReason::invalid_quantity);
    auto parsed = parse_decimal_quantity(token);
    if (!parsed) return std::unexpected(parsed.error());
    return std::optional<DecimalQuantity>{std::move(*parsed)};
  };

  auto total = quantity("quantity");
  auto filled = quantity("filled_quantity");
  auto remaining = quantity("remaining_quantity");
  if (!total || !filled || !remaining) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::invalid_quantity, *id});
  }
  frame.response.quantities =
      OutcomeQuantities{std::move(*total), std::move(*filled),
                        std::move(*remaining)};

  if (const JsonMember* sequence = find_member(*object, "sequence");
      sequence != nullptr) {
    const auto parsed = parse_u64(sequence->value);
    if (!parsed || *parsed == 0U) {
      return std::unexpected(
          WireParseFailure{OutcomeReason::invalid_sequence, *id});
    }
    frame.response.exchange_sequence = *parsed;
  }

  if (find_member(*object, "statuses") != nullptr) {
    return std::unexpected(
        WireParseFailure{OutcomeReason::unsupported_status, *id});
  }
  return frame;
}

[[nodiscard]] std::array<unsigned char, SHA256_DIGEST_LENGTH> body_hash(
    std::string_view text) noexcept {
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(),
         digest.data());
  return digest;
}


[[nodiscard]] bool request_matches_context(const RequestKey& request,
                                           const SubmissionContext& context) {
  return request.principal_id == context.correlation.principal_id &&
         request.request_id.value() == context.correlation.request_id;
}

[[nodiscard]] bool lifecycle_matches_account(
    std::string_view account, const AccountBinding& binding) noexcept {
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(account.data()), account.size(),
         digest.data());
  const auto fingerprint = binding.signer_account_fingerprint.bytes();
  return std::ranges::equal(
      digest, fingerprint,
      [](unsigned char left, std::byte right) {
        return left == std::to_integer<unsigned char>(right);
      });
}
}  // namespace

WebSocketEndpoint websocket_endpoint(HyperliquidNetwork network) {

  if (network == HyperliquidNetwork::testnet) {
    return WebSocketEndpoint{"api.hyperliquid-testnet.xyz", "443", "/ws"};
  }
  return WebSocketEndpoint{"api.hyperliquid.xyz", "443", "/ws"};
}

std::string make_post_envelope(std::uint64_t id, std::string_view payload,
                               std::string_view signature) {
  std::string envelope;
  envelope.reserve(64U + payload.size() + signature.size());
  envelope += R"({"method":"post","id":)";
  envelope += std::to_string(id);
  envelope += R"(,"request":{"type":"action","payload":)";
  if (signature.empty()) {
    // Production path: payload is already SignedAction::serialize_http().
    envelope += payload;
    envelope += "}}";
    return envelope;
  }
  // Test/legacy path: raw action JSON + escaped signature string.
  envelope += payload;
  envelope += R"(,"signature":")";
  envelope += escape_json_string(signature);
  envelope += R"("}})";
  return envelope;
}

struct HyperliquidWebSocketGateway::Impl {
  enum class State { idle, resolving, connecting, tls_handshake, ws_handshake,
                     open, closing };
  enum class CompletionKind { matched, malformed, timeout, transport, shutdown };

  struct Pending {
    NormalizedOutcomeCallback callback;
    std::shared_ptr<std::string> message;
    std::optional<SubmissionContext> context;
    SubmissionPhase phase{SubmissionPhase::queued};
    std::shared_ptr<asio::steady_timer> deadline;
  };

  struct Tombstone {
    std::optional<SubmissionContext> context;
    SubmissionPhase phase{SubmissionPhase::reserved};
    CompletionKind completion{CompletionKind::matched};
    std::array<unsigned char, SHA256_DIGEST_LENGTH> response_hash{};
    bool has_response_hash{false};
    bool conflict_reported{false};
    std::chrono::steady_clock::time_point expires_at;
  };

  struct Lifetime {
    std::atomic<bool> alive{true};
  };

  std::shared_ptr<Lifetime> lifetime{std::make_shared<Lifetime>()};
  asio::io_context& io;
  WebSocketConfig config;
  central::LifecycleWriteGate* lifecycle_gate{nullptr};
  runtime::SubmissionFence* submission_fence{nullptr};
  asio::ssl::context* tls{nullptr};
  std::unique_ptr<asio::ssl::context> owned_tls;
  asio::strand<asio::io_context::executor_type> strand;
  mutable std::mutex pump_mutex;
  tcp::resolver resolver;
  asio::steady_timer reconnect_timer;
  asio::steady_timer connection_timer;
  std::unique_ptr<WsStream> ws;
  beast::flat_buffer read_buffer;
  std::unordered_map<std::uint64_t, Pending> pending;
  std::unordered_map<std::uint64_t, Tombstone> tombstones;
  std::deque<std::uint64_t> write_queue;
  std::uint64_t next_id;
  std::uint64_t transport_generation{0};
  std::size_t reconnect_attempts{0};
  State state{State::idle};
  bool write_active{false};
  bool reconnect_scheduled{false};
  bool closed{false};

  Impl(asio::io_context& context, WebSocketConfig cfg,
       central::LifecycleWriteGate* lifecycle,
       runtime::SubmissionFence* fence)
      : io(context), config(std::move(cfg)), lifecycle_gate(lifecycle),
        submission_fence(fence),
        owned_tls(std::make_unique<asio::ssl::context>(
            asio::ssl::context::tls_client)),
        strand(context.get_executor()), resolver(strand),
        reconnect_timer(strand), connection_timer(strand),
        next_id(config.first_request_id) {
    tls = owned_tls.get();
    tls->set_default_verify_paths();
    tls->set_verify_mode(asio::ssl::verify_peer);
    normalize_config();
  }

  Impl(asio::io_context& context, asio::ssl::context& context_tls,
       WebSocketConfig cfg, central::LifecycleWriteGate* lifecycle,
       runtime::SubmissionFence* fence)
      : io(context), config(std::move(cfg)), lifecycle_gate(lifecycle),
        submission_fence(fence), tls(&context_tls),
        strand(context.get_executor()), resolver(strand),
        reconnect_timer(strand), connection_timer(strand),
        next_id(config.first_request_id) {
    normalize_config();
  }

  ~Impl() { lifetime->alive.store(false, std::memory_order_release); }

  template <typename Function>
  decltype(auto) serialized(Function&& function) const {
    using Result = std::invoke_result_t<Function>;
    if (strand.running_in_this_thread()) {
      return std::forward<Function>(function)();
    }

    std::promise<Result> completion;
    auto result = completion.get_future();
    asio::dispatch(strand, [&completion, &function]() mutable {
      try {
        if constexpr (std::is_void_v<Result>) {
          std::forward<Function>(function)();
          completion.set_value();
        } else {
          completion.set_value(std::forward<Function>(function)());
        }
      } catch (...) {
        completion.set_exception(std::current_exception());
      }
    });

    std::unique_lock pump_lock(pump_mutex);
    while (result.wait_for(std::chrono::milliseconds::zero()) !=
           std::future_status::ready) {
      if (io.stopped()) io.restart();
      if (io.poll_one() == 0U) {
        pump_lock.unlock();
        result.wait();
        pump_lock.lock();
      }
    }
    if constexpr (std::is_void_v<Result>) {
      result.get();
      return;
    } else {
      return result.get();
    }
  }
  void normalize_config() {

    if (config.max_pending_requests == 0U) config.max_pending_requests = 1U;
    if (config.max_tombstones == 0U) config.max_tombstones = 1U;
    if (config.max_tombstones > 65'536U) config.max_tombstones = 65'536U;
    if (config.max_response_bytes == 0U ||
        config.max_response_bytes > 64U * 1024U) {
      config.max_response_bytes = 64U * 1024U;
    }
    if (config.request_timeout <= std::chrono::milliseconds::zero())
      config.request_timeout = std::chrono::milliseconds{1};
    if (config.connection_phase_timeout <= std::chrono::milliseconds::zero())
      config.connection_phase_timeout = std::chrono::milliseconds{1};
    if (config.reconnect_initial_backoff <= std::chrono::milliseconds::zero())
      config.reconnect_initial_backoff = std::chrono::milliseconds{1};
    if (config.reconnect_max_backoff < config.reconnect_initial_backoff)
      config.reconnect_max_backoff = config.reconnect_initial_backoff;
    const auto request_retention = config.request_timeout * 2;
    config.tombstone_retention = std::max(
        {config.tombstone_retention,
         std::chrono::duration_cast<std::chrono::milliseconds>(
             kMinimumTombstoneRetention),
         request_retention});
  }

  void prune_tombstones() {
    const auto now = std::chrono::steady_clock::now();
    for (auto iterator = tombstones.begin(); iterator != tombstones.end();) {
      if (iterator->second.expires_at <= now) {
        iterator = tombstones.erase(iterator);
      } else {
        ++iterator;
      }
    }
  }

  [[nodiscard]] bool admission_full() {
    prune_tombstones();
    return pending.size() >= config.max_pending_requests ||
           tombstones.size() >= config.max_tombstones;
  }

  [[nodiscard]] std::optional<std::uint64_t> allocate_id() {
    const std::uint64_t first = next_id == 0U ? 1U : next_id;
    next_id = first;
    do {
      const std::uint64_t candidate = next_id;
      next_id = candidate == std::numeric_limits<std::uint64_t>::max()
                    ? 1U
                    : candidate + 1U;
      if (!pending.contains(candidate) && !tombstones.contains(candidate))
        return candidate;
    } while (next_id != first);
    return std::nullopt;
  }

  void insert_tombstone(std::uint64_t id, Pending& entry,
                        CompletionKind completion,
                        std::optional<std::array<unsigned char,
                                                 SHA256_DIGEST_LENGTH>> hash,
                        const std::optional<NormalizedOrderOutcome>& outcome) {
    if (entry.context) {
      entry.context->phase = entry.phase;
      if (outcome) entry.context->last_committed_outcome = *outcome;
    }
    Tombstone tombstone;
    tombstone.context = std::move(entry.context);
    tombstone.phase = entry.phase;
    tombstone.completion = completion;
    if (hash) {
      tombstone.response_hash = *hash;
      tombstone.has_response_hash = true;
    }
    tombstone.expires_at =
        std::chrono::steady_clock::now() + config.tombstone_retention;
    tombstones.insert_or_assign(id, std::move(tombstone));
  }


  static void invoke_canonical(NormalizedOutcomeCallback callback,
                               NormalizedOrderOutcome outcome) noexcept {
    if (!callback) return;
    try {
      callback(std::move(outcome));
    } catch (...) {
    }
  }


  void complete_canonical(std::uint64_t id, NormalizedOrderOutcome outcome,
                          CompletionKind completion,
                          std::optional<std::array<unsigned char,
                                                   SHA256_DIGEST_LENGTH>> hash =
                              std::nullopt) {
    auto found = pending.find(id);
    if (found == pending.end()) return;
    Pending entry = std::move(found->second);
    pending.erase(found);
    if (entry.deadline) entry.deadline->cancel();
    write_queue.erase(std::remove(write_queue.begin(), write_queue.end(), id),
                      write_queue.end());
    insert_tombstone(id, entry, completion, hash, outcome);
    invoke_canonical(std::move(entry.callback), std::move(outcome));
  }

  void complete_transport(std::uint64_t id, FailureCategory category,
                          CompletionKind completion, std::string_view = {}) {
    const auto found = pending.find(id);
    if (found == pending.end()) return;
    SubmissionContext context = *found->second.context;
    context.phase = found->second.phase;
    auto outcome = OrderGatewayAdapter::normalize_transport_failure(
        context, category, reason_for(category));
    complete_canonical(id, std::move(outcome), completion);
  }

  void timeout_pending(std::uint64_t id) {
    complete_transport(id, FailureCategory::timeout, CompletionKind::timeout);
    if (pending.empty() && reconnect_scheduled) {
      reconnect_timer.cancel();
      reconnect_scheduled = false;
    }
  }

  void clear_transport() {
    ++transport_generation;
    connection_timer.cancel();
    resolver.cancel();
    if (ws) {
      boost::system::error_code ignored;
      ws->next_layer().next_layer().cancel(ignored);
      ws->next_layer().next_layer().close(ignored);
      ws.reset();
    }
    read_buffer.consume(read_buffer.size());
    write_active = false;
    write_queue.clear();
  }

  void schedule_reconnect() {
    ++reconnect_attempts;
    auto delay = config.reconnect_initial_backoff;
    for (std::size_t count = 1U; count < reconnect_attempts; ++count) {
      if (delay >= config.reconnect_max_backoff - delay) {
        delay = config.reconnect_max_backoff;
        break;
      }
      delay *= 2;
    }
    reconnect_scheduled = true;
    reconnect_timer.expires_after(delay);
    const auto guard = lifetime;
    reconnect_timer.async_wait([this, guard](boost::system::error_code error) {
      if (!guard->alive.load(std::memory_order_acquire)) return;
      reconnect_scheduled = false;
      if (!error && !closed && state == State::idle) start_resolution();
    });
  }

  void on_transport_failure(FailureCategory category,
                            std::string_view error_detail = {}) {
    if (closed || state == State::closing) return;
    std::vector<std::uint64_t> ambiguous;
    std::vector<std::uint64_t> pre_write;
    ambiguous.reserve(pending.size());
    pre_write.reserve(pending.size());
    for (const auto& [id, entry] : pending) {
      if (entry.phase == SubmissionPhase::write_started ||
          entry.phase == SubmissionPhase::awaiting_reply) {
        ambiguous.push_back(id);
      } else {
        pre_write.push_back(id);
      }
    }
    for (const auto id : ambiguous)
      complete_transport(id, category, CompletionKind::transport, error_detail);

    clear_transport();
    state = State::idle;
    reconnect_scheduled = false;
    const bool retry = config.automatic_reconnect && !pre_write.empty() &&
                       reconnect_attempts < config.max_reconnect_attempts;
    if (retry) {
      schedule_reconnect();
      return;
    }
    for (const auto id : pre_write)
      complete_transport(id, category, CompletionKind::transport, error_detail);
  }

  void arm_connection_deadline(State expected) {
    connection_timer.expires_after(config.connection_phase_timeout);
    const auto generation = transport_generation;
    const auto guard = lifetime;
    connection_timer.async_wait(
        [this, expected, generation, guard](boost::system::error_code error) {
          if (!guard->alive.load(std::memory_order_acquire) || error || closed ||
              generation != transport_generation || state != expected) {
            return;
          }
          on_transport_failure(FailureCategory::timeout);
        });
  }

  void start_read() {
    if (state != State::open || !ws) return;
    const auto generation = transport_generation;
    const auto guard = lifetime;
    ws->async_read(read_buffer, [this, generation, guard](
                                    boost::system::error_code error,
                                    std::size_t) {
      if (!guard->alive.load(std::memory_order_acquire) || closed ||
          generation != transport_generation)
        return;
      if (error) {
        on_transport_failure(FailureCategory::websocket, error.message());
        return;
      }
      if (!ws->got_text()) {
        read_buffer.consume(read_buffer.size());
        on_transport_failure(FailureCategory::websocket,
                             "binary websocket response rejected");
        return;
      }
      const std::string text = beast::buffers_to_string(read_buffer.data());
      read_buffer.consume(read_buffer.size());
      (void)handle_response(text);
      start_read();
    });
  }

  void start_write() {
    if (state != State::open || write_active) return;
    if (!config.write_observer && !ws) return;
    while (!write_queue.empty()) {
      const std::uint64_t id = write_queue.front();
      write_queue.pop_front();
      auto found = pending.find(id);
      if (found == pending.end() ||
          found->second.phase != SubmissionPhase::queued)
        continue;
      found->second.phase = SubmissionPhase::write_started;
      write_active = true;
      auto message = found->second.message;
      const auto generation = transport_generation;
      const auto guard = lifetime;
      if (config.write_observer) {
        asio::post(strand, [this, id, message, generation, guard] {
          if (!guard->alive.load(std::memory_order_acquire) || closed ||
              generation != transport_generation)
            return;
          try {
            config.write_observer(id, *message);
          } catch (...) {
            write_active = false;
            on_transport_failure(FailureCategory::websocket);
            return;
          }
          if (auto current = pending.find(id); current != pending.end())
            current->second.phase = SubmissionPhase::awaiting_reply;
          write_active = false;
          start_write();
        });
        return;
      }
      ws->async_write(asio::buffer(*message),
                      [this, id, message, generation, guard](
                          boost::system::error_code error, std::size_t) {
        if (!guard->alive.load(std::memory_order_acquire) || closed ||
            generation != transport_generation)
          return;
        write_active = false;
        if (error) {
          on_transport_failure(FailureCategory::websocket, error.message());
          return;
        }
        if (auto current = pending.find(id); current != pending.end())
          current->second.phase = SubmissionPhase::awaiting_reply;
        start_write();
      });
      return;
    }
  }

  void on_open() {
    connection_timer.cancel();
    reconnect_attempts = 0U;
    state = State::open;
    start_read();
    write_queue.clear();
    std::vector<std::uint64_t> ids;
    ids.reserve(pending.size());
    for (const auto& [id, entry] : pending) {
      if (entry.phase == SubmissionPhase::queued) ids.push_back(id);
    }
    std::ranges::sort(ids);
    for (const auto id : ids) write_queue.push_back(id);
    start_write();
  }

  void start_resolution() {
    if (closed || state != State::idle) return;
    if (config.write_observer) {
      on_open();
      return;
    }
    state = State::resolving;
    arm_connection_deadline(State::resolving);
    const auto generation = transport_generation;
    const auto guard = lifetime;
    resolver.async_resolve(
        config.endpoint.host, config.endpoint.port,
        [this, generation, guard](boost::system::error_code error,
                                  tcp::resolver::results_type results) {
      if (!guard->alive.load(std::memory_order_acquire) || closed ||
          generation != transport_generation)
        return;
      if (error) {
        on_transport_failure(FailureCategory::dns, error.message());
        return;
      }
      connection_timer.cancel();
      ws = std::make_unique<WsStream>(strand, *tls);
      ws->read_message_max(config.max_response_bytes);
      state = State::connecting;
      arm_connection_deadline(State::connecting);
      asio::async_connect(
          ws->next_layer().next_layer(), results,
          [this, generation, guard](boost::system::error_code connect_error,
                                    const tcp::endpoint&) {
        if (!guard->alive.load(std::memory_order_acquire) || closed ||
            generation != transport_generation)
          return;
        if (connect_error) {
          on_transport_failure(FailureCategory::tcp, connect_error.message());
          return;
        }
        connection_timer.cancel();
        ws->next_layer().set_verify_mode(asio::ssl::verify_peer);
        ws->next_layer().set_verify_callback(
            asio::ssl::host_name_verification(config.endpoint.host));
        if (SSL_set_tlsext_host_name(ws->next_layer().native_handle(),
                                     config.endpoint.host.c_str()) != 1) {
          on_transport_failure(FailureCategory::tls);
          return;
        }
        state = State::tls_handshake;
        arm_connection_deadline(State::tls_handshake);
        ws->next_layer().async_handshake(
            asio::ssl::stream_base::client,
            [this, generation, guard](boost::system::error_code tls_error) {
          if (!guard->alive.load(std::memory_order_acquire) || closed ||
              generation != transport_generation)
            return;
          if (tls_error) {
            on_transport_failure(FailureCategory::tls, tls_error.message());
            return;
          }
          connection_timer.cancel();
          ws->set_option(websocket::stream_base::timeout::suggested(
              beast::role_type::client));
          state = State::ws_handshake;
          arm_connection_deadline(State::ws_handshake);
          ws->async_handshake(
              config.endpoint.host, config.endpoint.target,
              [this, generation, guard](boost::system::error_code ws_error) {
            if (!guard->alive.load(std::memory_order_acquire) || closed ||
                generation != transport_generation)
              return;
            if (ws_error) {
              on_transport_failure(FailureCategory::websocket,
                                   ws_error.message());
              return;
            }
            on_open();
          });
        });
      });
    });
  }

  void connect() {
    if (closed) return;
    if (reconnect_scheduled) {
      reconnect_timer.cancel();
      reconnect_scheduled = false;
    }
    start_resolution();
  }

  [[nodiscard]] WebSocketLifecycleSnapshot lifecycle_snapshot() const noexcept {
    WebSocketLifecycleSnapshot snapshot;
    snapshot.status =
        closed ? WebSocketLifecycle::closing
               : state == State::open
                     ? WebSocketLifecycle::open
                     : (state == State::idle && !reconnect_scheduled
                            ? WebSocketLifecycle::idle
                            : WebSocketLifecycle::reconnecting);
    snapshot.reconnect_attempts = reconnect_attempts;
    snapshot.retry_scheduled = reconnect_scheduled;
    return snapshot;
  }

  bool process_scheduled_retry() {
    if (closed || !reconnect_scheduled || state != State::idle) return false;
    reconnect_timer.cancel();
    reconnect_scheduled = false;
    start_resolution();
    return true;
  }

  WebSocketResponseHandling handle_response(std::string_view text) {
    WebSocketResponseHandling handling;
    const auto parsed = parse_frame(text, config.max_response_bytes);
    const std::optional<std::uint64_t> id =
        parsed ? std::optional<std::uint64_t>{parsed->response.transport_id}
               : parsed.error().transport_id;
    if (!id) {
      return handling;
    }
    handling.id = *id;
    if (auto found = pending.find(*id); found != pending.end()) {
      found->second.phase = SubmissionPhase::awaiting_reply;
      const auto hash =
          body_hash(text.substr(0, std::min(text.size(),
                                            config.max_response_bytes)));
      SubmissionContext context = *found->second.context;
      context.phase = SubmissionPhase::awaiting_reply;
      NormalizedOrderOutcome outcome =
          parsed
              ? [&] {
                  auto normalized = OrderGatewayAdapter::normalize_exchange(
                      context, parsed->response);
                  return normalized
                             ? std::move(*normalized)
                             : OrderGatewayAdapter::normalize_wire_failure(
                                   context,
                                   WireParseFailure{normalized.error().reason,
                                                    *id});
                }()
              : OrderGatewayAdapter::normalize_wire_failure(context,
                                                             parsed.error());
      handling.normalized = outcome;
      complete_canonical(*id, std::move(outcome),
                         parsed ? CompletionKind::matched
                                : CompletionKind::malformed,
                         hash);
      handling.status = WebSocketResponseStatus::delivered;
      return handling;
    }

    prune_tombstones();
    const auto tombstone = tombstones.find(*id);
    if (tombstone == tombstones.end()) {
      handling.status = WebSocketResponseStatus::unknown_id;
      return handling;
    }
    const auto hash =
        body_hash(text.substr(0, std::min(text.size(),
                                          config.max_response_bytes)));
    if (tombstone->second.has_response_hash &&
        tombstone->second.response_hash != hash) {
      if (!tombstone->second.conflict_reported) {
        tombstone->second.conflict_reported = true;
        // Do not revoke the write gate here. A raw gate revoke desyncs from
        // StartupCoordinator (/ready stays serving while places fail with
        // gateway_shutdown). Conflicting late bodies are surfaced through the
        // reconciliation observer when wired.
        if (tombstone->second.context && config.reconciliation_observer) {
          SubmissionContext context = *tombstone->second.context;
          context.phase = tombstone->second.phase;
          const ReconciliationObservation unresolved{
              std::nullopt, std::nullopt, {}, std::nullopt, false};
          auto requested =
              OrderGatewayAdapter::normalize_reconciliation(context, unresolved);
          if (requested) {
            try {
              config.reconciliation_observer(std::move(*requested));
            } catch (...) {
            }
          }
        }
      }
      handling.status = WebSocketResponseStatus::duplicate_id;
      return handling;
    }
    const bool ambiguous_phase =
        tombstone->second.phase == SubmissionPhase::write_started ||
        tombstone->second.phase == SubmissionPhase::awaiting_reply;
    const bool indeterminate =
        tombstone->second.context &&
        tombstone->second.context->last_committed_outcome &&
        tombstone->second.context->last_committed_outcome->outcome ==
            CanonicalOrderOutcome::indeterminate;
    const bool late = tombstone->second.context && ambiguous_phase &&
                      indeterminate &&
                      tombstone->second.completion != CompletionKind::matched &&
                      tombstone->second.completion != CompletionKind::malformed;
    if (!late || !parsed) {
      handling.status = WebSocketResponseStatus::duplicate_id;
      return handling;
    }

    SubmissionContext context = *tombstone->second.context;
    context.phase = tombstone->second.phase;
    const auto exchange =
        OrderGatewayAdapter::normalize_exchange(context, parsed->response);
    if (!exchange || exchange->outcome == CanonicalOrderOutcome::indeterminate) {
      handling.status = WebSocketResponseStatus::duplicate_id;
      return handling;
    }
    ReconciliationObservation observation{
        exchange->outcome,
        exchange->correlation.exchange_order_id,
        exchange->quantities,
        exchange->exchange_sequence,
        true,
    };
    auto reconciled =
        OrderGatewayAdapter::normalize_reconciliation(context, observation);
    if (!reconciled) {
      handling.status = WebSocketResponseStatus::duplicate_id;
      return handling;
    }
    handling.normalized = *reconciled;
    handling.status = WebSocketResponseStatus::late_reconciliation;
    tombstone->second.response_hash = hash;
    tombstone->second.has_response_hash = true;
    tombstone->second.completion = CompletionKind::matched;
    if (config.reconciliation_observer) {
      try {
        config.reconciliation_observer(std::move(*reconciled));
      } catch (...) {
      }
    }
    return handling;
  }

  [[nodiscard]] std::optional<SubmissionPhase> submission_phase(
      std::uint64_t id) const noexcept {
    if (const auto found = pending.find(id); found != pending.end())
      return found->second.phase;
    if (const auto found = tombstones.find(id); found != tombstones.end())
      return found->second.phase;
    return std::nullopt;
  }
};

HyperliquidWebSocketGateway::HyperliquidWebSocketGateway(
    asio::io_context& io, central::LifecycleWriteGate& lifecycle_gate,
    runtime::SubmissionFence& submission_fence, WebSocketConfig config)
    : impl_(std::make_unique<Impl>(io, std::move(config), &lifecycle_gate,
                                   &submission_fence)) {}


HyperliquidWebSocketGateway::HyperliquidWebSocketGateway(
    asio::io_context& io, asio::ssl::context& tls_context,
    central::LifecycleWriteGate& lifecycle_gate,
    runtime::SubmissionFence& submission_fence, WebSocketConfig config)
    : impl_(std::make_unique<Impl>(io, tls_context, std::move(config),
                                   &lifecycle_gate, &submission_fence)) {}

HyperliquidWebSocketGateway::~HyperliquidWebSocketGateway() { close(); }


void HyperliquidWebSocketGateway::submit(
    std::string payload, std::string signature, SubmissionContext context,
    central::LifecycleWritePermit lifecycle_permit,
    runtime::FencedSubmissionPermit fenced_permit,
    SubmissionToken submission_token, NormalizedOutcomeCallback callback) {
  impl_->serialized([&] {
    if (!callback) return;
    context.phase = SubmissionPhase::reserved;
    const auto reject = [&](OutcomeFailureCategory category,
                            OutcomeReason reason) {
      auto outcome = OrderGatewayAdapter::normalize_local_rejection(
          context, category, reason);
      Impl::invoke_canonical(std::move(callback), std::move(outcome));
    };
    if (impl_->closed) {
      reject(OutcomeFailureCategory::shutdown, OutcomeReason::gateway_shutdown);
      return;
    }
    if (impl_->admission_full()) {
      reject(OutcomeFailureCategory::capacity, OutcomeReason::gateway_capacity);
      return;
    }
    if (impl_->lifecycle_gate == nullptr ||
        impl_->submission_fence == nullptr ||
        lifecycle_permit.account.empty() || !fenced_permit.unconsumed() ||
        !submission_token.unconsumed() || submission_token.attempt_no() != 1U ||
        fenced_permit.reservation().value().empty() ||
        !lifecycle_matches_account(lifecycle_permit.account,
                                   fenced_permit.account()) ||
        !lifecycle_matches_account(lifecycle_permit.account,
                                   submission_token.account()) ||
        fenced_permit.account() != submission_token.account() ||
        fenced_permit.fence() != submission_token.fence() ||
        lifecycle_permit.fence_token != submission_token.fence() ||
        fenced_permit.lifecycle_generation() !=
            lifecycle_permit.lifecycle_generation ||
        fenced_permit.request() != submission_token.request() ||
        !request_matches_context(submission_token.request(), context)) {
      reject(OutcomeFailureCategory::reservation,
             OutcomeReason::ownership_conflict);
      return;
    }

    const bool lifecycle_valid =
        impl_->lifecycle_gate->validate(lifecycle_permit);
    const bool fenced_valid =
        impl_->submission_fence->validate_for_enqueue(fenced_permit).has_value();
    const bool token_valid = submission_token.consume();
    if (!lifecycle_valid) {
      reject(OutcomeFailureCategory::shutdown, OutcomeReason::gateway_shutdown);
      return;
    }
    if (!fenced_valid || !token_valid) {
      reject(OutcomeFailureCategory::reservation,
             OutcomeReason::ownership_conflict);
      return;
    }

    const auto id = impl_->allocate_id();
    if (!id) {
      reject(OutcomeFailureCategory::capacity, OutcomeReason::gateway_capacity);
      return;
    }
    context.correlation.transport_id = *id;
    context.phase = SubmissionPhase::queued;
    auto message = std::make_shared<std::string>(
        make_post_envelope(*id, payload, signature));
    auto deadline = std::make_shared<asio::steady_timer>(impl_->strand);
    deadline->expires_after(impl_->config.request_timeout);
    Impl::Pending pending;
    pending.callback = std::move(callback);
    pending.message = std::move(message);
    pending.context = std::move(context);
    pending.phase = SubmissionPhase::queued;
    pending.deadline = deadline;
    impl_->pending.emplace(*id, std::move(pending));
    const auto guard = impl_->lifetime;
    deadline->async_wait([impl = impl_.get(), id = *id, guard](
                             boost::system::error_code error) {
      if (!error && guard->alive.load(std::memory_order_acquire))
        impl->timeout_pending(id);
    });
    impl_->write_queue.push_back(*id);
    impl_->connect();
    impl_->start_write();
  });
}

void HyperliquidWebSocketGateway::connect() {
  impl_->serialized([this] { impl_->connect(); });
}

void HyperliquidWebSocketGateway::close() {
  if (!impl_) return;
  impl_->serialized([this] {
    if (impl_->closed) return;
    impl_->closed = true;
    impl_->state = Impl::State::closing;
    impl_->reconnect_timer.cancel();
    impl_->connection_timer.cancel();
    impl_->reconnect_scheduled = false;
    std::vector<std::uint64_t> ids;
    ids.reserve(impl_->pending.size());
    for (const auto& [id, entry] : impl_->pending) ids.push_back(id);
    for (const auto id : ids)
      impl_->complete_transport(id, FailureCategory::shutdown,
                                Impl::CompletionKind::shutdown);
    impl_->clear_transport();
  });
}

WebSocketResponseHandling HyperliquidWebSocketGateway::handle_response(
    std::string_view text) {
  return impl_->serialized([this, text] { return impl_->handle_response(text); });
}

WebSocketResponseHandling WebSocketResponseParserTestHarness::ingest(
    HyperliquidWebSocketGateway& gateway, std::string_view text) {
  return gateway.handle_response(text);
}

WebSocketLifecycleSnapshot
HyperliquidWebSocketGateway::lifecycle_snapshot() const noexcept {
  return impl_->serialized([this] { return impl_->lifecycle_snapshot(); });
}

std::size_t HyperliquidWebSocketGateway::reconnect_attempts() const noexcept {
  return impl_->serialized([this] { return impl_->reconnect_attempts; });
}

bool HyperliquidWebSocketGateway::process_scheduled_retry() {
  return impl_->serialized(
      [this] { return impl_->process_scheduled_retry(); });
}

std::size_t HyperliquidWebSocketGateway::pending_size() const noexcept {
  return impl_->serialized([this] { return impl_->pending.size(); });
}

std::size_t HyperliquidWebSocketGateway::pending_write_size() const noexcept {
  return impl_->serialized([this] {
    return impl_->write_queue.size() + (impl_->write_active ? 1U : 0U);
  });
}

const WebSocketConfig& HyperliquidWebSocketGateway::config() const noexcept {
  return impl_->config;
}

std::optional<SubmissionPhase>
HyperliquidWebSocketGateway::submission_phase(
    std::uint64_t transport_id) const noexcept {
  return impl_->serialized(
      [this, transport_id] { return impl_->submission_phase(transport_id); });
}

std::size_t HyperliquidWebSocketGateway::tombstone_size() const noexcept {
  return impl_->serialized([this] { return impl_->tombstones.size(); });
}

WebSocketTlsPolicySnapshot
HyperliquidWebSocketGateway::tls_policy_snapshot() const {
  return impl_->serialized([this] {
    return WebSocketTlsPolicySnapshot{true, true, true,
                                      impl_->config.endpoint.host};
  });
}

void HyperliquidWebSocketGateway::simulate_transport_failure(
    FailureCategory category) {
  impl_->serialized([this, category]() mutable {
    if (category != FailureCategory::timeout &&
        category != FailureCategory::dns && category != FailureCategory::tcp &&
        category != FailureCategory::tls &&
        category != FailureCategory::websocket) {
      category = FailureCategory::websocket;
    }
    impl_->on_transport_failure(category);
  });
}

}  // namespace hyperliquid
