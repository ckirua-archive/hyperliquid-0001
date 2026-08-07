#include "health.hpp"
#include "health_http.hpp"
#include "metrics.hpp"
#include "observability.hpp"
#include "runtime.hpp"
#include "runtime_wiring.hpp"

#include <boost/asio.hpp>
#include <functional>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>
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
  RunningServer(central::HealthHttpProviders providers,
                std::size_t max_request_bytes = 256U)
      : server(io, central::HealthHttpConfig{"127.0.0.1", 0,
                                             max_request_bytes},
               std::move(providers)) {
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

central::LifecycleSnapshot serving_lifecycle_snapshot(
    std::uint64_t publication_sequence);

std::shared_ptr<central::LifecycleSnapshot> lifecycle_snapshot(
    central::LifecycleState state, std::uint64_t publication_sequence) {
  auto snapshot = std::make_shared<central::LifecycleSnapshot>(
      serving_lifecycle_snapshot(publication_sequence));
  snapshot->state = state;
  snapshot->ready = state == central::LifecycleState::serving;
  snapshot->live = state != central::LifecycleState::stopped;
  if (state != central::LifecycleState::serving) {
    // Non-serving publications must carry an explicit readiness reason; an
    // empty reason set is treated as an internal inconsistency by HealthState.
    snapshot->reasons = {central::ReadinessReason::upstream_unavailable};
    if (state == central::LifecycleState::stopped) {
      snapshot->reasons = {central::ReadinessReason::stopped};
    } else if (state == central::LifecycleState::draining) {
      snapshot->reasons = {central::ReadinessReason::draining};
    }
  } else {
    snapshot->reasons.clear();
  }
  return snapshot;
}

void test_health_http_lifecycle_and_statuses() {
  auto starting =
      lifecycle_snapshot(central::LifecycleState::connecting_upstream, 1U);
  central::HealthState health(starting);
  central::Metrics metrics;
  RunningServer running(
      hyperliquid::runtime_wiring::make_health_http_providers(
          health, [&] { return metrics.metrics_json(); }));
  const HttpResponse starting_live =
      request(running.server.port(), "GET", "/live");
  assert(starting_live.status == 200);
  assert(starting_live.body ==
         health.response(central::HealthRoute::live).body);
  const HttpResponse metric_response =
      request(running.server.port(), "GET", "/metrics");
  assert(metric_response.status == 200);
  assert(metric_response.body == metrics.metrics_json());

  const HttpResponse starting_ready =
      request(running.server.port(), "GET", "/ready");
  assert(starting_ready.status == 503);
  assert(starting_ready.body ==
         health.response(central::HealthRoute::ready).body);

  assert(health.publish_lifecycle_snapshot(
      lifecycle_snapshot(central::LifecycleState::serving, 2U)));
  const HttpResponse ready = request(running.server.port(), "GET", "/ready");
  assert(ready.status == 200);
  assert(ready.body == health.response(central::HealthRoute::ready).body);

  assert(health.publish_lifecycle_snapshot(
      lifecycle_snapshot(central::LifecycleState::draining, 3U)));
  assert(request(running.server.port(), "GET", "/live").status == 200);
  assert(request(running.server.port(), "GET", "/ready").status == 503);

  assert(health.publish_lifecycle_snapshot(
      lifecycle_snapshot(central::LifecycleState::stopped, 4U)));
  assert(request(running.server.port(), "GET", "/live").status == 503);
  assert(request(running.server.port(), "GET", "/ready").status == 503);
}

void test_health_http_deterministic_errors_and_stop() {
  auto starting =
      lifecycle_snapshot(central::LifecycleState::connecting_upstream, 1U);
  central::HealthState health(starting);
  RunningServer running(
      hyperliquid::runtime_wiring::make_health_http_providers(
          health, [] { return std::string{"{\"metrics\":true}"}; }),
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
  assert(json == metrics.metrics_json());
  assert(json.find("\"operational\":{") != std::string::npos);
  assert(json.find("\"risk_decisions\":[0,0]") != std::string::npos);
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

central::LifecycleSnapshot serving_lifecycle_snapshot(
    std::uint64_t publication_sequence) {
  central::LifecycleSnapshot snapshot;
  snapshot.state = central::LifecycleState::serving;
  snapshot.ready = true;
  snapshot.publication_sequence = publication_sequence;
  snapshot.active_clients = 17U;
  snapshot.pending_requests = 19U;
  snapshot.guards = central::LifecycleGuards{
      .configuration_valid = true,
      .signer_valid = true,
      .authentication_valid = true,
      .secret_valid = true,
      .store_healthy = true,
      .audit_healthy = true,
      .writer_lock_held = true,
      .writer_lease_held = true,
      .fence_current = true,
      .private_egress_enabled = true,
      .upstream_info_healthy = true,
      .upstream_submission_healthy = true,
      .recovery_scan_complete = true,
      .recovery_work_owned = true,
      .no_unresolved_accepted_or_indeterminate = true,
      .initial_checkpoint_committed = true,
      .reconciliation_fresh = true,
      .projection_within_lag = true,
      .risk_valid = true,
      .kill_switch_disengaged = true,
      .lifecycle_generation = 7U,
      .fence_token = central::FenceToken{11U, 13U},
      .transport_generation = 17U,
      .snapshot_generation = 23U};
  return snapshot;
}

void test_authoritative_lifecycle_publication_is_coherent_and_monotonic() {
  central::Metrics metrics;
  metrics.set_store_healthy(true);
  metrics.set_audit_healthy(true);
  metrics.set_lease_held(true);
  metrics.set_lifecycle_state(central::LifecycleState::serving);
  metrics.set_ready(true);
  assert(metrics.snapshot().operational.ready == 0U);

  const auto serving = serving_lifecycle_snapshot(1U);
  metrics.set_lifecycle_snapshot(serving);
  const auto coherent = metrics.snapshot();
  assert(coherent.active_clients == serving.active_clients);
  assert(coherent.pending_requests == serving.pending_requests);
  assert(coherent.operational.lifecycle_state ==
         static_cast<std::uint64_t>(central::LifecycleState::serving));
  assert(coherent.operational.store_healthy == 1U);
  assert(coherent.operational.audit_healthy == 1U);
  assert(coherent.operational.lease_held == 1U);
  assert(coherent.operational.fence_epoch ==
         serving.guards.fence_token.fence_epoch);
  assert(coherent.operational.fence_counter ==
         serving.guards.fence_token.fence_counter);
  assert(coherent.operational.ready == 1U);

  auto degraded = serving_lifecycle_snapshot(2U);
  degraded.state = central::LifecycleState::degraded;
  degraded.ready = false;
  degraded.guards.store_healthy = false;
  degraded.guards.audit_healthy = false;
  degraded.guards.writer_lease_held = false;
  degraded.guards.fence_current = false;
  degraded.guards.fence_token.fence_counter = 14U;
  metrics.set_lifecycle_snapshot(degraded);

  std::thread stale_promoter(
      [&] { metrics.set_lifecycle_snapshot(serving); });
  std::thread guard_loss([&] {
    metrics.record_store_error(
        hyperliquid::TransactionBoundary::terminal_commit,
        hyperliquid::StoreErrorCode::io);
  });
  stale_promoter.join();
  guard_loss.join();
  const auto final = metrics.snapshot();
  assert(final.operational.ready == 0U);
  assert(final.operational.lifecycle_state ==
         static_cast<std::uint64_t>(central::LifecycleState::degraded));
  assert(final.operational.store_healthy == 0U);
  assert(final.operational.audit_healthy == 0U);
  assert(final.operational.lease_held == 0U);
  assert(final.operational.fence_counter == 14U);
}

void test_bounded_operational_metrics_cover_canonical_states() {
  central::Metrics metrics;
  metrics.record_risk_decision(hyperliquid::risk::RiskDecision::rejected, 2U);
  metrics.record_ingress_message(2U);
  metrics.record_auth_failure(3U);
  metrics.record_rate_limit(5U);
  metrics.record_upstream_request();
  metrics.record_upstream_error(7U);
  metrics.client_connected(11U);
  metrics.request_started(13U);
  metrics.set_queue_depth(17U);
  metrics.record_queue_overflow(19U);
  metrics.record_backpressure_rejection(23U);
  metrics.record_duplicate_request(29U);
  metrics.record_malformed_request(31U);
  metrics.record_reconnect_attempt(37U);
  metrics.record_accepted_request(41U);
  metrics.record_rejected_request(43U);
  metrics.record_timeout(47U);
  metrics.set_reconciliation_age_seconds(53U);
  metrics.record_risk_rejection(
      hyperliquid::risk::RiskCode::principal_exposure_limit);
  metrics.set_risk_disposition(
      hyperliquid::RiskDisposition::submission_unknown, 3U);
  metrics.set_policy_epoch(17U);
  metrics.set_kill_switch_engaged(true);
  metrics.record_order_outcome(
      hyperliquid::CanonicalOrderOutcome::indeterminate,
      hyperliquid::OutcomeSource::reconciliation);
  metrics.record_order_failure(
      hyperliquid::OutcomeReason::reconciliation_unresolved);
  metrics.record_gateway_signal(central::GatewaySignal::tombstone_hit, 4U);
  metrics.record_gateway_signal(central::GatewaySignal::callback_dropped);
  metrics.set_durable_request_state(
      hyperliquid::DurableRequestStatus::uncertain, 5U);
  metrics.set_durable_order_state(
      hyperliquid::DurableClientOrderStatus::submit_armed, 6U);
  metrics.record_store_error(
      hyperliquid::TransactionBoundary::terminal_commit,
      hyperliquid::StoreErrorCode::full);
  metrics.set_durable_tombstones(19U);
  metrics.set_unresolved_recovery_records(7U);
  metrics.set_store_healthy(false);
  metrics.record_lease_signal(central::LeaseSignal::renewed, 8U);
  metrics.record_lease_error(
      hyperliquid::runtime::LeaseError::stale_fence);
  metrics.set_lease_held(false);
  metrics.set_lease_seconds_remaining(2U);
  metrics.set_fence(central::FenceToken{11U, 13U});
  metrics.record_audit_event(
      hyperliquid::runtime::AuditEventType::canonical_outcome_committed);
  metrics.record_audit_failure(
      hyperliquid::runtime::AuditFailureCode::sink_unavailable);
  metrics.record_audit_signal(central::AuditSignal::failed);
  metrics.set_audit_healthy(false);
  metrics.record_lifecycle_transition(central::LifecycleState::degraded);
  metrics.set_ready(false);
  metrics.set_ready(true);
  metrics.record_readiness_reason(
      central::ReadinessReason::durable_store_unavailable);
  metrics.record_recovery_signal(central::RecoverySignal::unresolved, 9U);
  metrics.record_reconciliation_error(
      hyperliquid::ReconciliationErrorCode::contradictory_evidence);
  metrics.set_recovery_queue_depth(10U);
  metrics.record_end_to_end_latency(std::chrono::milliseconds{750});
  metrics.record_lease_renew_latency(std::chrono::milliseconds{5});
  metrics.record_sqlite_transaction_latency(std::chrono::milliseconds{25});
  metrics.record_upstream_latency(std::chrono::milliseconds{10});
  metrics.record_observability_drop(
      central::ObservabilityDropReason::oversized, 3U);
  metrics.record_structured_event(5U);

  for (std::size_t index = 0U;
       index < central::Metrics::max_account_label_slots; ++index) {
    assert(metrics.observe_account_label("account-" + std::to_string(index)));
  }
  constexpr std::string_view adversarial_account =
      "authorization=Bearer-cardinality-secret";
  assert(!metrics.observe_account_label(adversarial_account));
  for (std::size_t index = 0U;
       index < central::Metrics::max_principal_label_slots; ++index) {
    assert(metrics.observe_principal_label("principal-" +
                                           std::to_string(index)));
  }
  constexpr std::string_view adversarial_principal =
      "principal-private-key-sentinel";
  assert(!metrics.observe_principal_label(adversarial_principal));

  const auto snapshot = metrics.snapshot();
  const auto& op = snapshot.operational;
  assert(op.risk_decisions[static_cast<std::size_t>(
             hyperliquid::risk::RiskDecision::rejected)] == 2U);
  assert(op.risk_dispositions[static_cast<std::size_t>(
             hyperliquid::RiskDisposition::submission_unknown)] ==
         3U);
  assert(op.gateway_signals[static_cast<std::size_t>(
             central::GatewaySignal::tombstone_hit)] == 4U);
  assert(op.durable_tombstones == 19U);
  assert(op.unresolved_recovery_records == 7U);
  assert(op.store_healthy == 0U);
  assert(op.audit_healthy == 0U);
  assert(op.ready == 0U);
  assert(op.recovery_queue_depth == 10U);
  assert(op.account_label_slots_used ==
         central::Metrics::max_account_label_slots);
  assert(op.principal_label_slots_used ==
         central::Metrics::max_principal_label_slots);
  assert(op.account_label_overflow == 1U);
  assert(op.principal_label_overflow == 1U);
  assert(op.end_to_end_latency.quantile_upper_bound(95U) == 750'000'000U);
  assert(op.lease_renew_latency.samples == 1U);
  assert(op.sqlite_transaction_latency.samples == 1U);
  central::Metrics readiness;
  readiness.set_store_healthy(true);
  readiness.set_audit_healthy(true);
  readiness.set_lease_held(true);
  readiness.set_lifecycle_state(central::LifecycleState::serving);
  readiness.set_ready(true);
  assert(readiness.snapshot().operational.ready == 0U);
  readiness.record_store_error(
      hyperliquid::TransactionBoundary::terminal_commit,
      hyperliquid::StoreErrorCode::io);
  assert(readiness.snapshot().operational.ready == 0U);

  const std::string json = metrics.metrics_json();
  assert(json == metrics.metrics_json());
  assert(json.find("\"durable_tombstones\":19") != std::string::npos);
  assert(json.find("\"unresolved_recovery_records\":7") !=
         std::string::npos);
  assert(json.find("\"account_label_overflow\":1") != std::string::npos);
  assert_absent(json, adversarial_account);
  assert_absent(json, adversarial_principal);
  const std::string prometheus = metrics.prometheus_text();
  assert(prometheus == metrics.prometheus_text());
  assert(prometheus.find(
             "central_risk_rejections_total{"
             "code=\"risk_principal_exposure_limit\"} 1") !=
         std::string::npos);
  assert(prometheus.find("central_durable_tombstones 19") !=
         std::string::npos);
  assert(prometheus.find(
             "central_gateway_signals_total{"
             "signal=\"tombstone_hit\"} 4") != std::string::npos);
  assert(prometheus.find(
             "central_risk_decisions_total{result=\"rejected\"} 2") !=
         std::string::npos);
  assert(prometheus.find(
             "central_risk_disposition{state=\"submission_unknown\"} 3") !=
         std::string::npos);
  assert(prometheus.find(
             "central_order_outcomes_total{outcome=\"indeterminate\","
             "source=\"reconciliation\"} 1") != std::string::npos);
  assert(prometheus.find(
             "central_order_failures_total{"
             "reason=\"reconciliation_unresolved\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_durable_request_state{state=\"uncertain\"} 5") !=
         std::string::npos);
  assert(prometheus.find(
             "central_durable_order_state{state=\"submit_armed\"} 6") !=
         std::string::npos);
  assert(prometheus.find(
             "central_store_errors_total{boundary=\"terminal_commit\","
             "code=\"full\"} 1") != std::string::npos);
  assert(prometheus.find(
             "central_lease_signals_total{signal=\"renewed\"} 8") !=
         std::string::npos);
  assert(prometheus.find(
             "central_lease_errors_total{code=\"stale_fence\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_audit_events_total{"
             "event=\"canonical_outcome_committed\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_audit_failures_total{code=\"sink_unavailable\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_audit_signals_total{signal=\"failed\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_lifecycle_transitions_total{state=\"degraded\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_readiness_reasons_total{"
             "reason=\"durable_store_unavailable\"} 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_recovery_signals_total{signal=\"unresolved\"} 9") !=
         std::string::npos);
  assert(prometheus.find(
             "central_reconciliation_errors_total{"
             "code=\"contradictory_evidence\"} 1") != std::string::npos);
  assert(prometheus.find(
             "central_observability_drops_total{reason=\"oversized\"} 3") !=
         std::string::npos);
  assert(prometheus.find("central_structured_events_emitted_total 5") !=
         std::string::npos);
  assert(prometheus.find("central_ingress_messages_total 2") !=
         std::string::npos);
  assert(prometheus.find("central_auth_failures_total 3") !=
         std::string::npos);
  assert(prometheus.find("central_rate_limits_total 5") != std::string::npos);
  assert(prometheus.find("central_upstream_requests_total 1") !=
         std::string::npos);
  assert(prometheus.find("central_upstream_errors_total 7") !=
         std::string::npos);
  assert(prometheus.find("central_queue_overflows_total 19") !=
         std::string::npos);
  assert(prometheus.find("central_backpressure_rejections_total 23") !=
         std::string::npos);
  assert(prometheus.find("central_upstream_latency_samples 1") !=
         std::string::npos);
  assert(prometheus.find(
             "central_upstream_latency_total_nanoseconds 10000000") !=
         std::string::npos);
  assert(prometheus.find(
             "central_upstream_latency_average_nanoseconds 10000000") !=
         std::string::npos);
  assert(prometheus.find(
             "central_upstream_latency_minimum_nanoseconds 10000000") !=
         std::string::npos);
  assert(prometheus.find(
             "central_upstream_latency_maximum_nanoseconds 10000000") !=
         std::string::npos);
  assert(prometheus.find("central_duplicate_requests_total 29") !=
         std::string::npos);
  assert(prometheus.find("central_malformed_requests_total 31") !=
         std::string::npos);
  assert(prometheus.find("central_reconnect_attempts_total 37") !=
         std::string::npos);
  assert(prometheus.find("central_accepted_requests_total 41") !=
         std::string::npos);
  assert(prometheus.find("central_rejected_requests_total 43") !=
         std::string::npos);
  assert(prometheus.find("central_timeouts_total 47") != std::string::npos);
  assert(prometheus.find("central_reconciliation_age_seconds 53") !=
         std::string::npos);
  assert(prometheus.find("central_end_to_end_latency_count 1") !=
         std::string::npos);
  assert(prometheus.find("central_upstream_latency_count 1") !=
         std::string::npos);
  assert(prometheus.find("central_lease_renew_latency_count 1") !=
         std::string::npos);
  assert(prometheus.find("central_sqlite_transaction_latency_count 1") !=
         std::string::npos);
  assert_absent(prometheus, adversarial_account);
  assert_absent(prometheus, adversarial_principal);
}

void test_cumulative_metrics_saturate_at_uint64_max() {
  constexpr auto maximum = (std::numeric_limits<std::uint64_t>::max)();
  central::Metrics metrics;
  metrics.record_ingress_message(maximum);
  metrics.record_ingress_message();
  metrics.record_observability_drop(
      central::ObservabilityDropReason::oversized, maximum);
  metrics.record_observability_drop(
      central::ObservabilityDropReason::oversized);
  const auto maximum_duration =
      std::chrono::nanoseconds{(std::numeric_limits<std::int64_t>::max)()};
  metrics.record_end_to_end_latency(maximum_duration);
  metrics.record_end_to_end_latency(maximum_duration);
  metrics.record_end_to_end_latency(maximum_duration);
  const auto snapshot = metrics.snapshot();
  assert(snapshot.ingress_messages == maximum);
  assert(snapshot.operational.observability_drops[static_cast<std::size_t>(
             central::ObservabilityDropReason::oversized)] == maximum);
  assert(snapshot.operational.end_to_end_latency.samples == 3U);
  assert(snapshot.operational.end_to_end_latency.total_nanoseconds == maximum);

  central::FixedLatencySnapshot rank;
  rank.samples = maximum;
  rank.buckets[0] = maximum / 2U;
  rank.buckets[1] = maximum / 2U + 1U;
  assert(rank.quantile_upper_bound(95U) ==
         central::operational_latency_bucket_nanoseconds[1]);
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
  config.signer_secret_ref = "secret://vault/trading/signer@version-7";
  config.durable_database_path = "/var/lib/central-engine/orders.db";
  config.epoch_ledger_path = "/var/lib/central-engine-epoch/epoch.ledger";
  config.risk_config_path = "/etc/central-engine/risk.json";
  config.network = hyperliquid::runtime::Network::testnet;
  config.endpoints = hyperliquid::runtime::endpoints_for(config.network);
  config.endpoint_host = "api.hyperliquid-testnet.xyz";
  config.endpoint_port = "443";
  config.endpoint_target = "/ws";
  config.trusted_proxy_uid = 991U;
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
  assert_absent(endpoint.error().message, invalid.signer_secret_ref);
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
  test_bounded_operational_metrics_cover_canonical_states();
  test_authoritative_lifecycle_publication_is_coherent_and_monotonic();
  test_cumulative_metrics_saturate_at_uint64_max();
  test_event_logger_id_escaping_and_secret_redaction();
  test_runtime_validation_codes_and_secret_redaction();
}
