#include "observability.hpp"

#include "metrics.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

namespace central {
namespace {

constexpr std::string_view kRedacted = "[REDACTED]";
constexpr std::string_view kInvalid = "[INVALID]";

[[nodiscard]] constexpr std::string_view severity_name(Severity severity) noexcept {
  switch (severity) {
    case Severity::trace: return "trace";
    case Severity::debug: return "debug";
    case Severity::info: return "info";
    case Severity::warning: return "warning";
    case Severity::error: return "error";
    case Severity::critical: return "critical";
  }
  return "unknown";
}

[[nodiscard]] constexpr char ascii_lower(char value) noexcept {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a')
                                      : value;
}

[[nodiscard]] bool contains_ascii_case_insensitive(
    std::string_view value, std::string_view marker) noexcept {
  if (marker.empty() || marker.size() > value.size()) return false;
  for (std::size_t offset = 0; offset + marker.size() <= value.size(); ++offset) {
    bool equal = true;
    for (std::size_t index = 0; index < marker.size(); ++index) {
      if (ascii_lower(value[offset + index]) != marker[index]) {
        equal = false;
        break;
      }
    }
    if (equal) return true;
  }
  return false;
}

[[nodiscard]] bool contains_forbidden_marker(std::string_view value) noexcept {
  constexpr std::array<std::string_view, 20> markers{
      "authorization", "auth_header", "bearer",      "credential",
      "private_key",   "agent_key",   "secret",      "seed",
      "signature",     "signed_action", "signed_json", "token",
      "request_body",  "response_body", "raw_body",   "raw_payload",
      "raw_request",   "raw_response", "http_header", "envelope"};
  for (const auto marker : markers) {
    if (contains_ascii_case_insensitive(value, marker)) return true;
  }
  return false;
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
  const auto* bytes = reinterpret_cast<const unsigned char*>(value.data());
  std::size_t index = 0U;
  while (index < value.size()) {
    const unsigned char first = bytes[index++];
    if (first <= 0x7fU) continue;
    std::size_t continuation = 0U;
    std::uint32_t scalar = 0U;
    if ((first & 0xe0U) == 0xc0U) {
      continuation = 1U;
      scalar = first & 0x1fU;
      if (scalar < 2U) return false;
    } else if ((first & 0xf0U) == 0xe0U) {
      continuation = 2U;
      scalar = first & 0x0fU;
    } else if ((first & 0xf8U) == 0xf0U) {
      continuation = 3U;
      scalar = first & 0x07U;
      if (scalar > 4U) return false;
    } else {
      return false;
    }
    if (index + continuation > value.size()) return false;
    for (std::size_t count = 0; count < continuation; ++count) {
      const unsigned char next = bytes[index++];
      if ((next & 0xc0U) != 0x80U) return false;
      scalar = (scalar << 6U) | (next & 0x3fU);
    }
    if ((continuation == 2U && scalar < 0x800U) ||
        (continuation == 3U && scalar < 0x10000U) ||
        (scalar >= 0xd800U && scalar <= 0xdfffU) || scalar > 0x10ffffU) {
      return false;
    }
  }
  return true;
}

void append_hex_escape(std::string& output, unsigned char value) {
  constexpr std::array<char, 16> hex{
      '0', '1', '2', '3', '4', '5', '6', '7',
      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  output += "\\u00";
  output.push_back(hex[value >> 4U]);
  output.push_back(hex[value & 0x0fU]);
}

void append_json_string(std::string& output, std::string_view value,
                        std::size_t max_input) {
  if (value.size() > max_input) value = value.substr(0U, max_input);
  output.push_back('"');
  for (const unsigned char character : value) {
    switch (character) {
      case '"': output += "\\\""; break;
      case '\\': output += "\\\\"; break;
      case '\b': output += "\\b"; break;
      case '\f': output += "\\f"; break;
      case '\n': output += "\\n"; break;
      case '\r': output += "\\r"; break;
      case '\t': output += "\\t"; break;
      default:
        if (character < 0x20U) append_hex_escape(output, character);
        else output.push_back(static_cast<char>(character));
        break;
    }
  }
  output.push_back('"');
}

[[nodiscard]] std::string_view safe_event_name(std::string_view event) noexcept {
  if (event.size() > structured_event_max_name_bytes) return "truncated_event";
  if (!valid_utf8(event)) return "invalid_event";
  if (contains_forbidden_marker(event)) return "redacted_event";
  return event;
}

[[nodiscard]] std::string_view safe_key(std::string_view key) noexcept {
  if (key.size() > structured_event_max_key_bytes) return "truncated_field";
  return valid_utf8(key) ? key : std::string_view{"invalid_field"};
}

[[nodiscard]] std::string_view safe_value(const EventField& field) noexcept {
  if (field.value.size() > structured_event_max_value_bytes) {
    return "[TRUNCATED]";
  }
  if (field.key.size() > structured_event_max_key_bytes ||
      !valid_utf8(field.value)) {
    return kInvalid;
  }
  if (contains_forbidden_marker(field.key) ||
      contains_forbidden_marker(field.value)) {
    return kRedacted;
  }
  return field.value;
}


}  // namespace

std::string serialize_event(Severity severity, std::string_view event,
                            std::span<const EventField> fields) {
  const std::size_t field_count =
      (std::min)(fields.size(), structured_event_max_fields);
  std::array<std::size_t, structured_event_max_fields> order{};
  for (std::size_t index = 0; index < field_count; ++index) order[index] = index;
  std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(field_count),
            [&fields](std::size_t left, std::size_t right) {
              const EventField& lhs = fields[left];
              const EventField& rhs = fields[right];
              const auto lhs_key =
                  lhs.key.substr(0U, structured_event_max_key_bytes);
              const auto rhs_key =
                  rhs.key.substr(0U, structured_event_max_key_bytes);
              if (lhs_key != rhs_key) return lhs_key < rhs_key;
              const auto lhs_value =
                  lhs.value.substr(0U, structured_event_max_value_bytes);
              const auto rhs_value =
                  rhs.value.substr(0U, structured_event_max_value_bytes);
              if (lhs_value != rhs_value) return lhs_value < rhs_value;
              return left < right;
            });

  std::string output;
  output.reserve((std::min)(
      structured_event_max_json_bytes,
      96U + (std::min)(event.size(), structured_event_max_name_bytes) +
          field_count * 64U));
  output += "{\"severity\":";
  append_json_string(output, severity_name(severity), 16U);
  output += ",\"event\":";
  append_json_string(output, safe_event_name(event),
                     structured_event_max_name_bytes);
  output += ",\"fields\":{";

  bool first = true;
  bool truncated = event.size() > structured_event_max_name_bytes ||
                   fields.size() > structured_event_max_fields;
  for (std::size_t position = 0; position < field_count; ++position) {
    const EventField& field = fields[order[position]];
    if (field.key.size() > structured_event_max_key_bytes ||
        field.value.size() > structured_event_max_value_bytes) {
      truncated = true;
    }
    std::string candidate;
    candidate.reserve(96U);
    append_json_string(candidate, safe_key(field.key),
                       structured_event_max_key_bytes);
    candidate.push_back(':');
    append_json_string(candidate, safe_value(field),
                       structured_event_max_value_bytes);
    const std::size_t separator = first ? 0U : 1U;
    if (output.size() + separator + candidate.size() + 2U >
        structured_event_max_json_bytes) {
      truncated = true;
      continue;
    }
    if (!first) output.push_back(',');
    output += candidate;
    first = false;
  }

  if (truncated) {
    constexpr std::string_view marker = "\"details_truncated\":\"true\"";
    const std::size_t separator = first ? 0U : 1U;
    if (output.size() + separator + marker.size() + 2U <=
        structured_event_max_json_bytes) {
      if (!first) output.push_back(',');
      output += marker;
    }
  }
  output += "}}";
  return output;
}

std::string serialize_event(Severity severity, std::string_view event,
                            std::initializer_list<EventField> fields) {
  return serialize_event(severity, event,
                         std::span<const EventField>(fields.begin(), fields.size()));
}

std::string serialize_event(Severity severity, OperationalEvent event,
                            std::span<const OperationalEventField> fields) {
  const std::size_t count =
      (std::min)(fields.size(), structured_event_max_fields);
  std::array<EventField, structured_event_max_fields> converted{};
  for (std::size_t index = 0; index < count; ++index) {
    converted[index] = EventField{to_string(fields[index].key), fields[index].value};
  }
  return serialize_event(severity, to_string(event),
                         std::span<const EventField>(converted.data(), count));
}

std::string serialize_event(
    Severity severity, OperationalEvent event,
    std::initializer_list<OperationalEventField> fields) {
  return serialize_event(
      severity, event,
      std::span<const OperationalEventField>(fields.begin(), fields.size()));
}

EventLogger::EventLogger(EventSink& sink) noexcept
    : context_(static_cast<void*>(&sink)), dispatch_(&dispatch_sink<EventSink>) {}

EventLogger::EventLogger(EventSink* sink) noexcept
    : EventLogger(sink == nullptr ? EventLogger{} : EventLogger(*sink)) {}

EventLogger::EventLogger(Callback callback) noexcept
    : context_(this), dispatch_(callback == nullptr ? nullptr : &dispatch_callback),
      callback_(callback) {}

EventLogger::EventLogger(EventSink& sink, Metrics& metrics) noexcept
    : EventLogger(sink) {
  metrics_ = &metrics;
}

EventLogger::EventLogger(EventSink* sink, Metrics& metrics) noexcept
    : EventLogger(sink) {
  metrics_ = &metrics;
}

EventLogger::EventLogger(Callback callback, Metrics& metrics) noexcept
    : EventLogger(callback) {
  metrics_ = &metrics;
}

EventLogger::EventLogger(const EventLogger& other) noexcept
    : context_(other.context_),
      dispatch_(other.dispatch_),
      callback_(other.callback_),
      metrics_(other.metrics_) {
  if (dispatch_ == &dispatch_callback) context_ = this;
  emitted_.store(other.emitted_.load(std::memory_order_relaxed),
                 std::memory_order_relaxed);
  rate_limited_.store(other.rate_limited_.load(std::memory_order_relaxed),
                      std::memory_order_relaxed);
  bounded_drops_.store(other.bounded_drops_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  sink_failures_.store(other.sink_failures_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  for (std::size_t index = 0; index < rate_window_start_.size(); ++index) {
    other.lock_rate_window(index);
    rate_window_start_[index].store(
        other.rate_window_start_[index].load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    rate_window_emitted_[index].store(
        other.rate_window_emitted_[index].load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.unlock_rate_window(index);
  }
}

EventLogger& EventLogger::operator=(const EventLogger& other) noexcept {
  if (this == &other) return *this;
  context_ = other.context_;
  dispatch_ = other.dispatch_;
  callback_ = other.callback_;
  metrics_ = other.metrics_;
  if (dispatch_ == &dispatch_callback) context_ = this;
  emitted_.store(other.emitted_.load(std::memory_order_relaxed),
                 std::memory_order_relaxed);
  rate_limited_.store(other.rate_limited_.load(std::memory_order_relaxed),
                      std::memory_order_relaxed);
  bounded_drops_.store(other.bounded_drops_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  sink_failures_.store(other.sink_failures_.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  for (std::size_t index = 0; index < rate_window_start_.size(); ++index) {
    other.lock_rate_window(index);
    const auto start =
        other.rate_window_start_[index].load(std::memory_order_relaxed);
    const auto emitted =
        other.rate_window_emitted_[index].load(std::memory_order_relaxed);
    other.unlock_rate_window(index);
    lock_rate_window(index);
    rate_window_start_[index].store(start, std::memory_order_relaxed);
    rate_window_emitted_[index].store(emitted, std::memory_order_relaxed);
    unlock_rate_window(index);
  }
  return *this;
}

bool EventLogger::dispatch_callback(void* context, std::string_view json) {
  const auto* logger = static_cast<const EventLogger*>(context);
  logger->callback_(json);
  return true;
}

bool EventLogger::dispatch_json(std::string json, BoundedDrop drop) const {
  if (drop != BoundedDrop::none) record_bounded_drop(drop);
  if (dispatch_ == nullptr) return false;
  bool written = false;
  try {
    written = dispatch_(context_, json);
  } catch (...) {
    written = false;
  }
  if (!written) {
    record_sink_failure();
    return false;
  }
  record_emitted();
  return true;
}

void EventLogger::log(Severity severity, std::string_view event,
                      std::span<const EventField> fields) const {
  if (dispatch_ == nullptr) return;
  BoundedDrop drop = BoundedDrop::none;
  if (fields.size() > structured_event_max_fields) {
    drop = BoundedDrop::too_many_fields;
  } else if (event.size() > structured_event_max_name_bytes) {
    drop = BoundedDrop::oversized;
  } else if (!valid_utf8(event)) {
    drop = BoundedDrop::invalid_utf8;
  }
  for (const auto& field : fields.first(
           (std::min)(fields.size(), structured_event_max_fields))) {
    if (field.key.size() > structured_event_max_key_bytes ||
        field.value.size() > structured_event_max_value_bytes) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::oversized;
    } else if (!valid_utf8(field.key) || !valid_utf8(field.value)) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::invalid_utf8;
    }
  }
  (void)dispatch_json(serialize_event(severity, event, fields), drop);
}

void EventLogger::log(Severity severity, std::string_view event,
                      std::initializer_list<EventField> fields) const {
  log(severity, event,
      std::span<const EventField>(fields.begin(), fields.size()));
}

void EventLogger::log(Severity severity, OperationalEvent event,
                      std::span<const OperationalEventField> fields) const {
  if (dispatch_ == nullptr) return;
  BoundedDrop drop = fields.size() > structured_event_max_fields
                         ? BoundedDrop::too_many_fields
                         : BoundedDrop::none;
  for (const auto& field : fields.first(
           (std::min)(fields.size(), structured_event_max_fields))) {
    if (field.value.size() > structured_event_max_value_bytes) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::oversized;
    } else if (!valid_utf8(field.value)) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::invalid_utf8;
    }
  }
  (void)dispatch_json(serialize_event(severity, event, fields), drop);
}

void EventLogger::log(
    Severity severity, OperationalEvent event,
    std::initializer_list<OperationalEventField> fields) const {
  log(severity, event,
      std::span<const OperationalEventField>(fields.begin(), fields.size()));
}

void EventLogger::lock_rate_window(std::size_t index) const noexcept {
  while (rate_window_locks_[index].test_and_set(std::memory_order_acquire)) {
  }
}

void EventLogger::unlock_rate_window(std::size_t index) const noexcept {
  rate_window_locks_[index].clear(std::memory_order_release);
}

bool EventLogger::acquire_rate_slot(OperationalEvent event,
                                    Clock::time_point now) const noexcept {
  const auto index = static_cast<std::size_t>(event);
  if (index >= rate_window_start_.size()) return false;
  const auto raw = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       now.time_since_epoch())
                       .count();
  const std::uint64_t now_ns = raw < 0 ? 0U : static_cast<std::uint64_t>(raw);
  constexpr std::uint64_t window_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          repetitive_event_window)
          .count());

  lock_rate_window(index);
  const auto start =
      rate_window_start_[index].load(std::memory_order_relaxed);
  if (start == kNoWindow || now_ns < start || now_ns - start >= window_ns) {
    rate_window_start_[index].store(now_ns, std::memory_order_relaxed);
    rate_window_emitted_[index].store(1U, std::memory_order_relaxed);
    unlock_rate_window(index);
    return true;
  }
  const auto emitted =
      rate_window_emitted_[index].load(std::memory_order_relaxed);
  if (emitted >= repetitive_event_burst) {
    unlock_rate_window(index);
    return false;
  }
  rate_window_emitted_[index].store(emitted + 1U, std::memory_order_relaxed);
  unlock_rate_window(index);
  return true;
}

bool EventLogger::log_rate_limited(
    Severity severity, OperationalEvent event,
    std::span<const OperationalEventField> fields, Clock::time_point now) const {
  if (!acquire_rate_slot(event, now)) {
    record_rate_limited();
    return false;
  }
  if (dispatch_ == nullptr) return false;
  BoundedDrop drop = fields.size() > structured_event_max_fields
                         ? BoundedDrop::too_many_fields
                         : BoundedDrop::none;
  for (const auto& field : fields.first(
           (std::min)(fields.size(), structured_event_max_fields))) {
    if (field.value.size() > structured_event_max_value_bytes) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::oversized;
    } else if (!valid_utf8(field.value)) {
      if (drop == BoundedDrop::none) drop = BoundedDrop::invalid_utf8;
    }
  }
  return dispatch_json(serialize_event(severity, event, fields), drop);
}

bool EventLogger::log_rate_limited(
    Severity severity, OperationalEvent event,
    std::initializer_list<OperationalEventField> fields,
    Clock::time_point now) const {
  return log_rate_limited(
      severity, event,
      std::span<const OperationalEventField>(fields.begin(), fields.size()), now);
}

EventLoggerSnapshot EventLogger::snapshot() const noexcept {
  return EventLoggerSnapshot{
      emitted_.load(std::memory_order_relaxed),
      rate_limited_.load(std::memory_order_relaxed),
      bounded_drops_.load(std::memory_order_relaxed),
      sink_failures_.load(std::memory_order_relaxed)};
}

void EventLogger::record_bounded_drop(BoundedDrop drop) const noexcept {
  metrics_detail::saturating_add(bounded_drops_, 1U);
  if (metrics_ == nullptr) return;
  switch (drop) {
    case BoundedDrop::too_many_fields:
      metrics_->record_observability_drop(
          ObservabilityDropReason::too_many_fields);
      return;
    case BoundedDrop::invalid_utf8:
      metrics_->record_observability_drop(
          ObservabilityDropReason::invalid_utf8);
      return;
    case BoundedDrop::oversized:
      metrics_->record_observability_drop(ObservabilityDropReason::oversized);
      return;
    case BoundedDrop::none:
      return;
  }
}

void EventLogger::record_rate_limited() const noexcept {
  metrics_detail::saturating_add(rate_limited_, 1U);
  if (metrics_ != nullptr) {
    metrics_->record_observability_drop(ObservabilityDropReason::rate_limited);
  }
}

void EventLogger::record_sink_failure() const noexcept {
  metrics_detail::saturating_add(sink_failures_, 1U);
  if (metrics_ != nullptr) {
    metrics_->record_observability_drop(ObservabilityDropReason::sink_failure);
    metrics_->record_audit_signal(AuditSignal::dropped);
  }
}

void EventLogger::record_emitted() const noexcept {
  metrics_detail::saturating_add(emitted_, 1U);
  if (metrics_ != nullptr) metrics_->record_structured_event();
}

}  // namespace central
