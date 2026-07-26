#include "observability.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <string>
#include <string_view>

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

}  // namespace

int main() {
  test_event_fields_are_sorted_deterministically();
  test_json_strings_escape_quotes_slashes_and_controls();
  test_credential_fields_are_redacted_case_insensitively();
  test_custom_sink_is_invoked_with_safe_json();
}
