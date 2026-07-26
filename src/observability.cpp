#include "observability.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace central {
namespace {

constexpr std::string_view kRedacted = "[REDACTED]";

[[nodiscard]] constexpr std::string_view severity_name(Severity severity) noexcept {
  switch (severity) {
    case Severity::trace:
      return "trace";
    case Severity::debug:
      return "debug";
    case Severity::info:
      return "info";
    case Severity::warning:
      return "warning";
    case Severity::error:
      return "error";
    case Severity::critical:
      return "critical";
  }
  return "unknown";
}

[[nodiscard]] bool equal_credential_key(std::string_view key,
                                         std::string_view credential) noexcept {
  if (key.size() != credential.size()) {
    return false;
  }
  for (std::size_t i = 0; i < key.size(); ++i) {
    const auto lower = [](char value) noexcept {
      if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
      }
      return value;
    };
    if (lower(key[i]) != credential[i]) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool is_credential_key(std::string_view key) noexcept {
  return equal_credential_key(key, "token") ||
         equal_credential_key(key, "agent_key") ||
         equal_credential_key(key, "private_key") ||
         equal_credential_key(key, "signature");
}

void append_hex_escape(std::string& output, unsigned char value) {
  constexpr std::array<char, 16> hex{
      '0', '1', '2', '3', '4', '5', '6', '7',
      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  output += "\\u00";
  output.push_back(hex[value >> 4U]);
  output.push_back(hex[value & 0x0fU]);
}

void append_json_string(std::string& output, std::string_view value) {
  output.push_back('"');
  for (const unsigned char character : value) {
    switch (character) {
      case '"':
        output += "\\\"";
        break;
      case '\\':
        output += "\\\\";
        break;
      case '\b':
        output += "\\b";
        break;
      case '\f':
        output += "\\f";
        break;
      case '\n':
        output += "\\n";
        break;
      case '\r':
        output += "\\r";
        break;
      case '\t':
        output += "\\t";
        break;
      default:
        if (character < 0x20U) {
          append_hex_escape(output, character);
        } else {
          output.push_back(static_cast<char>(character));
        }
        break;
    }
  }
  output.push_back('"');
}

}  // namespace

std::string serialize_event(Severity severity, std::string_view event,
                            std::span<const EventField> fields) {
  std::vector<std::size_t> order;
  order.reserve(fields.size());
  for (std::size_t index = 0; index < fields.size(); ++index) {
    order.push_back(index);
  }
  std::sort(order.begin(), order.end(), [&fields](std::size_t left,
                                                   std::size_t right) {
    const EventField& lhs = fields[left];
    const EventField& rhs = fields[right];
    if (lhs.key != rhs.key) {
      return lhs.key < rhs.key;
    }
    if (lhs.value != rhs.value) {
      return lhs.value < rhs.value;
    }
    return left < right;
  });

  std::string output;
  output.reserve(32U + event.size());
  output += "{\"severity\":";
  append_json_string(output, severity_name(severity));
  output += ",\"event\":";
  append_json_string(output, event);
  output += ",\"fields\":{";
  for (std::size_t position = 0; position < order.size(); ++position) {
    if (position != 0U) {
      output.push_back(',');
    }
    const EventField& field = fields[order[position]];
    append_json_string(output, field.key);
    output.push_back(':');
    append_json_string(output, is_credential_key(field.key) ? kRedacted
                                                              : field.value);
  }
  output += "}}";
  return output;
}

std::string serialize_event(Severity severity, std::string_view event,
                            std::initializer_list<EventField> fields) {
  return serialize_event(severity, event,
                         std::span<const EventField>(fields.begin(), fields.size()));
}

EventLogger::EventLogger(EventSink& sink) noexcept
    : context_(static_cast<void*>(&sink)), dispatch_(&dispatch_sink<EventSink>) {}

EventLogger::EventLogger(EventSink* sink) noexcept
    : EventLogger(sink == nullptr ? EventLogger{} : EventLogger(*sink)) {}

EventLogger::EventLogger(Callback callback) noexcept
    : context_(this), dispatch_(callback == nullptr ? nullptr : &dispatch_callback),
      callback_(callback) {}

EventLogger::EventLogger(const EventLogger& other) noexcept
    : context_(other.context_), dispatch_(other.dispatch_), callback_(other.callback_) {
  if (dispatch_ == &dispatch_callback) {
    context_ = this;
  }
}

EventLogger& EventLogger::operator=(const EventLogger& other) noexcept {
  if (this != &other) {
    context_ = other.context_;
    dispatch_ = other.dispatch_;
    callback_ = other.callback_;
    if (dispatch_ == &dispatch_callback) {
      context_ = this;
    }
  }
  return *this;
}

void EventLogger::dispatch_callback(void* context, std::string_view json) {
  const auto* logger = static_cast<const EventLogger*>(context);
  logger->callback_(json);
}

void EventLogger::log(Severity severity, std::string_view event,
                      std::span<const EventField> fields) const {
  if (dispatch_ == nullptr) {
    return;
  }
  std::string json = serialize_event(severity, event, fields);
  dispatch_(context_, json);
}

void EventLogger::log(Severity severity, std::string_view event,
                      std::initializer_list<EventField> fields) const {
  log(severity, event,
      std::span<const EventField>(fields.begin(), fields.size()));
}

}  // namespace central
