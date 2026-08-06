#include "observability.hpp"
#include "metrics.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using central::EventField;
using central::EventLogger;
using central::EventSink;
using central::Severity;

void assert_absent(std::string_view output, std::string_view value) {
  assert(output.find(value) == std::string_view::npos);
}

std::size_t count_occurrences(std::string_view output, std::string_view value) {
  std::size_t count = 0U;
  std::size_t offset = 0U;
  while ((offset = output.find(value, offset)) != std::string_view::npos) {
    ++count;
    offset += value.size();
  }
  return count;
}

void test_event_fields_are_sorted_deterministically() {
  const std::array<EventField, 3U> first{{
      {"zeta", "last"},
      {"alpha", "first"},
      {"middle", "value"},
  }};
  const std::array<EventField, 3U> second{{
      {"middle", "value"},
      {"zeta", "last"},
      {"alpha", "first"},
  }};

  const std::string expected =
      R"({"severity":"info","event":"ordering","fields":{"alpha":"first","middle":"value","zeta":"last"}})";
  const std::string first_output = central::serialize_event(
      Severity::Info, "ordering", std::span<const EventField>(first));
  const std::string second_output = central::serialize_event(
      Severity::Info, "ordering", std::span<const EventField>(second));

  assert(first_output == expected);
  assert(second_output == expected);
  assert(first[0].key == "zeta");
  assert(first[1].key == "alpha");
  assert(first[2].key == "middle");
}

void test_json_strings_escape_quotes_slashes_and_controls() {
  const std::string output = central::serialize_event(
      Severity::Debug, "quote\" slash\\ newline\n carriage\r tab\t backspace\b "
                      "formfeed\f unit\x01",
      {{"message", "quote\" slash\\ newline\n carriage\r tab\t backspace\b "
                         "formfeed\f unit\x01"}});

  const std::string expected =
      R"({"severity":"debug","event":"quote\" slash\\ newline\n carriage\r tab\t backspace\b formfeed\f unit\u0001","fields":{"message":"quote\" slash\\ newline\n carriage\r tab\t backspace\b formfeed\f unit\u0001"}})";
  assert(output == expected);
}

void test_credential_fields_are_redacted_case_insensitively() {
  constexpr std::string_view token = "token-sentinel-observability-001";
  constexpr std::string_view agent_key = "agent-key-sentinel-observability-002";
  constexpr std::string_view private_key = "private-key-sentinel-observability-003";
  constexpr std::string_view signature = "signature-sentinel-observability-004";
  constexpr std::string_view visible = "visible-sentinel-observability-005";
  const std::array<EventField, 5U> fields{{
      {"ToKeN", token},
      {"AGENT_KEY", agent_key},
      {"Private_Key", private_key},
      {"sIgNaTuRe", signature},
      {"status", visible},
  }};

  const std::string output = central::serialize_event(
      Severity::Warning, "credential-check",
      std::span<const EventField>(fields));

  assert(count_occurrences(output, "[REDACTED]") == 4U);
  assert(output.find("\"status\":\"visible-sentinel-observability-005\"") !=
         std::string::npos);
  assert_absent(output, token);
  assert_absent(output, agent_key);
  assert_absent(output, private_key);
  assert_absent(output, signature);
}

class RecordingSink final : public EventSink {
 public:
  void write(std::string_view json) noexcept override {
    ++calls;
    latest.assign(json);
  }

  std::size_t calls{0U};
  std::string latest;
};

void test_custom_sink_is_invoked_with_safe_json() {
  constexpr std::string_view token = "sink-token-sentinel-observability-006";
  RecordingSink sink;
  const EventLogger logger(sink);

  assert(logger.enabled());
  logger.log(Severity::Critical, "sink-event", {{"token", token},
                                                   {"status", "accepted"}});

  assert(sink.calls == 1U);
  assert(sink.latest == central::serialize_event(
                            Severity::Critical, "sink-event",
                            {{"token", token}, {"status", "accepted"}}));
  assert(sink.latest.find("\"status\":\"accepted\"") !=
         std::string::npos);
  assert(sink.latest.find("\"token\":\"[REDACTED]\"") !=
         std::string::npos);
  assert_absent(sink.latest, token);
}

void test_raw_payload_and_embedded_secret_markers_are_redacted() {
  constexpr std::string_view bearer = "Bearer top-secret-credential";
  constexpr std::string_view signed_action = R"({"signature":"deadbeef"})";
  const std::string output = central::serialize_event(
      Severity::Error, "gateway-diagnostic",
      {{"message", bearer},
       {"raw_response", "upstream-body-sentinel"},
       {"detail", signed_action},
       {"code", "persistence_unavailable"}});

  assert(count_occurrences(output, "[REDACTED]") == 3U);
  assert_absent(output, bearer);
  assert_absent(output, "upstream-body-sentinel");
  assert_absent(output, signed_action);
  assert(output.find("\"code\":\"persistence_unavailable\"") !=
         std::string::npos);
}

void test_event_detail_count_and_size_are_hard_bounded() {
  std::string oversized(16'384U, 'x');
  std::vector<EventField> fields;
  fields.reserve(64U);
  for (std::size_t index = 0; index < 64U; ++index) {
    fields.push_back(EventField{"bounded", oversized});
  }
  const std::string output = central::serialize_event(
      Severity::Warning, std::string(4'096U, 'e'),
      std::span<const EventField>(fields));
  assert(output.size() <= central::structured_event_max_json_bytes);
  assert(output.find("\"details_truncated\":\"true\"") != std::string::npos);
  assert(output.find(std::string(257U, 'x')) == std::string::npos);
  central::Metrics metrics;
  RecordingSink sink;
  EventLogger logger(sink, metrics);
  logger.log(Severity::Warning, "bounded-event",
             std::span<const EventField>(fields));
  const auto snapshot = metrics.snapshot();
  assert(snapshot.operational.observability_drops[
             static_cast<std::size_t>(
                 central::ObservabilityDropReason::too_many_fields)] == 1U);
  assert(logger.snapshot().bounded_drops == 1U);
}

class FailingSink final : public EventSink {
 public:
  bool try_write(std::string_view) noexcept override {
    ++calls;
    return false;
  }
  std::size_t calls{};
};

void test_rate_limits_and_sink_failures_are_counted() {
  central::Metrics metrics;
  RecordingSink recording;
  EventLogger logger(recording, metrics);
  constexpr auto start = EventLogger::Clock::time_point{};
  for (std::uint64_t index = 0U;
       index < EventLogger::repetitive_event_burst; ++index) {
    assert(logger.log_rate_limited(
        Severity::Warning, central::OperationalEvent::gateway,
        {{central::OperationalDetailKey::code, "unknown_transport_id"}},
        start));
  }
  assert(!logger.log_rate_limited(
      Severity::Warning, central::OperationalEvent::gateway,
      {{central::OperationalDetailKey::code, "unknown_transport_id"}}, start));
  assert(logger.log_rate_limited(
      Severity::Warning, central::OperationalEvent::gateway,
      {{central::OperationalDetailKey::code, "unknown_transport_id"}},
      start + EventLogger::repetitive_event_window));
  const auto logger_snapshot = logger.snapshot();
  assert(logger_snapshot.emitted == 5U);
  assert(logger_snapshot.rate_limited == 1U);
  const auto metrics_snapshot = metrics.snapshot();
  assert(metrics_snapshot.operational.structured_events_emitted == 5U);
  assert(metrics_snapshot.operational.observability_drops[
             static_cast<std::size_t>(
                 central::ObservabilityDropReason::rate_limited)] == 1U);

  FailingSink failing;
  EventLogger failed_logger(failing, metrics);
  failed_logger.log(Severity::Error, central::OperationalEvent::audit,
                    {{central::OperationalDetailKey::code,
                      "sink_unavailable"}});
  assert(failing.calls == 1U);
  assert(failed_logger.snapshot().sink_failures == 1U);
  assert(metrics.snapshot().operational.observability_drops[
             static_cast<std::size_t>(
                 central::ObservabilityDropReason::sink_failure)] == 1U);
}

class AtomicCountingSink final : public EventSink {
 public:
  bool try_write(std::string_view) noexcept override {
    calls.fetch_add(1U, std::memory_order_relaxed);
    return true;
  }

  std::atomic<std::uint64_t> calls{0U};
};

void test_rate_window_rollover_has_atomic_burst_ceiling() {
  AtomicCountingSink sink;
  EventLogger logger(sink);
  constexpr auto start = EventLogger::Clock::time_point{};
  assert(logger.log_rate_limited(Severity::Warning,
                                 central::OperationalEvent::gateway, {},
                                 start));

  constexpr std::size_t participants = 32U;
  std::barrier gate(static_cast<std::ptrdiff_t>(participants));
  std::atomic<std::uint64_t> accepted{0U};
  std::array<std::thread, participants> threads;
  for (auto& thread : threads) {
    thread = std::thread([&] {
      gate.arrive_and_wait();
      if (logger.log_rate_limited(
              Severity::Warning, central::OperationalEvent::gateway, {},
              start + EventLogger::repetitive_event_window)) {
        accepted.fetch_add(1U, std::memory_order_relaxed);
      }
    });
  }
  for (auto& thread : threads) thread.join();

  assert(accepted.load(std::memory_order_relaxed) ==
         EventLogger::repetitive_event_burst);
  assert(sink.calls.load(std::memory_order_relaxed) ==
         EventLogger::repetitive_event_burst + 1U);
}

}  // namespace

int main() {
  test_event_fields_are_sorted_deterministically();
  test_json_strings_escape_quotes_slashes_and_controls();
  test_credential_fields_are_redacted_case_insensitively();
  test_custom_sink_is_invoked_with_safe_json();
  test_raw_payload_and_embedded_secret_markers_are_redacted();
  test_event_detail_count_and_size_are_hard_bounded();
  test_rate_limits_and_sink_failures_are_counted();
  test_rate_window_rollover_has_atomic_burst_ceiling();
}
