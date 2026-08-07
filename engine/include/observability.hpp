#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace central {

class Metrics;

// Severity is deliberately a closed set so serialized event records have stable
// spelling across all callers.
enum class Severity {
  trace,
  debug,
  info,
  warning,
  error,
  critical,
  Trace = trace,
  Debug = debug,
  Info = info,
  Warning = warning,
  Error = error,
  Critical = critical,
};
struct EventField {
  std::string_view key;
  std::string_view value;
};

inline constexpr std::size_t structured_event_max_fields = 16U;
inline constexpr std::size_t structured_event_max_key_bytes = 64U;
inline constexpr std::size_t structured_event_max_value_bytes = 256U;
inline constexpr std::size_t structured_event_max_name_bytes = 128U;
inline constexpr std::size_t structured_event_max_json_bytes = 4096U;

// The production event surface has fixed event and detail keys. The legacy
// string-keyed serializer remains available, but applies the same hard bounds
// and denylist before copying any caller-controlled value.
enum class OperationalEvent : std::uint8_t {
  risk,
  lease,
  lifecycle,
  recovery,
  gateway,
  durability,
  audit,
  diagnostic,
  count,
};

enum class OperationalDetailKey : std::uint8_t {
  action,
  audit_result,
  code,
  correlation_hash,
  decision,
  disposition,
  fence_counter,
  fence_epoch,
  lifecycle_state,
  policy_epoch,
  readiness_reason,
  reconciliation_result,
  recovery_state,
  source,
  store_state,
  count,
};

struct OperationalEventField {
  OperationalDetailKey key;
  std::string_view value;
};

[[nodiscard]] constexpr std::string_view to_string(
    OperationalEvent event) noexcept {
  switch (event) {
    case OperationalEvent::risk: return "risk";
    case OperationalEvent::lease: return "lease";
    case OperationalEvent::lifecycle: return "lifecycle";
    case OperationalEvent::recovery: return "recovery";
    case OperationalEvent::gateway: return "gateway";
    case OperationalEvent::durability: return "durability";
    case OperationalEvent::audit: return "audit";
    case OperationalEvent::diagnostic: return "diagnostic";
    case OperationalEvent::count: break;
  }
  return "diagnostic";
}

[[nodiscard]] constexpr std::string_view to_string(
    OperationalDetailKey key) noexcept {
  switch (key) {
    case OperationalDetailKey::action: return "action";
    case OperationalDetailKey::audit_result: return "audit_result";
    case OperationalDetailKey::code: return "code";
    case OperationalDetailKey::correlation_hash: return "correlation_hash";
    case OperationalDetailKey::decision: return "decision";
    case OperationalDetailKey::disposition: return "disposition";
    case OperationalDetailKey::fence_counter: return "fence_counter";
    case OperationalDetailKey::fence_epoch: return "fence_epoch";
    case OperationalDetailKey::lifecycle_state: return "lifecycle_state";
    case OperationalDetailKey::policy_epoch: return "policy_epoch";
    case OperationalDetailKey::readiness_reason: return "readiness_reason";
    case OperationalDetailKey::reconciliation_result: return "reconciliation_result";
    case OperationalDetailKey::recovery_state: return "recovery_state";
    case OperationalDetailKey::source: return "source";
    case OperationalDetailKey::store_state: return "store_state";
    case OperationalDetailKey::count: break;
  }
  return "code";
}

// A sink observes one complete JSON record. Existing write()/emit() overrides
// remain source-compatible. A sink that can fail overrides try_write(); false is
// counted as a sink failure/drop and never affects application state.
class EventSink {
 public:
  virtual ~EventSink() = default;
  virtual void write(std::string_view json) noexcept { emit(json); }
  virtual void emit(std::string_view) noexcept {}
  virtual bool try_write(std::string_view json) noexcept {
    write(json);
    return true;
  }
};

class NoopEventSink final : public EventSink {};

using Field = EventField;
using LogSeverity = Severity;

// Deterministic bounded JSON. Fields are sorted by key/value without changing
// the caller span. Credential/raw-payload/auth-like values are replaced before
// serialization and are never copied into the result.
[[nodiscard]] std::string serialize_event(
    Severity severity, std::string_view event,
    std::span<const EventField> fields = {});
[[nodiscard]] std::string serialize_event(
    Severity severity, std::string_view event,
    std::initializer_list<EventField> fields);
[[nodiscard]] std::string serialize_event(
    Severity severity, OperationalEvent event,
    std::span<const OperationalEventField> fields = {});
[[nodiscard]] std::string serialize_event(
    Severity severity, OperationalEvent event,
    std::initializer_list<OperationalEventField> fields);

struct EventLoggerSnapshot {
  std::uint64_t emitted{};
  std::uint64_t rate_limited{};
  std::uint64_t bounded_drops{};
  std::uint64_t sink_failures{};
};

class EventLogger final {
 public:
  using Callback = void (*)(std::string_view json);
  using Clock = std::chrono::steady_clock;
  static constexpr std::uint64_t repetitive_event_burst = 4U;
  static constexpr auto repetitive_event_window = std::chrono::seconds{60};

  constexpr EventLogger() noexcept = default;
  explicit EventLogger(EventSink& sink) noexcept;
  explicit EventLogger(EventSink* sink) noexcept;
  explicit EventLogger(Callback callback) noexcept;
  EventLogger(EventSink& sink, Metrics& metrics) noexcept;
  EventLogger(EventSink* sink, Metrics& metrics) noexcept;
  EventLogger(Callback callback, Metrics& metrics) noexcept;
  EventLogger(const EventLogger& other) noexcept;
  EventLogger& operator=(const EventLogger& other) noexcept;

  template <typename Sink>
    requires(
        !std::is_same_v<std::remove_cvref_t<Sink>, EventLogger> &&
        (requires(Sink& sink, std::string_view json) { sink.try_write(json); } ||
         requires(Sink& sink, std::string_view json) { sink.write(json); } ||
         requires(Sink& sink, std::string_view json) { sink(json); }))
  explicit EventLogger(Sink& sink) noexcept
      : context_(static_cast<void*>(&sink)), dispatch_(&dispatch_sink<Sink>) {}

  void attach_metrics(Metrics* metrics) noexcept { metrics_ = metrics; }

  void log(Severity severity, std::string_view event,
           std::span<const EventField> fields = {}) const;
  void log(Severity severity, std::string_view event,
           std::initializer_list<EventField> fields) const;
  void log(Severity severity, OperationalEvent event,
           std::span<const OperationalEventField> fields = {}) const;
  void log(Severity severity, OperationalEvent event,
           std::initializer_list<OperationalEventField> fields) const;

  // Repetitive operational diagnostics are capped per fixed event class. The
  // optional timestamp makes boundary behavior deterministic in contract tests.
  [[nodiscard]] bool log_rate_limited(
      Severity severity, OperationalEvent event,
      std::span<const OperationalEventField> fields = {},
      Clock::time_point now = Clock::now()) const;
  [[nodiscard]] bool log_rate_limited(
      Severity severity, OperationalEvent event,
      std::initializer_list<OperationalEventField> fields,
      Clock::time_point now = Clock::now()) const;

  void log_event(Severity severity, std::string_view event,
                 std::span<const EventField> fields = {}) const {
    log(severity, event, fields);
  }
  void log_event(Severity severity, std::string_view event,
                 std::initializer_list<EventField> fields) const {
    log(severity, event, fields);
  }

  [[nodiscard]] bool enabled() const noexcept { return dispatch_ != nullptr; }
  [[nodiscard]] EventLoggerSnapshot snapshot() const noexcept;

 private:
  using Dispatch = bool (*)(void*, std::string_view);

  template <typename Sink>
  static bool dispatch_sink(void* context, std::string_view json) {
    Sink& sink = *static_cast<Sink*>(context);
    if constexpr (requires(Sink& value, std::string_view text) {
                    { value.try_write(text) } -> std::convertible_to<bool>;
                  }) {
      return static_cast<bool>(sink.try_write(json));
    } else if constexpr (requires(Sink& value, std::string_view text) {
                           { value.write(text) } -> std::convertible_to<bool>;
                         }) {
      return static_cast<bool>(sink.write(json));
    } else if constexpr (requires(Sink& value, std::string_view text) {
                           value.write(text);
                         }) {
      sink.write(json);
      return true;
    } else if constexpr (requires(Sink& value, std::string_view text) {
                           { value(text) } -> std::convertible_to<bool>;
                         }) {
      return static_cast<bool>(sink(json));
    } else {
      sink(json);
      return true;
    }
  }

  enum class BoundedDrop : std::uint8_t {
    none,
    too_many_fields,
    oversized,
    invalid_utf8,
  };
  static bool dispatch_callback(void* context, std::string_view json);
  [[nodiscard]] bool dispatch_json(std::string json,
                                   BoundedDrop drop) const;
  [[nodiscard]] bool acquire_rate_slot(OperationalEvent event,
                                       Clock::time_point now) const noexcept;
  void lock_rate_window(std::size_t index) const noexcept;
  void unlock_rate_window(std::size_t index) const noexcept;
  void record_bounded_drop(BoundedDrop drop) const noexcept;
  void record_rate_limited() const noexcept;
  void record_sink_failure() const noexcept;
  void record_emitted() const noexcept;

  static constexpr std::uint64_t kNoWindow =
      (std::numeric_limits<std::uint64_t>::max)();
  void* context_{nullptr};
  Dispatch dispatch_{nullptr};
  Callback callback_{nullptr};
  Metrics* metrics_{nullptr};
  mutable std::atomic<std::uint64_t> emitted_{0};
  mutable std::atomic<std::uint64_t> rate_limited_{0};
  mutable std::atomic<std::uint64_t> bounded_drops_{0};
  mutable std::atomic<std::uint64_t> sink_failures_{0};
  mutable std::array<std::atomic<std::uint64_t>,
                     static_cast<std::size_t>(OperationalEvent::count)>
      rate_window_start_{{kNoWindow, kNoWindow, kNoWindow, kNoWindow,
                          kNoWindow, kNoWindow, kNoWindow, kNoWindow}};
  mutable std::array<std::atomic<std::uint64_t>,
                     static_cast<std::size_t>(OperationalEvent::count)>
      rate_window_emitted_{};
  mutable std::array<std::atomic_flag,
                     static_cast<std::size_t>(OperationalEvent::count)>
      rate_window_locks_{};
};

using StructuredEventLogger = EventLogger;
using StructuredLogger = EventLogger;

}  // namespace central
