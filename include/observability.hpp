#pragma once

#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace central {

// Severity is deliberately a closed set so that serialized event records have
// stable spelling across all callers.
enum class Severity {
  trace,
  debug,
  info,
  warning,
  error,
  critical,

  // Title-case aliases make the enum convenient to use from call sites while
  // retaining one canonical serialized representation.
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

// A sink observes one complete JSON record. It is synchronous and non-owning:
// EventLogger never queues, copies, or retains records. The default methods are
// intentionally no-ops, allowing a caller to override either write() or emit().
class EventSink {
 public:
  virtual ~EventSink() = default;

  virtual void write(std::string_view json) noexcept { emit(json); }
  virtual void emit(std::string_view) noexcept {}
};

class NoopEventSink final : public EventSink {};

using Field = EventField;
using LogSeverity = Severity;

// Serializes one event as deterministic JSON. Fields are sorted by key and then
// value without changing the caller's span. Credential-like field values are
// replaced before serialization and are never copied into the result.
[[nodiscard]] std::string serialize_event(
    Severity severity, std::string_view event,
    std::span<const EventField> fields = {});

[[nodiscard]] std::string serialize_event(
    Severity severity, std::string_view event,
    std::initializer_list<EventField> fields);

class EventLogger final {
 public:
  using Callback = void (*)(std::string_view json);

  // A null sink is the allocation-free no-op/default sink.
  constexpr EventLogger() noexcept = default;
  explicit EventLogger(EventSink& sink) noexcept;
  explicit EventLogger(EventSink* sink) noexcept;
  explicit EventLogger(Callback callback) noexcept;
  EventLogger(const EventLogger& other) noexcept;
  EventLogger& operator=(const EventLogger& other) noexcept;
  template <typename Sink>
    requires(
        !std::is_same_v<std::remove_cvref_t<Sink>, EventLogger> &&
        (requires(Sink& sink, std::string_view json) { sink.write(json); } ||
         requires(Sink& sink, std::string_view json) { sink(json); }))
  explicit EventLogger(Sink& sink) noexcept
      : context_(static_cast<void*>(&sink)), dispatch_(&dispatch_sink<Sink>) {}

  void log(Severity severity, std::string_view event,
           std::span<const EventField> fields = {}) const;

  void log(Severity severity, std::string_view event,
           std::initializer_list<EventField> fields) const;

  void log_event(Severity severity, std::string_view event,
                 std::span<const EventField> fields = {}) const {
    log(severity, event, fields);
  }

  void log_event(Severity severity, std::string_view event,
                 std::initializer_list<EventField> fields) const {
    log(severity, event, fields);
  }

  [[nodiscard]] bool enabled() const noexcept { return dispatch_ != nullptr; }

 private:
  using Dispatch = void (*)(void*, std::string_view);

  template <typename Sink>
  static void dispatch_sink(void* context, std::string_view json) {
    Sink& sink = *static_cast<Sink*>(context);
    if constexpr (requires(Sink& value, std::string_view text) {
                    value.write(text);
                  }) {
      sink.write(json);
    } else {
      sink(json);
    }
  }

  static void dispatch_callback(void* context, std::string_view json);

  void* context_{nullptr};
  Dispatch dispatch_{nullptr};
  Callback callback_{nullptr};
};

using StructuredEventLogger = EventLogger;
using StructuredLogger = EventLogger;

}  // namespace central
