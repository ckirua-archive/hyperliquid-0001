#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>
#include <openssl/sha.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using hyperliquid::HyperliquidNetwork;
using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;

using namespace std::chrono_literals;

class LifecycleClock final : public central::LifecycleClock {
 public:
  std::chrono::steady_clock::time_point now() const noexcept override {
    return {};
  }
};

class LifecycleScheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point,
      std::function<void()> callback) override {
    callbacks_.push_back(std::move(callback));
    return next_id_++;
  }

  void cancel(central::ScheduledTaskId) noexcept override {}

 private:
  central::ScheduledTaskId next_id_{1U};
  std::vector<std::function<void()>> callbacks_;
};

class ZeroJitter final : public central::JitterSource {
 public:
  double next() override { return 0.0; }
};

struct ServingLifecycle {
  ServingLifecycle(std::string account, central::FenceToken fence)
      : coordinator(std::move(account), 7U, clock, scheduler, jitter) {
    coordinator.start();
    apply(central::DependencyEvent::Kind::configuration_validated);
    apply(central::DependencyEvent::Kind::signer_validated);
    apply(central::DependencyEvent::Kind::authentication_validated);
    apply(central::DependencyEvent::Kind::secret_validated);
    apply(central::DependencyEvent::Kind::store_opened);
    apply(central::DependencyEvent::Kind::audit_validated);
    apply(central::DependencyEvent::Kind::writer_lock_acquired);
    auto lease = event(
        central::DependencyEvent::Kind::writer_lease_acquired, 1U);
    lease.fence_token = fence;
    assert(coordinator.on_event(lease) == central::EventDisposition::applied);
    apply(central::DependencyEvent::Kind::private_egress_enabled);
    auto upstream =
        event(central::DependencyEvent::Kind::upstream_connected, 1U);
    upstream.transport_generation = 1U;
    assert(coordinator.on_event(upstream) ==
           central::EventDisposition::applied);
    apply(central::DependencyEvent::Kind::recovery_scan_completed, 1U);
    apply(central::DependencyEvent::Kind::projection_current, 1U);
    apply(central::DependencyEvent::Kind::risk_validated, 1U);
    apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1U);
    auto snapshot =
        event(central::DependencyEvent::Kind::snapshot_committed, 1U);
    snapshot.snapshot_generation = 1U;
    assert(coordinator.on_event(snapshot) ==
           central::EventDisposition::applied);
    assert(coordinator.snapshot().ready);
  }

  central::DependencyEvent event(
      central::DependencyEvent::Kind kind,
      std::uint64_t dependency_generation = 0U) const {
    const auto snapshot = coordinator.snapshot();
    central::DependencyEvent result{
        .kind = kind,
        .lifecycle_generation = snapshot.guards.lifecycle_generation,
        .dependency_generation = dependency_generation,
    };
    if (snapshot.guards.fence_token != central::FenceToken{}) {
      result.fence_token = snapshot.guards.fence_token;
    }
    if (snapshot.guards.transport_generation != 0U) {
      result.transport_generation = snapshot.guards.transport_generation;
    }
    if (snapshot.guards.snapshot_generation != 0U) {
      result.snapshot_generation = snapshot.guards.snapshot_generation;
    }
    return result;
  }

  void apply(central::DependencyEvent::Kind kind,
             std::uint64_t dependency_generation = 0U) {
    assert(coordinator.on_event(event(kind, dependency_generation)) ==
           central::EventDisposition::applied);
  }

  LifecycleClock clock;
  LifecycleScheduler scheduler;
  ZeroJitter jitter;
  central::StartupCoordinator coordinator;
};

hyperliquid::AccountBinding account_binding() {
  auto network = hyperliquid::NetworkId::parse("testnet");
  assert(network.has_value());
  constexpr std::string_view account = "account-A";
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(account.data()), account.size(),
         digest.data());
  hyperliquid::Sha256Digest::Bytes fingerprint{};
  for (std::size_t index = 0U; index < fingerprint.size(); ++index)
    fingerprint[index] = static_cast<std::byte>(digest[index]);
  return hyperliquid::AccountBinding{
      .network = std::move(*network),
      .signer_account_fingerprint =
          hyperliquid::Sha256Digest{fingerprint},
  };
}

hyperliquid::RequestKey request_key(std::string_view suffix) {
  auto principal = central::PrincipalId::parse("principal-a");
  auto request =
      hyperliquid::RequestId::parse(std::string("request-") +
                                    std::string(suffix));
  assert(principal.has_value() && request.has_value());
  return hyperliquid::RequestKey{.principal_id = std::move(*principal),
                                 .request_id = std::move(*request)};
}

hyperliquid::RiskReservationId reservation_id(std::string_view suffix) {
  auto reservation =
      hyperliquid::RiskReservationId::parse(std::string("reservation-") +
                                            std::string(suffix));
  assert(reservation.has_value());
  return std::move(*reservation);
}

class LeaseClock final : public hyperliquid::runtime::LeaseClock {
 public:
  hyperliquid::runtime::LeaseTime now() const noexcept override { return {}; }
};

class EpochLedger final : public hyperliquid::DurableEpochLedger {
 public:
  explicit EpochLedger(hyperliquid::AccountBinding account)
      : account_(std::move(account)) {}

  hyperliquid::StoreResult<std::uint64_t> advance_epoch(
      const hyperliquid::AccountBinding& account,
      std::optional<std::uint64_t>) override {
    assert(account == account_);
    return 7U;
  }

 private:
  hyperliquid::AccountBinding account_;
};

class LeaseDurability final
    : public hyperliquid::runtime::AccountLeaseDurability {
 public:
  explicit LeaseDurability(hyperliquid::AccountBinding account)
      : account_(std::move(account)) {}

  const hyperliquid::AccountBinding& account_binding() const noexcept override {
    return account_;
  }

  std::expected<central::FenceToken, hyperliquid::runtime::LeaseError>
  install_epoch(const hyperliquid::AccountBinding& account,
                std::uint64_t epoch,
                hyperliquid::runtime::LeaseTime) override {
    if (account != account_) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    fence_ = central::FenceToken{.fence_epoch = epoch, .fence_counter = 0U};
    return fence_;
  }

  std::expected<hyperliquid::runtime::LeaseGrant,
                hyperliquid::runtime::LeaseError>
  acquire(const hyperliquid::AccountBinding& account,
          hyperliquid::runtime::LeaseHolderId holder,
          hyperliquid::runtime::HostBootId boot, std::uint64_t installed_epoch,
          hyperliquid::runtime::LeaseTime now,
          std::chrono::milliseconds ttl,
          std::chrono::milliseconds quarantine) override {
    if (account != account_ || installed_epoch != fence_.fence_epoch) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    fence_.fence_counter = 2U;
    grant_ = hyperliquid::runtime::LeaseGrant{
        .account = account_,
        .holder = holder,
        .host_boot = boot,
        .token = fence_,
        .lease_generation = 1U,
        .acquired_at = now,
        .renewed_at = now,
        .expires_at = now + ttl,
        .takeover_not_before = now + ttl + quarantine,
    };
    return *grant_;
  }

  std::expected<hyperliquid::runtime::LeaseGrant,
                hyperliquid::runtime::LeaseError>
  renew(const hyperliquid::runtime::LeaseGrant&,
        hyperliquid::runtime::LeaseTime,
        std::chrono::milliseconds) override {
    return *grant_;
  }

  std::expected<void, hyperliquid::runtime::LeaseError> release(
      const hyperliquid::runtime::LeaseGrant&,
      hyperliquid::runtime::LeaseTime,
      hyperliquid::runtime::LeaseReleaseReason) override {
    return {};
  }

  std::expected<hyperliquid::runtime::LeaseStatus,
                hyperliquid::runtime::LeaseError>
  inspect(const hyperliquid::AccountBinding& account) const override {
    if (account != account_) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    return hyperliquid::runtime::LeaseStatus{
        .grant = grant_, .release_reason = {}, .current_fence = fence_};
  }

 private:
  hyperliquid::AccountBinding account_;
  central::FenceToken fence_{};
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
};

class SubmissionTokenFactory : public hyperliquid::DurableOrderStore {
 public:
  static hyperliquid::SubmissionToken make(
      hyperliquid::AccountBinding account, hyperliquid::RequestKey request,
      central::FenceToken fence) {
    return mint_submission_token(std::move(account), std::move(request), 1U,
                                 fence);
  }
};

struct ProofFixture {
  ProofFixture()
      : account(account_binding()),
        durability(account),
        ledger(account),
        leases(durability, ledger, lease_clock),
        submission_fence(leases),
        lifecycle("account-A",
                  central::FenceToken{.fence_epoch = 7U,
                                      .fence_counter = 2U}) {
    const auto installed = leases.prepare_epoch(std::nullopt);
    assert(installed.has_value());
    hyperliquid::runtime::LeaseHolderId holder;
    holder.bytes.fill(std::byte{0x31});
    hyperliquid::runtime::HostBootId boot;
    boot.bytes.fill(std::byte{0x41});
    auto acquired = leases.acquire(holder, boot);
    assert(acquired.has_value());
    grant.emplace(std::move(*acquired));
    assert((grant->token ==
            central::FenceToken{.fence_epoch = 7U, .fence_counter = 2U}));
  }

  central::LifecycleWritePermit lifecycle_permit() {
    auto permit = lifecycle.coordinator.write_gate().try_acquire();
    assert(permit.has_value());
    return std::move(*permit);
  }

  hyperliquid::runtime::FencedSubmissionPermit fenced_permit(
      const hyperliquid::RequestKey& request,
      const hyperliquid::RiskReservationId& reservation) {
    auto permit = submission_fence.issue(
        *grant, 7U, request, reservation,
        hyperliquid::runtime::AccountLeaseStore::submission_minimum_remaining);
    assert(permit.has_value());
    return std::move(*permit);
  }

  hyperliquid::SubmissionToken submission_token(
      const hyperliquid::RequestKey& request) {
    return SubmissionTokenFactory::make(account, request, grant->token);
  }

  hyperliquid::SubmissionContext context(
      const hyperliquid::RequestKey& request,
      std::string client_order_id = "client-order-a") {
    return hyperliquid::SubmissionContext{
        .correlation =
            hyperliquid::OutcomeCorrelation{
                .principal_id = request.principal_id,
                .request_id = std::string(request.request_id.value()),
                .client_order_id = std::move(client_order_id),
                .exchange_order_id = std::nullopt,
                .transport_id = 0U,
            },
        .kind = hyperliquid::OrderGatewayEventKind::placement,
        .phase = hyperliquid::SubmissionPhase::queued,
        .requested_quantities = {},
        .last_exchange_sequence = std::nullopt,
        .last_committed_outcome = std::nullopt,
    };
  }
  void submit(
      HyperliquidWebSocketGateway& gateway, std::string_view suffix,
      std::function<void(hyperliquid::NormalizedOrderOutcome)> callback) {
    const auto request = request_key(suffix);
    const auto reservation = reservation_id(suffix);
    gateway.submit("{}", "signature", context(request), lifecycle_permit(),
                   fenced_permit(request, reservation),
                   submission_token(request), std::move(callback));
  }

  hyperliquid::AccountBinding account;
  LeaseClock lease_clock;
  LeaseDurability durability;
  EpochLedger ledger;
  hyperliquid::runtime::AccountLeaseStore leases;
  hyperliquid::runtime::SubmissionFence submission_fence;
  ServingLifecycle lifecycle;
  std::optional<hyperliquid::runtime::LeaseGrant> grant;
};

WebSocketConfig no_network_config() {
  WebSocketConfig config;
  // The io_context is deliberately never run in these tests.  This endpoint is
  // also non-routable by construction, so the contract suite cannot reach an
  // exchange even if a future implementation starts work eagerly.
  config.endpoint.host = "websocket-contract.invalid";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  return config;
}

void test_endpoint_selection() {
  const auto mainnet = hyperliquid::websocket_endpoint(HyperliquidNetwork::mainnet);
  assert(mainnet.host == "api.hyperliquid.xyz");
  assert(mainnet.port == "443");
  assert(mainnet.target == "/ws");

  const auto testnet = hyperliquid::websocket_endpoint(HyperliquidNetwork::testnet);
  assert(testnet.host == "api.hyperliquid-testnet.xyz");
  assert(testnet.port == "443");
  assert(testnet.target == "/ws");
}

void test_config_defaults_and_zero_bounds_are_normalized() {
  ProofFixture proofs;
  boost::asio::io_context io;
  WebSocketConfig default_options = no_network_config();
  HyperliquidWebSocketGateway defaults(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(default_options));
  const auto& default_config = defaults.config();
  assert(default_config.max_pending_requests == 128U);
  assert(default_config.first_request_id == 1U);
  assert(default_config.max_reconnect_attempts == 3U);
  assert(default_config.reconnect_initial_backoff == std::chrono::milliseconds{100});
  assert(default_config.reconnect_max_backoff == std::chrono::milliseconds{5000});
  assert(default_config.automatic_reconnect == false);
  assert(default_config.connection_phase_timeout == 5s);
  assert(default_config.max_response_bytes == 64U * 1024U);
  assert(default_config.max_tombstones == 65'536U);
  assert(default_config.tombstone_retention == 15min);

  WebSocketConfig zero = no_network_config();
  zero.max_pending_requests = 0U;
  zero.max_reconnect_attempts = 0U;
  zero.reconnect_initial_backoff = std::chrono::milliseconds{0};
  zero.reconnect_max_backoff = std::chrono::milliseconds{0};
  zero.connection_phase_timeout = 0ms;
  zero.max_response_bytes = 0U;
  zero.max_tombstones = 0U;
  zero.tombstone_retention = 0ms;
  HyperliquidWebSocketGateway normalized(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(zero));
  const auto& config = normalized.config();
  assert(config.max_pending_requests >= 1U);
  assert(config.max_reconnect_attempts == 0U);
  assert(config.reconnect_initial_backoff == std::chrono::milliseconds{1});
  assert(config.reconnect_max_backoff >= config.reconnect_initial_backoff);
  assert(config.connection_phase_timeout == 1ms);
  assert(config.max_response_bytes >= 1U);
  assert(config.max_tombstones >= 1U);
  assert(config.tombstone_retention >= 15min);

  boost::asio::io_context capped_io;
  WebSocketConfig oversized = no_network_config();
  oversized.max_tombstones = 65'537U;
  HyperliquidWebSocketGateway capped(
      capped_io, proofs.lifecycle.coordinator.write_gate(),
      proofs.submission_fence, std::move(oversized));
  assert(capped.config().max_tombstones == 65'536U);
}

void test_post_envelope_keeps_payload_raw_and_escapes_signature() {
  const std::string signature = "quote\" slash\\ line\n\t" + std::string(1, '\x01');
  const auto envelope = hyperliquid::make_post_envelope(
      42U, R"({"action":{"type":"noop"}})", signature);

  const std::string expected =
      R"({"method":"post","id":42,"request":{"type":"action","payload":{"action":{"type":"noop"}},"signature":"quote\" slash\\ line\n\t\u0001"}})";
  assert(envelope == expected);
}

void test_pending_outbox_is_bounded_without_running_io() {
  ProofFixture proofs;
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 2U;
  config.first_request_id = 700U;

  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));
  const auto callback =
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      };
  proofs.submit(gateway, "capacity-1", callback);
  proofs.submit(gateway, "capacity-2", callback);
  assert(gateway.pending_size() == 2U);

  proofs.submit(gateway, "capacity-overflow", callback);
  assert(gateway.pending_size() == 2U);
  assert(results.size() == 1U);
  assert(results.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::rejected);
  assert(results.front().failure_category ==
         hyperliquid::OutcomeFailureCategory::capacity);
  assert(results.front().reason == hyperliquid::OutcomeReason::gateway_capacity);
}

void test_unknown_and_duplicate_response_ids_are_explicit() {
  ProofFixture proofs;
  boost::asio::io_context io;
  auto config = no_network_config();
  config.max_pending_requests = 4U;
  config.first_request_id = 17U;
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  proofs.submit(
      gateway, "correlation",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      });
  assert(gateway.pending_size() == 1U);

  const auto unknown =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":999,"status":"ok"})");
  assert(unknown.status == WebSocketResponseStatus::unknown_id);
  assert(unknown.id == 999U);
  assert(gateway.pending_size() == 1U);
  assert(results.empty());

  const auto delivered =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":17,"status":"ok"})");
  assert(delivered.status == WebSocketResponseStatus::delivered);
  assert(delivered.id == 17U);
  assert(delivered.normalized.has_value());
  assert(delivered.normalized->outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);

  const auto duplicate =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":17,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(duplicate.id == 17U);
  assert(results.size() == 1U);
}

void test_malformed_responses_never_invoke_unrelated_callbacks() {
  ProofFixture proofs;
  boost::asio::io_context io;
  auto config = no_network_config();
  config.first_request_id = 31U;
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  proofs.submit(
      gateway, "malformed",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      });

  const auto missing_id =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(gateway,
                                                               "not-json");
  assert(missing_id.status == WebSocketResponseStatus::malformed);
  assert(missing_id.id == 0U);
  assert(gateway.pending_size() == 1U);
  assert(results.empty());

  const auto malformed_known =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":31,"status":{"unexpected":true}})");
  assert(malformed_known.status == WebSocketResponseStatus::delivered);
  assert(malformed_known.id == 31U);
  assert(malformed_known.normalized.has_value());
  assert(malformed_known.normalized->outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(malformed_known.normalized->reason ==
         hyperliquid::OutcomeReason::malformed_json);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
}

void test_websocket_tls_policy_matches_http_server_identity_policy() {
  ProofFixture proofs;
  boost::asio::io_context io;
  auto config = no_network_config();
  config.endpoint.host = "expected.example";
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  const auto policy = gateway.tls_policy_snapshot();
  assert(policy.verify_peer);
  assert(policy.sni);
  assert(policy.hostname_verification);
  assert(policy.hostname == "expected.example");
}

void test_stale_lifecycle_permit_rejects_before_allocation_or_write() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::size_t writes = 0U;
  auto config = no_network_config();
  config.first_request_id = 900U;
  config.write_observer =
      [&writes](std::uint64_t, std::string_view) { ++writes; };
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  auto lifecycle_permit = proofs.lifecycle_permit();
  const auto serving = proofs.lifecycle.coordinator.snapshot();
  central::DependencyEvent lost{
      .kind = central::DependencyEvent::Kind::writer_lease_lost,
      .lifecycle_generation = serving.guards.lifecycle_generation,
      .dependency_generation = 1U,
      .fence_token = serving.guards.fence_token,
      .transport_generation = serving.guards.transport_generation,
      .snapshot_generation = serving.guards.snapshot_generation,
      .reason = std::nullopt,
  };
  assert(proofs.lifecycle.coordinator.on_event(lost) ==
         central::EventDisposition::applied);

  const auto request = request_key("stale");
  const auto reservation = reservation_id("stale");
  std::vector<hyperliquid::NormalizedOrderOutcome> outcomes;
  gateway.submit(
      "{}", "signature", proofs.context(request),
      std::move(lifecycle_permit),
      proofs.fenced_permit(request, reservation),
      proofs.submission_token(request),
      [&outcomes](hyperliquid::NormalizedOrderOutcome outcome) {
        outcomes.push_back(std::move(outcome));
      });

  io.poll();
  assert(gateway.pending_size() == 0U);
  assert(gateway.pending_write_size() == 0U);
  assert(gateway.tombstone_size() == 0U);
  assert(writes == 0U);
  assert(outcomes.size() == 1U);
  assert(outcomes.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::rejected);
  assert(outcomes.front().source ==
         hyperliquid::OutcomeSource::local_pre_submit);
  assert(!outcomes.front().retryable);
}

void test_close_drains_queued_and_ambiguous_work_once_by_phase() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::size_t writes = 0U;
  auto config = no_network_config();
  config.first_request_id = 1000U;
  config.write_observer =
      [&writes](std::uint64_t, std::string_view) { ++writes; };
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  std::vector<hyperliquid::NormalizedOrderOutcome> outcomes;
  const auto submit = [&](std::string_view suffix) {
    const auto request = request_key(suffix);
    const auto reservation = reservation_id(suffix);
    gateway.submit(
        "{}", "signature", proofs.context(request),
        proofs.lifecycle_permit(), proofs.fenced_permit(request, reservation),
        proofs.submission_token(request),
        [&outcomes](hyperliquid::NormalizedOrderOutcome outcome) {
          outcomes.push_back(std::move(outcome));
        });
  };
  submit("closing-started");
  submit("closing-queued");

  assert(gateway.submission_phase(1000U) ==
         hyperliquid::SubmissionPhase::awaiting_reply);
  assert(gateway.submission_phase(1001U) ==
         hyperliquid::SubmissionPhase::awaiting_reply);
  gateway.close();
  gateway.close();
  io.poll();

  assert(writes == 2U);
  assert(gateway.pending_size() == 0U);
  assert(gateway.pending_write_size() == 0U);
  assert(gateway.tombstone_size() == 2U);
  assert(outcomes.size() == 2U);
  const auto started = std::find_if(
      outcomes.begin(), outcomes.end(), [](const auto& outcome) {
        return outcome.correlation.request_id == "request-closing-started";
      });
  const auto queued = std::find_if(
      outcomes.begin(), outcomes.end(), [](const auto& outcome) {
        return outcome.correlation.request_id == "request-closing-queued";
      });
  assert(started != outcomes.end() && queued != outcomes.end());
  assert(started->outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(started->reconciliation_required);
  assert(!started->retryable);
  assert(queued->outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(queued->reconciliation_required);
  assert(!queued->retryable);
}

void test_late_response_uses_tombstone_without_second_completion() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::vector<std::uint64_t> writes;
  std::vector<hyperliquid::NormalizedOrderOutcome> reconciled;
  auto config = no_network_config();
  config.first_request_id = 1100U;
  config.write_observer = [&writes](std::uint64_t id, std::string_view) {
    writes.push_back(id);
  };
  config.reconciliation_observer =
      [&reconciled](hyperliquid::NormalizedOrderOutcome outcome) {
        reconciled.push_back(std::move(outcome));
      };
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle.coordinator.write_gate(), proofs.submission_fence,
      std::move(config));

  const auto request = request_key("late");
  const auto reservation = reservation_id("late");
  std::vector<hyperliquid::NormalizedOrderOutcome> completions;
  gateway.submit(
      "{}", "signature", proofs.context(request),
      proofs.lifecycle_permit(), proofs.fenced_permit(request, reservation),
      proofs.submission_token(request),
      [&completions](hyperliquid::NormalizedOrderOutcome outcome) {
        completions.push_back(std::move(outcome));
      });
  io.poll();
  assert(writes == std::vector<std::uint64_t>{1100U});
  assert(gateway.submission_phase(1100U) ==
         hyperliquid::SubmissionPhase::awaiting_reply);

  gateway.simulate_transport_failure(
      hyperliquid::FailureCategory::websocket);
  assert(completions.size() == 1U);
  assert(completions.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(gateway.tombstone_size() == 1U);

  const auto late =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(gateway, R"({"id":1100,"status":"ok"})");
  assert(late.status == WebSocketResponseStatus::late_reconciliation);
  assert(late.normalized.has_value());
  assert(reconciled.size() == 1U);
  assert(reconciled.front().source ==
         hyperliquid::OutcomeSource::reconciliation);
  assert(completions.size() == 1U);

  const auto duplicate =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(gateway, R"({"id":1100,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(reconciled.size() == 1U);
  assert(completions.size() == 1U);
}

}  // namespace

int main() {
  test_endpoint_selection();
  test_config_defaults_and_zero_bounds_are_normalized();
  test_post_envelope_keeps_payload_raw_and_escapes_signature();
  test_pending_outbox_is_bounded_without_running_io();
  test_unknown_and_duplicate_response_ids_are_explicit();
  test_malformed_responses_never_invoke_unrelated_callbacks();
  test_websocket_tls_policy_matches_http_server_identity_policy();
  test_stale_lifecycle_permit_rejects_before_allocation_or_write();
  test_close_drains_queued_and_ambiguous_work_once_by_phase();
  test_late_response_uses_tombstone_without_second_completion();
}
