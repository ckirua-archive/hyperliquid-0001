#include "account_lease.hpp"
#include "exchange_gateway.hpp"
#include "hyperliquid_ws.hpp"
#include "startup_lifecycle.hpp"

#include <boost/asio/io_context.hpp>
#include <openssl/sha.h>

#include <barrier>
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using hyperliquid::AccountBinding;
using hyperliquid::CanonicalOrderOutcome;
using hyperliquid::FailureCategory;
using hyperliquid::HttpConfig;
using hyperliquid::NormalizedOrderOutcome;
using hyperliquid::OutcomeFailureCategory;
using hyperliquid::OutcomeReason;
using hyperliquid::RequestKey;
using hyperliquid::SubmissionContext;
using hyperliquid::SubmissionPhase;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;
using hyperliquid::runtime::AccountLeaseDurability;
using hyperliquid::runtime::AccountLeaseStore;
using hyperliquid::runtime::FencedSubmissionPermit;
using hyperliquid::runtime::HostBootId;
using hyperliquid::runtime::LeaseClock;
using hyperliquid::runtime::LeaseError;
using hyperliquid::runtime::LeaseGrant;
using hyperliquid::runtime::LeaseHolderId;
using hyperliquid::runtime::LeaseReleaseReason;
using hyperliquid::runtime::LeaseStatus;
using hyperliquid::runtime::LeaseTime;
using hyperliquid::runtime::SubmissionFence;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeGateway;
using hyperliquid::transport::ExchangeRequest;

using CanonicalSubmit = void (hyperliquid::HyperliquidWebSocketGateway::*)(
    std::string, std::string, SubmissionContext,
    central::LifecycleWritePermit, FencedSubmissionPermit,
    hyperliquid::SubmissionToken, hyperliquid::NormalizedOutcomeCallback);
static_assert(requires {
  static_cast<CanonicalSubmit>(
      &hyperliquid::HyperliquidWebSocketGateway::submit);
});
static_assert(!std::is_default_constructible_v<central::LifecycleWritePermit>);
static_assert(!std::is_default_constructible_v<FencedSubmissionPermit>);
static_assert(!std::is_copy_constructible_v<FencedSubmissionPermit>);
static_assert(!std::is_default_constructible_v<hyperliquid::SubmissionToken>);
static_assert(!std::is_copy_constructible_v<hyperliquid::SubmissionToken>);

HttpConfig no_network_config() {
  HttpConfig config;
  config.base_url = "https://?invalid-host";
  config.timeout = 1ms;
  return config;
}

void assert_invalid_http_request(const ExchangeRequest& request,
                                 std::string_view expected_error) {
  const ExchangeGateway gateway(no_network_config());
  const auto response = gateway.submit(request);
  assert(response.id == request.id);
  assert(!response.accepted);
  assert(response.error_category == ExchangeErrorCategory::invalid_request);
  assert(!response.ok());
  assert(response.http_status == 0);
  assert(response.body.empty());
  assert(response.error == expected_error);
}

// Preserve the independent synchronous HTTP/order-domain validation contracts.
void test_http_order_domain_validation_is_unchanged() {
  assert_invalid_http_request(
      {" \t", R"({"action":{"type":"noop"},"nonce":1,"signature":{}})"},
      "exchange request id must not be blank");
  assert_invalid_http_request({"blank-payload", " \n\t"},
                              "signed exchange JSON must not be blank");
  assert_invalid_http_request(
      {"unsigned-json", R"({"action":{"type":"noop"},"nonce":1})"},
      "exchange payload must contain a top-level signature object");

  const ExchangeGateway gateway(no_network_config());
  const ExchangeRequest request{
      "transport-error",
      R"({"action":{"type":"noop"},"nonce":1,"signature":{}})"};
  const auto response = gateway.submit(request);
  assert(response.id == request.id);
  assert(!response.accepted);
  assert(response.error_category == ExchangeErrorCategory::transport_failure);
  assert(response.category() == ExchangeErrorCategory::transport_error);
  assert(response.http_status == 0);
  assert(response.body.empty());
}

AccountBinding account_binding() {
  auto network = hyperliquid::NetworkId::parse("testnet");
  assert(network.has_value());
  constexpr std::string_view account = "account-A";
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(account.data()), account.size(),
         digest.data());
  hyperliquid::Sha256Digest::Bytes fingerprint{};
  for (std::size_t index = 0U; index < fingerprint.size(); ++index)
    fingerprint[index] = static_cast<std::byte>(digest[index]);
  return AccountBinding{.network = std::move(*network),
                        .signer_account_fingerprint =
                            hyperliquid::Sha256Digest{fingerprint}};
}

class TestLeaseClock final : public LeaseClock {
 public:
  [[nodiscard]] LeaseTime now() const noexcept override { return now_; }
  void advance(std::chrono::milliseconds amount) { now_ += amount; }

 private:
  LeaseTime now_{};
};

class TestEpochLedger final : public hyperliquid::DurableEpochLedger {
 public:
  explicit TestEpochLedger(AccountBinding binding)
      : binding_(std::move(binding)) {}

  hyperliquid::StoreResult<std::uint64_t> advance_epoch(
      const AccountBinding& binding,
      std::optional<std::uint64_t> observed) override {
    assert(binding == binding_);
    highest_ = std::max(highest_, observed.value_or(0)) + 1;
    return highest_;
  }

 private:
  AccountBinding binding_;
  std::uint64_t highest_{};
};

class TestLeaseDurability final : public AccountLeaseDurability {
 public:
  explicit TestLeaseDurability(AccountBinding binding)
      : binding_(std::move(binding)) {}

  [[nodiscard]] const AccountBinding& account_binding() const noexcept override {
    return binding_;
  }

  std::expected<central::FenceToken, LeaseError> install_epoch(
      const AccountBinding& binding, std::uint64_t epoch,
      LeaseTime) override {
    if (binding != binding_) return std::unexpected(LeaseError::account_mismatch);
    current_ = {.fence_epoch = epoch, .fence_counter = 0};
    grant_.reset();
    released_.reset();
    return current_;
  }

  std::expected<LeaseGrant, LeaseError> acquire(
      const AccountBinding& binding, LeaseHolderId holder, HostBootId boot,
      std::uint64_t epoch, LeaseTime now, std::chrono::milliseconds ttl,
      std::chrono::milliseconds quarantine) override {
    if (binding != binding_) return std::unexpected(LeaseError::account_mismatch);
    if (epoch != current_.fence_epoch)
      return std::unexpected(LeaseError::stale_epoch);
    ++current_.fence_counter;
    grant_ = LeaseGrant{.account = binding_,
                        .holder = holder,
                        .host_boot = boot,
                        .token = current_,
                        .lease_generation = 1,
                        .acquired_at = now,
                        .renewed_at = now,
                        .expires_at = now + ttl,
                        .takeover_not_before = now + ttl + quarantine};
    released_.reset();
    return *grant_;
  }

  std::expected<LeaseGrant, LeaseError> renew(
      const LeaseGrant& expected, LeaseTime now,
      std::chrono::milliseconds ttl) override {
    if (!grant_ || expected.token != grant_->token)
      return std::unexpected(LeaseError::stale_fence);
    grant_->renewed_at = now;
    grant_->expires_at = now + ttl;
    return *grant_;
  }

  std::expected<void, LeaseError> release(
      const LeaseGrant& expected, LeaseTime,
      LeaseReleaseReason reason) override {
    if (!grant_ || expected.token != grant_->token)
      return std::unexpected(LeaseError::stale_fence);
    released_ = reason;
    return {};
  }

  std::expected<LeaseStatus, LeaseError> inspect(
      const AccountBinding& binding) const override {
    if (binding != binding_) return std::unexpected(LeaseError::account_mismatch);
    return LeaseStatus{.grant = grant_,
                       .release_reason = released_,
                       .current_fence = current_};
  }

 private:
  AccountBinding binding_;
  central::FenceToken current_{};
  std::optional<LeaseGrant> grant_;
  std::optional<LeaseReleaseReason> released_;
};

class TestLifecycleClock final : public central::LifecycleClock {
 public:
  [[nodiscard]] std::chrono::steady_clock::time_point now() const
      noexcept override {
    return {};
  }
};

class TestScheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point,
      std::function<void()>) override {
    return next_++;
  }
  void cancel(central::ScheduledTaskId) noexcept override {}

 private:
  central::ScheduledTaskId next_{1};
};

class TestJitter final : public central::JitterSource {
 public:
  [[nodiscard]] double next() override { return 0.0; }
};

class ServingLifecycle final {
 public:
  ServingLifecycle(std::uint64_t generation, central::FenceToken fence)
      : generation_(generation),
        coordinator_("account-A", generation, clock_, scheduler_, jitter_) {
    coordinator_.start();
    apply(central::DependencyEvent::Kind::configuration_validated);
    apply(central::DependencyEvent::Kind::signer_validated);
    apply(central::DependencyEvent::Kind::authentication_validated);
    apply(central::DependencyEvent::Kind::secret_validated);
    apply(central::DependencyEvent::Kind::store_opened);
    apply(central::DependencyEvent::Kind::audit_validated);
    apply(central::DependencyEvent::Kind::writer_lock_acquired);
    apply(central::DependencyEvent::Kind::writer_lease_acquired, 1, fence);
    apply(central::DependencyEvent::Kind::private_egress_enabled);
    apply(central::DependencyEvent::Kind::upstream_connected, 1, std::nullopt,
          1);
    apply(central::DependencyEvent::Kind::recovery_scan_completed, 1);
    apply(central::DependencyEvent::Kind::projection_current, 1);
    apply(central::DependencyEvent::Kind::risk_validated, 1);
    apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1);
    apply(central::DependencyEvent::Kind::snapshot_committed, 1, std::nullopt,
          std::nullopt, 1);
    assert(coordinator_.snapshot().ready);
  }

  central::LifecycleWriteGate& gate() noexcept {
    return coordinator_.write_gate();
  }

 private:
  void apply(central::DependencyEvent::Kind kind,
             std::uint64_t dependency_generation = 0,
             std::optional<central::FenceToken> fence = std::nullopt,
             std::optional<std::uint64_t> transport = std::nullopt,
             std::optional<std::uint64_t> snapshot = std::nullopt) {
    const auto current = coordinator_.snapshot();
    central::DependencyEvent event{
        .kind = kind,
        .lifecycle_generation = generation_,
        .dependency_generation = dependency_generation};
    event.fence_token = fence ? fence
                              : (current.guards.fence_token == central::FenceToken{}
                                     ? std::nullopt
                                     : std::optional{current.guards.fence_token});
    event.transport_generation =
        transport ? transport
                  : (current.guards.transport_generation == 0
                         ? std::nullopt
                         : std::optional{current.guards.transport_generation});
    event.snapshot_generation =
        snapshot ? snapshot
                 : (current.guards.snapshot_generation == 0
                        ? std::nullopt
                        : std::optional{current.guards.snapshot_generation});
    assert(coordinator_.on_event(event) == central::EventDisposition::applied);
  }

  std::uint64_t generation_;
  TestLifecycleClock clock_;
  TestScheduler scheduler_;
  TestJitter jitter_;
  central::StartupCoordinator coordinator_;
};

class TokenFactory : public hyperliquid::DurableOrderStore {
 public:
  static hyperliquid::SubmissionToken make(AccountBinding account,
                                           RequestKey request,
                                           central::FenceToken fence,
                                           std::uint32_t attempt = 1) {
    return mint_submission_token(std::move(account), std::move(request), attempt,
                                 fence);
  }
};

struct SubmissionProofs {
  central::LifecycleWritePermit lifecycle;
  FencedSubmissionPermit fenced;
  hyperliquid::SubmissionToken token;
};

SubmissionContext submission_context(std::string_view suffix = "1") {
  auto principal = central::PrincipalId::parse("operator-a");
  auto quantity = hyperliquid::parse_decimal_quantity("10");
  assert(principal.has_value() && quantity.has_value());
  return SubmissionContext{
      .correlation =
          hyperliquid::OutcomeCorrelation{
              .principal_id = std::move(*principal),
              .request_id = "request-" + std::string(suffix),
              .client_order_id = "client-" + std::string(suffix),
              .exchange_order_id = std::nullopt,
              .transport_id = 0},
      .kind = hyperliquid::OrderGatewayEventKind::placement,
      .phase = SubmissionPhase::reserved,
      .requested_quantities =
          hyperliquid::OutcomeQuantities{.quantity = std::move(*quantity)},
      .last_exchange_sequence = std::nullopt,
      .last_committed_outcome = std::nullopt};
}

class ProofFixture final {
 public:
  ProofFixture()
      : binding_(account_binding()),
        durability_(binding_),
        ledger_(binding_),
        leases_(durability_, ledger_, lease_clock_),
        fence_(leases_) {
    const auto installed = leases_.prepare_epoch(std::nullopt);
    assert(installed.has_value());
    LeaseHolderId holder;
    holder.bytes.fill(std::byte{0x11});
    HostBootId boot;
    boot.bytes.fill(std::byte{0x22});
    auto acquired = leases_.acquire(holder, boot, 60s, 0ms);
    assert(acquired.has_value());
    grant_.emplace(std::move(*acquired));
    lifecycle_.emplace(lifecycle_generation, grant_->token);
  }

  central::LifecycleWriteGate& lifecycle_gate() noexcept {
    return lifecycle_->gate();
  }
  SubmissionFence& submission_fence() noexcept { return fence_; }

  SubmissionProofs issue(const SubmissionContext& context,
                         std::uint32_t attempt = 1) {
    auto request_id =
        hyperliquid::RequestId::parse(context.correlation.request_id);
    auto reservation = hyperliquid::RiskReservationId::parse(
        "risk-" + context.correlation.request_id);
    assert(request_id.has_value() && reservation.has_value());
    RequestKey request{.principal_id = context.correlation.principal_id,
                       .request_id = std::move(*request_id)};
    auto lifecycle = lifecycle_->gate().try_acquire();
    auto fenced = fence_.issue(*grant_, lifecycle_generation, request,
                               std::move(*reservation), 1ms);
    assert(lifecycle.has_value() && fenced.has_value());
    auto token = TokenFactory::make(binding_, std::move(request), grant_->token,
                                    attempt);
    return SubmissionProofs{std::move(*lifecycle), std::move(*fenced),
                            std::move(token)};
  }

  void revoke_lifecycle() {
    lifecycle_->gate().revoke(central::ReadinessReason::fence_stale);
  }
  void revoke_fence() { leases_.dependency_lost(); }

 private:
  static constexpr std::uint64_t lifecycle_generation = 7;
  AccountBinding binding_;
  TestLeaseClock lease_clock_;
  TestLeaseDurability durability_;
  TestEpochLedger ledger_;
  AccountLeaseStore leases_;
  SubmissionFence fence_;
  std::optional<LeaseGrant> grant_;
  std::optional<ServingLifecycle> lifecycle_;
};

class GatewayHarness final {
 public:
  GatewayHarness(std::size_t max_pending = 8,
                 std::chrono::milliseconds timeout = 30s,
                 bool observe_writes = true)
      : gateway_(io_, proofs_.lifecycle_gate(), proofs_.submission_fence(),
                 config(max_pending, timeout, observe_writes)) {}

  void submit(SubmissionContext context, SubmissionProofs proofs,
              std::function<void(NormalizedOrderOutcome)> callback = {}) {
    gateway_.submit(
        R"({"action":{"type":"noop"}})", "signature", std::move(context),
        std::move(proofs.lifecycle), std::move(proofs.fenced),
        std::move(proofs.token),
        [this, callback = std::move(callback)](NormalizedOrderOutcome outcome) {
          outcomes_.push_back(outcome);
          if (callback) callback(std::move(outcome));
        });
  }

  SubmissionContext submit_current(std::string_view suffix = "1") {
    auto context = submission_context(suffix);
    auto proofs = proofs_.issue(context);
    submit(context, std::move(proofs));
    return context;
  }

  void poll() {
    io_.poll();
    io_.restart();
  }
  void run_for(std::chrono::milliseconds duration) {
    io_.run_for(duration);
    io_.restart();
  }

  ProofFixture& proofs() noexcept { return proofs_; }
  hyperliquid::HyperliquidWebSocketGateway& gateway() noexcept {
    return gateway_;
  }
  std::size_t writes() const noexcept { return writes_; }
  const std::vector<NormalizedOrderOutcome>& outcomes() const noexcept {
    return outcomes_;
  }
  const std::vector<NormalizedOrderOutcome>& reconciliations() const noexcept {
    return reconciliations_;
  }

 private:
  WebSocketConfig config(std::size_t max_pending,
                         std::chrono::milliseconds timeout,
                         bool observe_writes) {
    WebSocketConfig value;
    value.first_request_id = 101;
    value.max_pending_requests = max_pending;
    value.request_timeout = timeout;
    if (observe_writes) {
      value.write_observer =
          [this](std::uint64_t, std::string_view) { ++writes_; };
    }
    value.reconciliation_observer =
        [this](NormalizedOrderOutcome outcome) {
          reconciliations_.push_back(std::move(outcome));
        };
    return value;
  }

  ProofFixture proofs_;
  boost::asio::io_context io_;
  std::size_t writes_{};
  std::vector<NormalizedOrderOutcome> outcomes_;
  std::vector<NormalizedOrderOutcome> reconciliations_;
  hyperliquid::HyperliquidWebSocketGateway gateway_;
};

void assert_prewrite_rejection(GatewayHarness& harness,
                               OutcomeFailureCategory category,
                               OutcomeReason reason) {
  assert(harness.writes() == 0);
  assert(harness.outcomes().size() == 1);
  const auto& outcome = harness.outcomes().front();
  assert(outcome.outcome == CanonicalOrderOutcome::rejected);
  assert(outcome.source == hyperliquid::OutcomeSource::local_pre_submit);
  assert(outcome.failure_category == category);
  assert(outcome.reason == reason);
  assert(!outcome.reconciliation_required);
  assert(outcome.submission_phase == SubmissionPhase::reserved);
  assert(harness.gateway().pending_size() == 0);
  assert(!harness.gateway().submission_phase(101).has_value());
}

void test_current_three_proofs_bind_and_enqueue_exactly_once() {
  GatewayHarness harness;
  harness.submit_current();
  assert(harness.writes() == 0);
  assert(harness.gateway().pending_size() == 1);
  assert(harness.gateway().submission_phase(101) ==
         SubmissionPhase::awaiting_reply);

  harness.poll();
  assert(harness.writes() == 1);
  assert(harness.gateway().submission_phase(101) ==
         SubmissionPhase::awaiting_reply);

  const std::string accepted_frame =
      R"({"id":101,"status":"accepted","request_id":"request-1","client_order_id":"client-1"})";
  const auto delivered = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), accepted_frame);
  assert(delivered.status == WebSocketResponseStatus::delivered);
  assert(delivered.normalized.has_value());
  assert(delivered.normalized->outcome == CanonicalOrderOutcome::accepted);
  assert(delivered.normalized->correlation.transport_id == 101);
  assert(harness.outcomes().size() == 1);
  assert(harness.gateway().pending_size() == 0);
  assert(harness.gateway().tombstone_size() == 1);

  const auto identical = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), accepted_frame);
  assert(identical.status == WebSocketResponseStatus::duplicate_id);
  assert(harness.proofs().lifecycle_gate().is_open());
  assert(harness.reconciliations().empty());

  const auto divergent = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"canceled","request_id":"request-1","client_order_id":"client-1"})");
  assert(divergent.status == WebSocketResponseStatus::duplicate_id);
  assert(!divergent.normalized.has_value());
  assert(harness.outcomes().size() == 1);
  assert(!harness.proofs().lifecycle_gate().is_open());
  assert(harness.reconciliations().size() == 1U);
  assert(harness.reconciliations().front().outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(harness.reconciliations().front().reason ==
         OutcomeReason::reconciliation_unresolved);

  const auto repeated_conflict = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"filled","request_id":"request-1","client_order_id":"client-1"})");
  assert(repeated_conflict.status == WebSocketResponseStatus::duplicate_id);
  assert(harness.reconciliations().size() == 1U);
}

void test_mismatched_stale_and_consumed_proofs_enqueue_nothing() {
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    context.correlation.request_id = "different-request";
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    proofs.lifecycle.account = "account-B";
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    assert(proofs.token.consume());
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    auto consumed =
        harness.proofs().submission_fence().validate_for_enqueue(proofs.fenced);
    assert(consumed.has_value());
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    harness.proofs().revoke_lifecycle();
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::shutdown,
                              OutcomeReason::gateway_shutdown);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context);
    harness.proofs().revoke_fence();
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
  {
    GatewayHarness harness;
    auto context = submission_context();
    auto proofs = harness.proofs().issue(context, 2);
    harness.submit(std::move(context), std::move(proofs));
    harness.poll();
    assert_prewrite_rejection(harness, OutcomeFailureCategory::reservation,
                              OutcomeReason::ownership_conflict);
  }
}

void test_backpressure_precedes_proof_consumption_and_never_writes_second() {
  GatewayHarness harness(1);
  harness.submit_current("1");

  auto second_context = submission_context("2");
  auto second_proofs = harness.proofs().issue(second_context);
  harness.submit(std::move(second_context), std::move(second_proofs));
  assert(harness.outcomes().size() == 1);
  const auto& rejected = harness.outcomes().front();
  assert(rejected.outcome == CanonicalOrderOutcome::rejected);
  assert(rejected.failure_category == OutcomeFailureCategory::capacity);
  assert(rejected.reason == OutcomeReason::gateway_capacity);
  assert(rejected.submission_phase == SubmissionPhase::reserved);

  harness.poll();
  assert(harness.writes() == 1);
  assert(harness.gateway().pending_size() == 1);
}

void test_transport_failure_is_phase_sensitive() {
  {
    GatewayHarness harness(8, 30s, false);
    harness.submit_current();
    harness.gateway().simulate_transport_failure(FailureCategory::tls);
    assert(harness.writes() == 0);
    assert(harness.outcomes().size() == 1);
    const auto& outcome = harness.outcomes().front();
    assert(outcome.outcome == CanonicalOrderOutcome::rejected);
    assert(outcome.failure_category == OutcomeFailureCategory::tls);
    assert(outcome.reason == OutcomeReason::tls_failure);
    assert(!outcome.reconciliation_required);
  }
  {
    GatewayHarness harness;
    harness.submit_current();
    harness.poll();
    harness.gateway().simulate_transport_failure(FailureCategory::tls);
    assert(harness.writes() == 1);
    assert(harness.outcomes().size() == 1);
    const auto& outcome = harness.outcomes().front();
    assert(outcome.outcome == CanonicalOrderOutcome::indeterminate);
    assert(outcome.failure_category == OutcomeFailureCategory::tls);
    assert(outcome.reason == OutcomeReason::tls_failure);
    assert(outcome.reconciliation_required);
  }
}

void test_timeout_then_late_response_completes_client_once() {
  GatewayHarness harness(8, 1ms);
  harness.submit_current();
  harness.run_for(10ms);
  assert(harness.writes() == 1);
  assert(harness.outcomes().size() == 1);
  assert(harness.outcomes().front().outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(harness.outcomes().front().failure_category ==
         OutcomeFailureCategory::timeout);
  assert(harness.outcomes().front().reason == OutcomeReason::response_timeout);
  assert(harness.outcomes().front().reconciliation_required);

  const auto late = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"filled","filled_quantity":"10","sequence":7})");
  assert(late.status == WebSocketResponseStatus::late_reconciliation);
  assert(harness.outcomes().size() == 1);
  assert(harness.reconciliations().size() == 1);
}

void test_prewrite_tombstones_never_accept_late_reconciliation() {
  GatewayHarness harness(8, 30s, false);
  harness.submit_current();
  assert(harness.gateway().submission_phase(101) == SubmissionPhase::queued);
  harness.gateway().simulate_transport_failure(FailureCategory::timeout);
  assert(harness.outcomes().size() == 1U);
  assert(harness.outcomes().front().outcome ==
         CanonicalOrderOutcome::rejected);

  const auto unsolicited = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"filled","filled_quantity":"10","sequence":7})");
  assert(unsolicited.status == WebSocketResponseStatus::duplicate_id);
  assert(!unsolicited.normalized.has_value());
  assert(harness.reconciliations().empty());
  assert(harness.outcomes().size() == 1U);
}

void test_concurrent_submit_timeout_response_race_is_exactly_once_and_bounded() {
  GatewayHarness harness;
  auto context = submission_context();
  auto proofs = harness.proofs().issue(context);
  std::barrier start{3};
  {
    std::jthread submitter(
        [&harness, &start, context = std::move(context),
         proofs = std::move(proofs)]() mutable {
          start.arrive_and_wait();
          harness.submit(std::move(context), std::move(proofs));
        });
    std::jthread timeout([&harness, &start] {
      start.arrive_and_wait();
      harness.gateway().simulate_transport_failure(FailureCategory::timeout);
    });
    std::jthread response([&harness, &start] {
      start.arrive_and_wait();
      (void)hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"accepted","request_id":"request-1","client_order_id":"client-1"})");
    });
  }
  harness.gateway().close();
  assert(harness.outcomes().size() == 1U);
  assert(harness.gateway().pending_size() == 0U);
  assert(harness.gateway().pending_write_size() == 0U);
  assert(harness.gateway().tombstone_size() == 1U);
}

void test_shutdown_and_response_race_has_one_completion() {
  GatewayHarness harness;
  harness.submit_current();
  harness.poll();
  harness.gateway().close();
  harness.poll();
  assert(harness.outcomes().size() == 1);
  assert(harness.outcomes().front().outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(harness.outcomes().front().failure_category ==
         OutcomeFailureCategory::shutdown);
  assert(harness.outcomes().front().reason == OutcomeReason::gateway_shutdown);

  const auto loser = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"rejected","error_code":"margin"})");
  assert(loser.status != WebSocketResponseStatus::delivered);
  assert(harness.outcomes().size() == 1);
}

void test_explicit_rejection_and_ambiguous_delivery_are_distinct() {
  {
    GatewayHarness harness;
    harness.submit_current();
    harness.poll();
    const auto response = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"rejected","error_code":"margin"})");
    assert(response.normalized.has_value());
    assert(response.normalized->outcome == CanonicalOrderOutcome::rejected);
    assert(response.normalized->failure_category ==
           OutcomeFailureCategory::exchange_rejection);
    assert(!response.normalized->reconciliation_required);
  }
  {
    GatewayHarness harness;
    harness.submit_current();
    harness.poll();
    const auto response = hyperliquid::WebSocketResponseParserTestHarness::ingest(harness.gateway(), R"({"id":101,"status":"open","type":"error","error_code":"margin"})");
    assert(response.normalized.has_value());
    assert(response.normalized->outcome ==
           CanonicalOrderOutcome::indeterminate);
    assert(response.normalized->failure_category ==
           OutcomeFailureCategory::malformed_response);
    assert(response.normalized->reconciliation_required);
  }
}

}  // namespace

int main() {
  test_http_order_domain_validation_is_unchanged();
  test_current_three_proofs_bind_and_enqueue_exactly_once();
  test_mismatched_stale_and_consumed_proofs_enqueue_nothing();
  test_backpressure_precedes_proof_consumption_and_never_writes_second();
  test_transport_failure_is_phase_sensitive();
  test_timeout_then_late_response_completes_client_once();
  test_prewrite_tombstones_never_accept_late_reconciliation();
  test_concurrent_submit_timeout_response_race_is_exactly_once_and_bounded();
  test_shutdown_and_response_race_has_one_completion();
  test_explicit_rejection_and_ambiguous_delivery_are_distinct();
}
