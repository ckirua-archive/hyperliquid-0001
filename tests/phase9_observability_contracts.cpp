#include "health.hpp"
#include "health_http.hpp"
#include "metrics.hpp"
#include "observability.hpp"
#include "runtime.hpp"

#include <boost/asio.hpp>
#include <functional>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;

struct HttpResponse {
  int status{};
  std::string body;
};

HttpResponse request(std::uint16_t port, std::string_view method,
                     std::string_view target, std::string_view extra = {}) {
  asio::io_context io;
  tcp::socket socket(io);
  socket.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
  std::string request_text;
  request_text.reserve(method.size() + target.size() + extra.size() + 64U);
  request_text.append(method);
  request_text.push_back(' ');
  request_text.append(target);
  request_text.append(" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n");
  request_text.append(extra);
  request_text.append("\r\n");
  asio::write(socket, asio::buffer(request_text));

  std::string response;
  boost::system::error_code error;
  for (;;) {
    char buffer[1024];
    const std::size_t count = socket.read_some(asio::buffer(buffer), error);
    response.append(buffer, count);
    if (error == asio::error::eof) break;
    assert(!error);
  }

  const std::size_t line_end = response.find("\r\n");
  assert(line_end != std::string::npos);
  std::istringstream status_line(response.substr(0U, line_end));
  std::string version;
  int status = 0;
  status_line >> version >> status;
  const std::size_t body_start = response.find("\r\n\r\n");
  assert(body_start != std::string::npos);
  return HttpResponse{status, response.substr(body_start + 4U)};
}

struct RunningServer {
  asio::io_context io;
  central::HealthHttpServer server;
  std::thread thread;
  RunningServer(std::function<std::string()> live,
                std::function<std::string()> ready,
                std::function<std::string()> metrics,
                std::size_t max_request_bytes = 256U,
                central::HealthHttpStatusProvider lifecycle = {})
      : server(io, central::HealthHttpConfig{"127.0.0.1", 0,
                                               max_request_bytes},
                std::move(live), std::move(ready), std::move(metrics),
                std::move(lifecycle)) {
    assert(server.start());
    thread = std::thread([this] { io.run(); });
    while (server.port() == 0U) std::this_thread::yield();
  }

  ~RunningServer() {
    server.stop();
    io.stop();
    if (thread.joinable()) thread.join();
  }

  RunningServer(const RunningServer&) = delete;
  RunningServer& operator=(const RunningServer&) = delete;
};

void assert_absent(std::string_view value, std::string_view secret) {
  assert(value.find(secret) == std::string_view::npos);
}

void test_health_http_lifecycle_and_statuses() {
  central::HealthState health;
  central::Metrics metrics;
  RunningServer running(
      [&] { return health.live_json(); }, [&] { return health.readiness_json(); },
      [&] { return metrics.metrics_json(); }, 256U,
      [&](std::string_view route) {
        if (route == "/live") return health.is_live() ? 200 : 503;
        if (route == "/ready") return health.is_ready() ? 200 : 503;
        return 200;
      });
  const HttpResponse starting_live = request(running.server.port(), "GET", "/live");
  assert(starting_live.status == 200);
  assert(starting_live.body == health.live_json());
  const HttpResponse metric_response =
      request(running.server.port(), "GET", "/metrics");
  assert(metric_response.status == 200);
  assert(metric_response.body == metrics.metrics_json());

  const HttpResponse starting_ready = request(running.server.port(), "GET", "/ready");
  assert(starting_ready.status == 503);
  assert(starting_ready.body == health.readiness_json());

  assert(health.mark_ready());
  const HttpResponse ready = request(running.server.port(), "GET", "/ready");
  assert(ready.status == 200);
  assert(ready.body == health.readiness_json());

  assert(health.start_draining());
  assert(request(running.server.port(), "GET", "/live").status == 200);
  assert(request(running.server.port(), "GET", "/ready").status == 503);

  assert(health.mark_stopped());
  assert(request(running.server.port(), "GET", "/live").status == 503);
  assert(request(running.server.port(), "GET", "/ready").status == 503);
}

void test_health_http_deterministic_errors_and_stop() {
  central::HealthState health;
  RunningServer running([&] { return health.live_json(); },
                        [&] { return health.readiness_json(); }, [] {
                          return std::string{"{\"metrics\":true}"};
                        },
                        64U);
  const std::uint16_t port = running.server.port();

  const HttpResponse not_found = request(port, "GET", "/missing");
  assert(not_found.status == 404);
  assert(not_found.body == R"({"error":"not_found"})");

  const HttpResponse method_not_allowed = request(port, "POST", "/live");
  assert(method_not_allowed.status == 405);
  assert(method_not_allowed.body == R"({"error":"method_not_allowed"})");

  const HttpResponse too_large = request(
      port, "GET", "/live", "X-Request-Padding: 0123456789012345678901234567890123456789\r\n");
  assert(too_large.status == 413);
  assert(too_large.body == R"({"error":"request_too_large"})");

  running.server.stop();
  running.io.stop();
  if (running.thread.joinable()) running.thread.join();
  asio::io_context io;
  tcp::socket socket(io);
  boost::system::error_code error;
  socket.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), error);
  assert(error);
}

void test_metrics_counters_json_and_redaction() {
  central::Metrics metrics;
  metrics.client_connected(3U);
  metrics.request_started(6U);
  metrics.set_queue_depth(7U);
  metrics.record_reconnect_attempt(2U);
  metrics.record_accepted_request(11U);
  metrics.record_rejected_request(4U);
  metrics.record_timeout(5U);
  metrics.set_reconciliation_age_seconds(19U);
  metrics.record_upstream_latency(std::chrono::milliseconds(4));
  metrics.record_upstream_latency(std::chrono::milliseconds(12));

  const central::MetricsSnapshot snapshot = metrics.snapshot();
  assert(snapshot.active_clients == 3U);
  assert(snapshot.queue_depth == 7U);
  assert(snapshot.reconnect_attempts == 2U);
  assert(snapshot.accepted_requests == 11U);
  assert(snapshot.rejected_requests == 4U);
  assert(snapshot.pending_requests == 6U);
  assert(snapshot.timeout_count == 5U);
  assert(snapshot.reconciliation_age_seconds == 19U);
  assert(snapshot.upstream_latency.samples == 2U);
  assert(snapshot.upstream_latency.minimum_nanoseconds == 4000000U);
  assert(snapshot.upstream_latency.maximum_nanoseconds == 12000000U);

  const std::string json = metrics.metrics_json();
  assert(json.find("\"pending_requests\":6") != std::string::npos);
  const std::string expected =
      R"({"active_clients":3,"pending_requests":6,"queue_depth":7,"reconnect_attempts":2,"upstream_latency":{"samples":2,"average_nanoseconds":8000000,"minimum_nanoseconds":4000000,"maximum_nanoseconds":12000000},"accepted_requests":11,"rejected_requests":4,"timeout_count":5,"reconciliation_age_seconds":19,"ingress_messages":0,"auth_failures":0,"rate_limits":0,"upstream_requests":0,"upstream_errors":0,"queue_overflows":0,"backpressure_rejections":0,"duplicate_requests":0,"malformed_requests":0})";
  assert(json == expected);
  assert(json == metrics.metrics_json());
  assert(json.find("\"active_clients\":3") != std::string::npos);
  assert(json.find("\"queue_depth\":7") != std::string::npos);
  assert(json.find("\"reconnect_attempts\":2") != std::string::npos);
  assert(json.find("\"accepted_requests\":11") != std::string::npos);
  assert(json.find("\"rejected_requests\":4") != std::string::npos);
  assert(json.find("\"timeout_count\":5") != std::string::npos);
  assert(json.find("\"reconciliation_age_seconds\":19") != std::string::npos);
  assert(json.find("agent-key-test-sentinel") == std::string::npos);

  assert(json.find("\"token\"") == std::string::npos);
  assert(json.find("\"signature\"") == std::string::npos);
  assert(json.find("\"request_body\"") == std::string::npos);

  const central::MetricsSnapshot legacy{1U, 2U, 3U, 4U, 5U, 6U, 7U, {}, 8U, 9U, 10U};
  assert(legacy.active_clients == 6U);
  assert(legacy.malformed_requests == 10U);
  assert(legacy.queue_depth == 0U);
  central::MetricsSnapshot aggregate{};
  aggregate.active_clients = 1U;
  aggregate.queue_depth = 2U;
  aggregate.reconnect_attempts = 3U;
  assert(aggregate.active_clients == 1U);
  assert(aggregate.queue_depth == 2U);
  assert(aggregate.reconnect_attempts == 3U);

  metrics.reset();
  const auto reset = metrics.snapshot();
  assert(reset.pending_requests == 0U);
  assert(reset.queue_depth == 0U);
  assert(reset.reconnect_attempts == 0U);
  assert(reset.accepted_requests == 0U);
  assert(reset.rejected_requests == 0U);
  assert(reset.timeout_count == 0U);
  assert(reset.reconciliation_age_seconds == 0U);
}
void test_event_logger_id_escaping_and_secret_redaction() {
  struct Sink {
    std::string* output;
    void write(std::string_view json) { output->assign(json); }
  };
  std::string output;
  Sink sink{&output};
  central::EventLogger logger(sink);
  logger.log(central::Severity::Info, "request-event",
             {{"request_id", "req-\\\"42"},
              {"event_id", "evt-42"},
              {"token", "credential-secret"},
              {"private_key", "private-secret"},
              {"signature", "signed-payload"}});
  assert(output.find("\"request_id\"") != std::string::npos);
  assert(output.find("\"event_id\":\"evt-42\"") != std::string::npos);
  assert_absent(output, "credential-secret");
  assert_absent(output, "private-secret");
  assert_absent(output, "signed-payload");
  assert(output.find("[REDACTED]") != std::string::npos);
}


hyperliquid::runtime::Config valid_config() {
  hyperliquid::runtime::Config config;
  config.user = "0123456789abcdef0123456789abcdef01234567";
  config.agent_address = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
  config.agent_key = "config-secret-sentinel";
  config.network = hyperliquid::runtime::Network::testnet;
  config.endpoints.info = "https://api.hyperliquid-testnet.xyz/info";
  config.endpoints.exchange = "https://api.hyperliquid-testnet.xyz/exchange";
  config.endpoints.websocket = "wss://api.hyperliquid-testnet.xyz/ws";
  config.endpoint_host = "api.hyperliquid-testnet.xyz";
  config.endpoint_port = "443";
  config.endpoint_target = "/info";
  config.max_reconnect_attempts = 5U;
  config.reconnect_initial_backoff = std::chrono::milliseconds{10};
  config.reconnect_max_backoff = std::chrono::milliseconds{1000};
  config.rate_limit = 10.0;
  config.rate_burst = 20.0;
  config.max_queue_depth = 100U;
  config.request_timeout = std::chrono::milliseconds{5000};
  return config;
}

void test_runtime_validation_codes_and_secret_redaction() {
  using namespace hyperliquid::runtime;
  const Config config = valid_config();
  assert(validate_config(config).has_value());

  Config invalid = config;
  invalid.endpoint_host = "bad host with spaces";
  const auto endpoint = validate_config(invalid);
  assert(!endpoint.has_value());
  assert(endpoint.error().code == ConfigErrorCode::invalid_endpoint);
  assert_absent(endpoint.error().message, invalid.agent_key);
  assert_absent(endpoint.error().message, "bad host with spaces");

  invalid = config;
  invalid.max_reconnect_attempts = 0U;
  assert(!validate_config(invalid).has_value());
  assert(validate_config(invalid).error().code == ConfigErrorCode::invalid_reconnect);

  invalid = config;
  invalid.rate_limit = 0U;
  assert(!validate_config(invalid).has_value());
  assert(validate_config(invalid).error().code == ConfigErrorCode::invalid_rate_limit);

  invalid = config;
  invalid.max_queue_depth = 0U;
  assert(!validate_config(invalid).has_value());
  assert(validate_config(invalid).error().code == ConfigErrorCode::invalid_queue);

  invalid = config;
  invalid.request_timeout = std::chrono::milliseconds{0};
  assert(!validate_config(invalid).has_value());
  assert(validate_config(invalid).error().code == ConfigErrorCode::invalid_timeout);
}

}  // namespace

int main() {
  test_health_http_lifecycle_and_statuses();
  test_health_http_deterministic_errors_and_stop();
  test_metrics_counters_json_and_redaction();
  test_event_logger_id_escaping_and_secret_redaction();
  test_runtime_validation_codes_and_secret_redaction();
}
