#include "hyperliquid_ws.hpp"

#include <boost/asio/io_context.hpp>
#include <openssl/sha.h>

#include <array>

#include <cassert>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <chrono>
#include <cstdint>
#include <string>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketLifecycle;
using hyperliquid::WebSocketResponseStatus;
using namespace std::chrono_literals;

hyperliquid::AccountBinding account_binding() {
  auto network = hyperliquid::NetworkId::parse("testnet");
  assert(network.has_value());
  constexpr std::string_view account = "account-A";
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(account.data()), account.size(),
         digest.data());
  hyperliquid::Sha256Digest::Bytes fingerprint{};
  for (std::size_t index = 0; index < fingerprint.size(); ++index)
    fingerprint[index] = static_cast<std::byte>(digest[index]);
  return hyperliquid::AccountBinding{
      .network = std::move(*network),
      .signer_account_fingerprint = hyperliquid::Sha256Digest{fingerprint}};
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
    if (account != account_)
      return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
    fence_ = central::FenceToken{.fence_epoch = epoch, .fence_counter = 0U};
    return fence_;
  }

  std::expected<hyperliquid::runtime::LeaseGrant,
                hyperliquid::runtime::LeaseError>
  acquire(const hyperliquid::AccountBinding& account,
          hyperliquid::runtime::LeaseHolderId holder,
          hyperliquid::runtime::HostBootId boot, std::uint64_t installed_epoch,
          hyperliquid::runtime::LeaseTime now, std::chrono::milliseconds ttl,
          std::chrono::milliseconds quarantine) override {
    if (account != account_ || installed_epoch != fence_.fence_epoch)
      return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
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
        .takeover_not_before = now + ttl + quarantine};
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
    if (account != account_)
      return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
    return hyperliquid::runtime::LeaseStatus{
        .grant = grant_, .release_reason = {}, .current_fence = fence_};
  }

 private:
  hyperliquid::AccountBinding account_;
  central::FenceToken fence_{};
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
};

class LifecycleClock final : public central::LifecycleClock {
 public:
  std::chrono::steady_clock::time_point now() const noexcept override {
    return {};
  }
};

class Scheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point,
      std::function<void()>) override {
    return next_++;
  }
  void cancel(central::ScheduledTaskId) noexcept override {}

 private:
  central::ScheduledTaskId next_{1U};
};

class ZeroJitter final : public central::JitterSource {
 public:
  double next() override { return 0.0; }
};

class ServingLifecycle final {
 public:
  explicit ServingLifecycle(central::FenceToken fence)
      : coordinator_("account-A", 7U, clock_, scheduler_, jitter_) {
    coordinator_.start();
    apply(central::DependencyEvent::Kind::configuration_validated);
    apply(central::DependencyEvent::Kind::signer_validated);
    apply(central::DependencyEvent::Kind::authentication_validated);
    apply(central::DependencyEvent::Kind::secret_validated);
    apply(central::DependencyEvent::Kind::store_opened);
    apply(central::DependencyEvent::Kind::audit_validated);
    apply(central::DependencyEvent::Kind::writer_lock_acquired);
    apply(central::DependencyEvent::Kind::writer_lease_acquired, 1U, fence);
    apply(central::DependencyEvent::Kind::private_egress_enabled);
    apply(central::DependencyEvent::Kind::upstream_connected, 1U, std::nullopt,
          1U);
    apply(central::DependencyEvent::Kind::recovery_scan_completed, 1U);
    apply(central::DependencyEvent::Kind::projection_current, 1U);
    apply(central::DependencyEvent::Kind::risk_validated, 1U);
    apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1U);
    apply(central::DependencyEvent::Kind::snapshot_committed, 1U, std::nullopt,
          std::nullopt, 1U);
    assert(coordinator_.snapshot().ready);
  }

  central::LifecycleWriteGate& gate() noexcept {
    return coordinator_.write_gate();
  }

 private:
  void apply(central::DependencyEvent::Kind kind,
             std::uint64_t dependency_generation = 0U,
             std::optional<central::FenceToken> fence = std::nullopt,
             std::optional<std::uint64_t> transport = std::nullopt,
             std::optional<std::uint64_t> snapshot = std::nullopt) {
    const auto current = coordinator_.snapshot();
    central::DependencyEvent event{
        .kind = kind,
        .lifecycle_generation = 7U,
        .dependency_generation = dependency_generation};
    event.fence_token =
        fence ? fence
              : (current.guards.fence_token == central::FenceToken{}
                     ? std::nullopt
                     : std::optional{current.guards.fence_token});
    event.transport_generation =
        transport ? transport
                  : (current.guards.transport_generation == 0U
                         ? std::nullopt
                         : std::optional{current.guards.transport_generation});
    event.snapshot_generation =
        snapshot ? snapshot
                 : (current.guards.snapshot_generation == 0U
                        ? std::nullopt
                        : std::optional{current.guards.snapshot_generation});
    assert(coordinator_.on_event(event) ==
           central::EventDisposition::applied);
  }

  LifecycleClock clock_;
  Scheduler scheduler_;
  ZeroJitter jitter_;
  central::StartupCoordinator coordinator_;
};

class TokenFactory final : public hyperliquid::DurableOrderStore {
 public:
  static hyperliquid::SubmissionToken make(
      hyperliquid::AccountBinding account, hyperliquid::RequestKey request,
      central::FenceToken fence) {
    return mint_submission_token(std::move(account), std::move(request), 1U,
                                 fence);
  }
};

class ProofFixture final {
 public:
  ProofFixture()
      : binding_(account_binding()),
        durability_(binding_),
        ledger_(binding_),
        leases_(durability_, ledger_, lease_clock_),
        fence_(leases_) {
    assert(leases_.prepare_epoch(std::nullopt).has_value());
    hyperliquid::runtime::LeaseHolderId holder;
    holder.bytes.fill(std::byte{0x31});
    hyperliquid::runtime::HostBootId boot;
    boot.bytes.fill(std::byte{0x41});
    auto acquired = leases_.acquire(holder, boot);
    assert(acquired.has_value());
    grant_.emplace(std::move(*acquired));
    lifecycle_ = std::make_unique<ServingLifecycle>(grant_->token);
  }

  central::LifecycleWriteGate& lifecycle_gate() noexcept {
    return lifecycle_->gate();
  }
  hyperliquid::runtime::SubmissionFence& submission_fence() noexcept {
    return fence_;
  }

  void submit(
      HyperliquidWebSocketGateway& gateway, std::string_view suffix,
      std::function<void(hyperliquid::NormalizedOrderOutcome)> callback) {
    auto principal = central::PrincipalId::parse("principal-a");
    auto request_id =
        hyperliquid::RequestId::parse("request-" + std::string(suffix));
    auto reservation = hyperliquid::RiskReservationId::parse(
        "reservation-" + std::string(suffix));
    assert(principal.has_value() && request_id.has_value() &&
           reservation.has_value());
    hyperliquid::RequestKey request{.principal_id = *principal,
                                    .request_id = std::move(*request_id)};
    auto lifecycle = lifecycle_->gate().try_acquire();
    auto fenced = fence_.issue(
        *grant_, 7U, request, *reservation,
        hyperliquid::runtime::AccountLeaseStore::submission_minimum_remaining);
    assert(lifecycle.has_value() && fenced.has_value());
    auto token = TokenFactory::make(binding_, request, grant_->token);
    hyperliquid::SubmissionContext context{
        .correlation =
            hyperliquid::OutcomeCorrelation{
                .principal_id = request.principal_id,
                .request_id = std::string(request.request_id.value()),
                .client_order_id = "client-" + std::string(suffix),
                .exchange_order_id = std::nullopt,
                .transport_id = 0U},
        .kind = hyperliquid::OrderGatewayEventKind::placement,
        .phase = hyperliquid::SubmissionPhase::reserved,
        .requested_quantities = {},
        .last_exchange_sequence = std::nullopt,
        .last_committed_outcome = std::nullopt};
    gateway.submit("{}", "signature", std::move(context),
                   std::move(*lifecycle), std::move(*fenced), std::move(token),
                   std::move(callback));
  }

 private:
  hyperliquid::AccountBinding binding_;
  LeaseClock lease_clock_;
  LeaseDurability durability_;
  EpochLedger ledger_;
  hyperliquid::runtime::AccountLeaseStore leases_;
  hyperliquid::runtime::SubmissionFence fence_;
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
  std::unique_ptr<ServingLifecycle> lifecycle_;
};

WebSocketConfig retry_config() {
  WebSocketConfig config;
  // A malformed hostname makes resolver failure local and deterministic;
  // no DNS or exchange connection is needed to exercise the retry seam.
  config.endpoint.host = "[";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  config.first_request_id = 41U;
  config.max_pending_requests = 4U;
  config.automatic_reconnect = true;
  config.max_reconnect_attempts = 2U;
  config.reconnect_initial_backoff = std::chrono::hours{1};
  config.reconnect_max_backoff = std::chrono::hours{1};
  return config;
}
void test_snapshot_retry_seam_retains_pending_requests() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle_gate(), proofs.submission_fence(), retry_config());

  const auto initial = gateway.lifecycle_snapshot();
  assert(initial.status == WebSocketLifecycle::idle);
  assert(initial.reconnect_attempts == 0U);
  assert(!initial.retry_scheduled);

  proofs.submit(
      gateway, "retry",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      });
  assert(gateway.pending_size() == 1U);
  const auto resolving = gateway.lifecycle_snapshot();
  assert(resolving.status == WebSocketLifecycle::reconnecting);
  assert(resolving.reconnect_attempts == 0U);
  assert(!resolving.retry_scheduled);
  assert(!gateway.process_scheduled_retry());

  gateway.close();
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().outcome !=
         hyperliquid::CanonicalOrderOutcome::accepted);
}

void test_pending_response_correlation_survives_retry_and_suppresses_duplicate() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle_gate(), proofs.submission_fence(), retry_config());
  proofs.submit(
      gateway, "correlation",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      });

  const auto delivered =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":41,"status":"ok"})");
  assert(delivered.status == WebSocketResponseStatus::delivered);
  assert(delivered.id == 41U);
  assert(delivered.normalized.has_value());
  assert(delivered.normalized->outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 1U);
  assert(results.front().outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);

  const auto duplicate =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":41,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(duplicate.id == 41U);
  assert(results.size() == 1U);
}

void test_only_proven_prewrite_work_replays_after_generation_change() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::vector<std::uint64_t> writes;
  std::vector<std::pair<std::string, hyperliquid::NormalizedOrderOutcome>>
      results;
  HyperliquidWebSocketGateway* active_gateway = nullptr;
  auto config = retry_config();
  config.first_request_id = 51U;
  config.write_observer =
      [&writes, &results, &active_gateway,
       &proofs](std::uint64_t id, std::string_view) {
        writes.push_back(id);
        if (id != 51U) return;
        proofs.submit(
            *active_gateway, "queued",
            [&results](hyperliquid::NormalizedOrderOutcome result) {
              results.emplace_back("queued", std::move(result));
            });
        active_gateway->simulate_transport_failure(
            hyperliquid::FailureCategory::websocket);
      };
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle_gate(), proofs.submission_fence(),
      std::move(config));
  active_gateway = &gateway;

  proofs.submit(
      gateway, "started",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.emplace_back("started", std::move(result));
      });
  io.poll();
  io.restart();

  // Failure occurs reentrantly while id 51 is write_started and id 52 is
  // queued. Only the request proven not written survives for replay.
  assert(results.size() == 1U);
  assert(results.front().first == "started");
  assert(results.front().second.outcome ==
         hyperliquid::CanonicalOrderOutcome::indeterminate);
  assert(gateway.pending_size() == 1U);
  assert(gateway.lifecycle_snapshot().retry_scheduled);

  assert(gateway.process_scheduled_retry());
  io.poll();
  assert(writes == (std::vector<std::uint64_t>{51U, 52U}));
  assert(gateway.submission_phase(52U) ==
         hyperliquid::SubmissionPhase::awaiting_reply);

  const auto old_generation_response =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":51,"status":"ok"})");
  assert(old_generation_response.status !=
         WebSocketResponseStatus::delivered);
  assert(gateway.pending_size() == 1U);
  assert(results.size() == 1U);

  const auto current =
      hyperliquid::WebSocketResponseParserTestHarness::ingest(
          gateway, R"({"id":52,"status":"ok"})");
  assert(current.status == WebSocketResponseStatus::delivered);
  assert(gateway.pending_size() == 0U);
  assert(results.size() == 2U);
  assert(results.back().first == "queued");
  assert(results.back().second.outcome ==
         hyperliquid::CanonicalOrderOutcome::accepted);

  gateway.simulate_transport_failure(
      hyperliquid::FailureCategory::websocket);
  io.restart();
  io.poll();
  assert(writes == (std::vector<std::uint64_t>{51U, 52U}));
  assert(results.size() == 2U);
}

void test_close_cancels_retry_and_drains_pending_once() {
  ProofFixture proofs;
  boost::asio::io_context io;
  std::vector<hyperliquid::NormalizedOrderOutcome> results;
  HyperliquidWebSocketGateway* active_gateway = nullptr;
  auto config = retry_config();
  config.write_observer =
      [&results, &active_gateway,
       &proofs](std::uint64_t id, std::string_view) {
        if (id != 41U) return;
        proofs.submit(
            *active_gateway, "queued-close",
            [&results](hyperliquid::NormalizedOrderOutcome result) {
              results.push_back(std::move(result));
            });
        active_gateway->simulate_transport_failure(
            hyperliquid::FailureCategory::websocket);
      };
  HyperliquidWebSocketGateway gateway(
      io, proofs.lifecycle_gate(), proofs.submission_fence(),
      std::move(config));
  active_gateway = &gateway;

  proofs.submit(
      gateway, "started-close",
      [&results](hyperliquid::NormalizedOrderOutcome result) {
        results.push_back(std::move(result));
      });
  io.poll();
  io.restart();
  assert(gateway.lifecycle_snapshot().retry_scheduled);
  assert(gateway.pending_size() == 1U);
  gateway.close();
  gateway.close();
  io.poll();

  assert(gateway.lifecycle_snapshot().status ==
         WebSocketLifecycle::closing);
  assert(!gateway.lifecycle_snapshot().retry_scheduled);
  assert(gateway.pending_size() == 0U);
  assert(gateway.pending_write_size() == 0U);
  assert(results.size() == 2U);
  assert(results.front().outcome !=
         hyperliquid::CanonicalOrderOutcome::accepted);
  assert(results.back().outcome !=
         hyperliquid::CanonicalOrderOutcome::accepted);
}


}  // namespace

int main() {
  test_snapshot_retry_seam_retains_pending_requests();
  test_pending_response_correlation_survives_retry_and_suppresses_duplicate();
  test_only_proven_prewrite_work_replays_after_generation_change();
  test_close_cancels_retry_and_drains_pending_once();
}
