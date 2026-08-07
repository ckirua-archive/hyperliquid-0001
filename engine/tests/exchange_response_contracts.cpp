#include "account_lease.hpp"
#include "exchange_gateway.hpp"
#include "hyperliquid_ws.hpp"
#include "startup_lifecycle.hpp"

#include <boost/asio/io_context.hpp>
#include <openssl/sha.h>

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
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using hyperliquid::AccountBinding;
using hyperliquid::CanonicalOrderOutcome;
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
using hyperliquid::runtime::HostBootId;
using hyperliquid::runtime::LeaseClock;
using hyperliquid::runtime::LeaseError;
using hyperliquid::runtime::LeaseGrant;
using hyperliquid::runtime::LeaseHolderId;
using hyperliquid::runtime::LeaseReleaseReason;
using hyperliquid::runtime::LeaseStatus;
using hyperliquid::runtime::LeaseTime;
using hyperliquid::runtime::SubmissionFence;
using hyperliquid::transport::ExchangeDecision;
using hyperliquid::transport::ExchangeErrorCategory;
using hyperliquid::transport::ExchangeGateway;
using hyperliquid::transport::ExchangeRequest;
using hyperliquid::transport::ExchangeResponse;

HttpConfig no_network_config() {
  HttpConfig config;
  config.base_url = "https://?invalid-host";
  config.timeout = 1ms;
  return config;
}

// These HTTP-domain contracts are intentionally retained. The WebSocket
// canonical pipeline below does not reuse the HTTP response model or its body.
void test_http_accepted_and_rejected_states() {
  ExchangeDecision accepted;
  accepted.kind = ExchangeDecision::Kind::accepted;
  accepted.status = "ok";
  accepted.reason = "order accepted";
  accepted.raw_body = R"({"status":"ok","response":"order accepted"})";
  assert(accepted.is_accepted());
  assert(!accepted.is_rejected());
  assert(accepted.accepted());
  assert(!accepted.is_malformed());
  assert(accepted.status == "ok");
  assert(accepted.reason == "order accepted");
  assert(accepted.raw_body ==
         R"({"status":"ok","response":"order accepted"})");

  ExchangeDecision rejected;
  rejected.kind = ExchangeDecision::Kind::rejected;
  rejected.status = "err";
  rejected.reason = "insufficient margin";
  rejected.raw_body = R"({"status":"err","response":"insufficient margin"})";
  assert(!rejected.is_accepted());
  assert(rejected.is_rejected());
  assert(rejected.rejected());
  assert(!rejected.is_malformed());
  assert(rejected.status == "err");
  assert(rejected.reason == "insufficient margin");
}

void test_http_malformed_and_non_object_are_not_accepted() {
  for (const std::string_view body :
       {R"({"status":"ok",)", R"([{"status":"ok"}])"}) {
    ExchangeResponse response;
    response.body = std::string(body);
    response.error_category = ExchangeErrorCategory::response_parse_error;
    response.decision.kind = ExchangeDecision::Kind::malformed;
    response.decision.raw_body = std::string(body);
    assert(response.decision.is_malformed());
    assert(!response.accepted);
    assert(!response.ok());
    assert(response.exchange_body() == body);
    assert(response.body == body);
    assert(response.decision.raw_body == body);
  }
}

void test_http_raw_body_and_parse_category_contracts() {
  constexpr std::string_view body =
      " {\"status\" : \"ok\", \"response\" : \"accepted\"} ";
  ExchangeResponse accepted;
  accepted.body = std::string(body);
  accepted.decision.kind = ExchangeDecision::Kind::accepted;
  accepted.decision.status = "ok";
  accepted.decision.reason = "accepted";
  accepted.decision.raw_body = std::string(body);
  accepted.accepted = true;
  assert(accepted.exchange_body() == body);
  assert(accepted.body == body);
  assert(accepted.decision.raw_body == body);
  assert(accepted.ok());

  ExchangeResponse malformed;
  malformed.error_category = ExchangeErrorCategory::response_parse_error;
  malformed.decision.kind = ExchangeDecision::Kind::malformed;
  assert(malformed.category() == ExchangeErrorCategory::response_parse_error);
  assert(malformed.error_category != ExchangeErrorCategory::none);
  assert(!malformed.ok());
}

void test_http_request_id_and_local_transport_failure_remain_correlated() {
  const ExchangeGateway gateway(no_network_config());
  const ExchangeRequest invalid{"correlation-id", " \t\n"};
  const auto invalid_response = gateway.submit(invalid);
  assert(invalid_response.id == invalid.id);
  assert(invalid_response.error_category == ExchangeErrorCategory::invalid_request);
  assert(!invalid_response.accepted);
  assert(!invalid_response.ok());
  assert(invalid_response.body.empty());

  const ExchangeRequest transport{
      "local-transport-only",
      R"({"action":{"type":"noop"},"nonce":1,"signature":{}})"};
  const auto transport_response = gateway.submit(transport);
  assert(transport_response.id == transport.id);
  assert(!transport_response.ok());
  assert(!transport_response.accepted);
  assert(transport_response.error_category ==
         ExchangeErrorCategory::transport_failure);
  assert(transport_response.http_status == 0);
  assert(transport_response.body.empty());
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
  ServingLifecycle(std::string account, std::uint64_t generation,
                   central::FenceToken fence)
      : generation_(generation),
        coordinator_(std::move(account), generation, clock_, scheduler_, jitter_) {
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
                                           central::FenceToken fence) {
    return mint_submission_token(std::move(account), std::move(request), 1,
                                 fence);
  }
};

struct SubmissionProofs {
  central::LifecycleWritePermit lifecycle;
  hyperliquid::runtime::FencedSubmissionPermit fenced;
  hyperliquid::SubmissionToken token;
};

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
    lifecycle_.emplace("account-A", lifecycle_generation, grant_->token);
  }

  central::LifecycleWriteGate& lifecycle_gate() noexcept {
    return lifecycle_->gate();
  }
  SubmissionFence& submission_fence() noexcept { return fence_; }

  SubmissionProofs issue(const SubmissionContext& context) {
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
    auto token = TokenFactory::make(binding_, std::move(request), grant_->token);
    return SubmissionProofs{std::move(*lifecycle), std::move(*fenced),
                            std::move(token)};
  }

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
              .transport_id = 9'999},
      .kind = hyperliquid::OrderGatewayEventKind::placement,
      .phase = SubmissionPhase::reserved,
      .requested_quantities =
          hyperliquid::OutcomeQuantities{.quantity = std::move(*quantity)},
      .last_exchange_sequence = std::nullopt,
      .last_committed_outcome = std::nullopt};
}

class ResponseHarness final {
 public:
  explicit ResponseHarness(std::size_t max_response_bytes = 64U * 1024U)
      : gateway_(io_, proofs_.lifecycle_gate(), proofs_.submission_fence(),
                 config(max_response_bytes)) {}

  SubmissionContext enqueue(std::string_view suffix = "1") {
    return enqueue(submission_context(suffix));
  }

  SubmissionContext enqueue(SubmissionContext context) {
    auto proofs = proofs_.issue(context);
    callback_count_ = 0;
    callback_outcome_.reset();
    gateway_.submit(
        R"({"action":{"type":"noop"}})", "signature", context,
        std::move(proofs.lifecycle), std::move(proofs.fenced),
        std::move(proofs.token), [this](NormalizedOrderOutcome outcome) {
          ++callback_count_;
          callback_outcome_ = std::move(outcome);
        });
    io_.poll();
    io_.restart();
    assert(writes_ == 1);
    assert(gateway_.pending_size() == 1);
    return context;
  }

  hyperliquid::WebSocketResponseHandling handle(std::string frame) {
    return hyperliquid::WebSocketResponseParserTestHarness::ingest(gateway_, frame);
  }

  static std::string frame(std::string_view members) {
    return std::string{"{\"id\":17"} + std::string(members) + "}";
  }

  std::size_t callback_count() const noexcept { return callback_count_; }
  const std::optional<NormalizedOrderOutcome>& callback_outcome() const {
    return callback_outcome_;
  }
  hyperliquid::HyperliquidWebSocketGateway& gateway() { return gateway_; }

 private:
  WebSocketConfig config(std::size_t max_response_bytes) {
    WebSocketConfig value;
    value.first_request_id = 17;
    value.request_timeout = 30s;
    value.max_response_bytes = max_response_bytes;
    value.write_observer = [this](std::uint64_t id, std::string_view envelope) {
      assert(id == 17);
      assert(envelope.find("signature") != std::string_view::npos);
      ++writes_;
    };
    return value;
  }

  ProofFixture proofs_;
  boost::asio::io_context io_;
  std::size_t writes_{};
  std::size_t callback_count_{};
  std::optional<NormalizedOrderOutcome> callback_outcome_;
  hyperliquid::HyperliquidWebSocketGateway gateway_;
};

void assert_complete_delivery(ResponseHarness& harness,
                              const hyperliquid::WebSocketResponseHandling& handling,
                              CanonicalOrderOutcome outcome,
                              OutcomeFailureCategory category,
                              OutcomeReason reason,
                              bool reconciliation_required) {
  assert(handling.status == WebSocketResponseStatus::delivered);
  assert(handling.id == 17);
  assert(handling.normalized.has_value());
  assert(harness.callback_count() == 1);
  assert(harness.callback_outcome() == handling.normalized);
  const auto& normalized = *handling.normalized;
  assert(normalized.outcome == outcome);
  assert(normalized.failure_category == category);
  assert(normalized.reason == reason);
  assert(normalized.reconciliation_required == reconciliation_required);
  assert(normalized.correlation.transport_id == 17);
  assert(normalized.correlation.request_id == "request-1");
  assert(normalized.correlation.client_order_id == "client-1");
  assert(normalized.submission_phase == SubmissionPhase::awaiting_reply);
  assert(harness.gateway().pending_size() == 0);
  assert(harness.gateway().tombstone_size() == 1);
}

void test_every_success_disposition_is_exact() {
  struct Case {
    std::string_view members;
    CanonicalOrderOutcome outcome;
    OutcomeReason reason;
    bool reconcile;
  };
  constexpr std::array cases{
      Case{R"(,"status":"ok")", CanonicalOrderOutcome::accepted,
           OutcomeReason::acknowledged, true},
      Case{R"(,"status":"accepted")", CanonicalOrderOutcome::accepted,
           OutcomeReason::acknowledged, true},
      Case{R"(,"status":"open","filled_quantity":"0","remaining_quantity":"10")",
           CanonicalOrderOutcome::open, OutcomeReason::resting, false},
      Case{R"(,"status":"resting","quantity":"10","remaining_quantity":"10")",
           CanonicalOrderOutcome::open, OutcomeReason::resting, false},
      Case{R"(,"status":"partially_filled","quantity":"10","filled_quantity":"3.25","remaining_quantity":"6.75")",
           CanonicalOrderOutcome::partially_filled, OutcomeReason::partial_fill,
           false},
      Case{R"(,"status":"filled","quantity":"10","filled_quantity":"10","remaining_quantity":"0")",
           CanonicalOrderOutcome::filled, OutcomeReason::full_fill, false},
      Case{R"(,"status":"canceled")", CanonicalOrderOutcome::canceled,
           OutcomeReason::canceled_by_exchange, false},
  };

  for (const auto& item : cases) {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(ResponseHarness::frame(item.members));
    assert_complete_delivery(harness, handling, item.outcome,
                             OutcomeFailureCategory::none, item.reason,
                             item.reconcile);
  }
}

void test_exact_ids_quantities_and_sequence_survive_normalization() {
  ResponseHarness harness;
  harness.enqueue();
  const auto handling = harness.handle(ResponseHarness::frame(
      R"(,"status":"partially_filled","request_id":"request-1","client_order_id":"client-1","exchange_order_id":"exchange-9","quantity":"00010.000","filled_quantity":"03.250","remaining_quantity":"6.750","sequence":42)"));
  assert_complete_delivery(harness, handling,
                           CanonicalOrderOutcome::partially_filled,
                           OutcomeFailureCategory::none,
                           OutcomeReason::partial_fill, false);
  const auto& normalized = *handling.normalized;
  assert(normalized.correlation.exchange_order_id == "exchange-9");
  assert(normalized.quantities.quantity->value == "10");
  assert(normalized.quantities.filled->value == "3.25");
  assert(normalized.quantities.remaining->value == "6.75");
  assert(normalized.exchange_sequence == 42);
}

void test_exact_zero_quantity_is_not_treated_as_absent() {
  ResponseHarness harness;
  harness.enqueue();
  const auto handling = harness.handle(ResponseHarness::frame(
      R"(,"status":"filled","quantity":"10","filled_quantity":"10","remaining_quantity":"0")"));
  assert_complete_delivery(harness, handling, CanonicalOrderOutcome::filled,
                           OutcomeFailureCategory::none,
                           OutcomeReason::full_fill, false);
  assert(handling.normalized->quantities.remaining.has_value());
  assert(handling.normalized->quantities.remaining->value == "0");
}

void test_explicit_rejection_is_not_ambiguous() {
  for (const std::string_view members :
       {R"(,"status":"rejected","error_code":"margin")",
        R"(,"status":"err","error_code":"margin")",
        R"(,"status":"error","error_code":"margin")",
        R"(,"type":"error","error_code":"margin")"}) {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(ResponseHarness::frame(members));
    assert_complete_delivery(harness, handling, CanonicalOrderOutcome::rejected,
                             OutcomeFailureCategory::exchange_rejection,
                             OutcomeReason::exchange_rejected, false);
  }
}

void test_contradictory_and_unknown_statuses_are_indeterminate() {
  for (const std::string_view members :
       {R"(,"status":"open","type":"error","error_code":"margin")",
        R"(,"status":"Open")", R"(,"status":"partially")",
        R"(,"status":"fulfilled")", R"(,"status":"cancelRequested")",
        R"(,"status":"mystery")"}) {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(ResponseHarness::frame(members));
    assert_complete_delivery(harness, handling,
                             CanonicalOrderOutcome::indeterminate,
                             OutcomeFailureCategory::malformed_response,
                             OutcomeReason::unsupported_status, true);
  }
}

void test_malformed_matched_frames_complete_once_as_indeterminate() {
  for (const std::string_view frame :
       {R"({"id":17,"status":)",
        R"({"id":17,"status":{"unexpected":true}})",
        R"({"id":17,"status":17})",
        R"({"id":17,"status":"ok","status":"filled"})",
        R"({"id":17,"status":"ok","statuses":[]})",
        R"({"id":17,"status":"ok","statuses":["open","filled"]})"}) {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(std::string(frame));
    assert(handling.status == WebSocketResponseStatus::delivered);
    assert(handling.normalized.has_value());
    assert(handling.normalized->outcome ==
           CanonicalOrderOutcome::indeterminate);
    assert(handling.normalized->failure_category ==
           OutcomeFailureCategory::malformed_response);
    assert(harness.callback_count() == 1);
  }
}

void test_missing_zero_nonnumeric_and_overflow_ids_are_uncorrelated() {
  ResponseHarness harness;
  harness.enqueue();
  for (const std::string_view frame :
       {R"({"status":"ok"})", R"({"id":0,"status":"ok"})",
        R"({"id":"17","status":"ok"})",
        R"({"id":18446744073709551616,"status":"ok"})"}) {
    const auto handling = harness.handle(std::string(frame));
    assert(handling.status == WebSocketResponseStatus::malformed);
    assert(handling.id == 0);
    assert(!handling.normalized.has_value());
    assert(harness.callback_count() == 0);
    assert(harness.gateway().pending_size() == 1);
  }
}
void test_malformed_transport_id_probe_is_top_level_and_bounded() {
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto nested = harness.handle(R"({"nested":{"id":17})");
    assert(nested.status == WebSocketResponseStatus::malformed);
    assert(nested.id == 0U);
    assert(harness.callback_count() == 0U);
    assert(harness.gateway().pending_size() == 1U);
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto top_level = harness.handle(R"({"id":17,"nested":)");
    assert(top_level.status == WebSocketResponseStatus::delivered);
    assert(top_level.id == 17U);
    assert(harness.callback_count() == 1U);
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    std::string beyond_probe = R"({"padding":")";
    beyond_probe.append(1024U, 'x');
    beyond_probe += R"(","id":17)";
    const auto bounded = harness.handle(std::move(beyond_probe));
    assert(bounded.status == WebSocketResponseStatus::malformed);
    assert(bounded.id == 0U);
    assert(harness.callback_count() == 0U);
    assert(harness.gateway().pending_size() == 1U);
  }
}

void test_unicode_escapes_decode_to_canonical_utf8_before_bounds() {
  ResponseHarness harness;
  auto context = submission_context();
  context.correlation.client_order_id = "client-\xF0\x9F\x9A\x80";
  harness.enqueue(std::move(context));
  const auto decoded = harness.handle(
      R"({"id":17,"status":"ok","request_id":"request-\u0031","client_order_id":"client-\uD83D\uDE80"})");
  assert(decoded.status == WebSocketResponseStatus::delivered);
  assert(decoded.normalized.has_value());
  assert(decoded.normalized->outcome == CanonicalOrderOutcome::accepted);
  assert(decoded.normalized->correlation.client_order_id ==
         "client-\xF0\x9F\x9A\x80");

  ResponseHarness invalid;
  invalid.enqueue();
  const auto lone_surrogate = invalid.handle(
      R"({"id":17,"status":"ok","request_id":"request-\uD83D"})");
  assert(lone_surrogate.status == WebSocketResponseStatus::delivered);
  assert(lone_surrogate.normalized.has_value());
  assert(lone_surrogate.normalized->outcome ==
         CanonicalOrderOutcome::indeterminate);
  assert(lone_surrogate.normalized->reason == OutcomeReason::invalid_identifier);
}


void test_quantity_and_sequence_failures_are_specific_and_ambiguous() {
  struct Case {
    std::string members;
    OutcomeReason reason;
  };
  const std::string overlong(65, '9');
  const std::vector<Case> cases{
      {R"(,"status":"filled","filled_quantity":"-1")",
       OutcomeReason::invalid_quantity},
      {R"(,"status":"filled","filled_quantity":"1e3")",
       OutcomeReason::invalid_quantity},
      {R"(,"status":"filled","filled_quantity":"NaN")",
       OutcomeReason::invalid_quantity},
      {R"(,"status":"filled","quantity":"10","filled_quantity":"9","remaining_quantity":"0")",
       OutcomeReason::quantity_status_conflict},
      {R"(,"status":"partially_filled","quantity":"10","filled_quantity":"3","remaining_quantity":"8")",
       OutcomeReason::quantity_status_conflict},
      {R"(,"status":"open","filled_quantity":"1","remaining_quantity":"9")",
       OutcomeReason::quantity_status_conflict},
      {R"(,"status":"ok","sequence":0)", OutcomeReason::invalid_sequence},
      {std::string{R"(,"status":"filled","filled_quantity":")"} + overlong +
           "\"",
       OutcomeReason::invalid_quantity},
  };

  for (const auto& item : cases) {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(ResponseHarness::frame(item.members));
    assert_complete_delivery(harness, handling,
                             CanonicalOrderOutcome::indeterminate,
                             OutcomeFailureCategory::malformed_response,
                             item.reason, true);
  }
}

void test_body_identifiers_only_corroborate_reserved_ownership() {
  ResponseHarness harness;
  harness.enqueue();
  const auto handling = harness.handle(ResponseHarness::frame(
      R"(,"status":"filled","request_id":"other-request","client_order_id":"other-client","filled_quantity":"10")"));
  assert_complete_delivery(harness, handling,
                           CanonicalOrderOutcome::indeterminate,
                           OutcomeFailureCategory::correlation,
                           OutcomeReason::correlation_mismatch, true);
  assert(handling.normalized->correlation.request_id == "request-1");
  assert(handling.normalized->correlation.client_order_id == "client-1");
}

void test_stale_and_invalid_sequences_are_not_synthesized() {
  {
    ResponseHarness harness;
    auto context = submission_context();
    context.last_exchange_sequence = 42;
    harness.enqueue(std::move(context));
    const auto stale =
        harness.handle(ResponseHarness::frame(R"(,"status":"open","sequence":41)"));
    assert_complete_delivery(harness, stale,
                             CanonicalOrderOutcome::indeterminate,
                             OutcomeFailureCategory::malformed_response,
                             OutcomeReason::stale_sequence, true);
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto absent =
        harness.handle(ResponseHarness::frame(R"(,"status":"ok")"));
    assert(absent.normalized.has_value());
    assert(!absent.normalized->exchange_sequence.has_value());
  }
}

void test_duplicate_unknown_and_uncorrelated_frames_never_recomplete() {
  ResponseHarness harness;
  harness.enqueue();
  const std::string frame = ResponseHarness::frame(R"(,"status":"filled","filled_quantity":"10")");
  const auto first = harness.handle(frame);
  assert(first.status == WebSocketResponseStatus::delivered);
  assert(harness.callback_count() == 1);

  const auto identical = harness.handle(frame);
  assert(identical.status == WebSocketResponseStatus::duplicate_id);
  assert(!identical.normalized.has_value());
  const auto divergent = harness.handle(
      ResponseHarness::frame(R"(,"status":"canceled")"));
  assert(divergent.status == WebSocketResponseStatus::duplicate_id);
  assert(!divergent.normalized.has_value());
  const auto unknown = harness.handle(R"({"id":999,"status":"filled"})");
  assert(unknown.status == WebSocketResponseStatus::unknown_id);
  const auto missing = harness.handle(R"({"status":"filled"})");
  assert(missing.status == WebSocketResponseStatus::malformed);
  assert(harness.callback_count() == 1);
}

void test_oversized_matched_frame_completes_as_bounded_ambiguity() {
  ResponseHarness harness;
  harness.enqueue();
  std::string oversized = R"({"id":17,"status":")";
  oversized.append(64U * 1024U, 'x');
  oversized += "\"}";
  const auto handling = harness.handle(std::move(oversized));
  assert_complete_delivery(harness, handling,
                           CanonicalOrderOutcome::indeterminate,
                           OutcomeFailureCategory::malformed_response,
                           OutcomeReason::malformed_json, true);
}

void test_native_hyperliquid_post_envelopes_correlate() {
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(
        R"({"channel":"post","data":{"id":17,"response":{"type":"action","payload":{"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":512218622196}}]}}}}}})");
    assert_complete_delivery(harness, handling, CanonicalOrderOutcome::open,
                             OutcomeFailureCategory::none,
                             OutcomeReason::resting, false);
    assert(handling.normalized->correlation.exchange_order_id ==
           "512218622196");
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(
        R"({"channel":"post","data":{"id":17,"response":{"type":"action","payload":{"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}}}}})");
    assert_complete_delivery(harness, handling, CanonicalOrderOutcome::canceled,
                             OutcomeFailureCategory::none,
                             OutcomeReason::canceled_by_exchange, false);
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(
        R"({"channel":"post","data":{"id":17,"response":{"type":"action","payload":{"status":"ok","response":{"type":"order","data":{"statuses":[{"error":"Order must have minimum value of $10."}]}}}}}})");
    assert_complete_delivery(harness, handling, CanonicalOrderOutcome::rejected,
                             OutcomeFailureCategory::exchange_rejection,
                             OutcomeReason::exchange_rejected, false);
  }
  {
    ResponseHarness harness;
    harness.enqueue();
    const auto handling = harness.handle(
        R"({"channel":"post","data":{"id":17,"response":{"type":"action","payload":{"status":"err","response":"Unable to recover signer."}}}})");
    assert_complete_delivery(harness, handling, CanonicalOrderOutcome::rejected,
                             OutcomeFailureCategory::exchange_rejection,
                             OutcomeReason::exchange_rejected, false);
  }
}

void test_canonical_tokens_are_closed_and_stable() {
  constexpr std::array outcomes{
      CanonicalOrderOutcome::accepted, CanonicalOrderOutcome::open,
      CanonicalOrderOutcome::partially_filled, CanonicalOrderOutcome::filled,
      CanonicalOrderOutcome::canceled, CanonicalOrderOutcome::rejected,
      CanonicalOrderOutcome::indeterminate};
  constexpr std::array outcome_names{"accepted", "open", "partially_filled",
                                     "filled", "canceled", "rejected",
                                     "indeterminate"};
  for (std::size_t index = 0; index < outcomes.size(); ++index)
    assert(hyperliquid::to_string(outcomes[index]) == outcome_names[index]);

  constexpr std::array categories{
      OutcomeFailureCategory::none, OutcomeFailureCategory::validation,
      OutcomeFailureCategory::identity, OutcomeFailureCategory::reservation,
      OutcomeFailureCategory::risk, OutcomeFailureCategory::signing,
      OutcomeFailureCategory::capacity, OutcomeFailureCategory::dns,
      OutcomeFailureCategory::tcp, OutcomeFailureCategory::tls,
      OutcomeFailureCategory::websocket, OutcomeFailureCategory::timeout,
      OutcomeFailureCategory::shutdown,
      OutcomeFailureCategory::exchange_rejection,
      OutcomeFailureCategory::malformed_response,
      OutcomeFailureCategory::correlation,
      OutcomeFailureCategory::persistence,
      OutcomeFailureCategory::reconciliation,
      OutcomeFailureCategory::internal};
  constexpr std::array category_names{
      "none", "validation", "identity", "reservation", "risk", "signing",
      "capacity", "dns", "tcp", "tls", "websocket", "timeout",
      "shutdown", "exchange_rejection", "malformed_response", "correlation",
      "persistence", "reconciliation", "internal"};
  for (std::size_t index = 0; index < categories.size(); ++index)
    assert(hyperliquid::to_string(categories[index]) == category_names[index]);

  constexpr std::array reasons{
      OutcomeReason::none, OutcomeReason::acknowledged, OutcomeReason::resting,
      OutcomeReason::partial_fill, OutcomeReason::full_fill,
      OutcomeReason::canceled_by_exchange, OutcomeReason::exchange_rejected,
      OutcomeReason::invalid_request, OutcomeReason::unauthorized_principal,
      OutcomeReason::duplicate_request, OutcomeReason::ownership_conflict,
      OutcomeReason::risk_rejected, OutcomeReason::signer_unavailable,
      OutcomeReason::signing_failed, OutcomeReason::gateway_capacity,
      OutcomeReason::gateway_shutdown, OutcomeReason::dns_failure,
      OutcomeReason::tcp_failure, OutcomeReason::tls_failure,
      OutcomeReason::websocket_failure, OutcomeReason::response_timeout,
      OutcomeReason::malformed_json, OutcomeReason::missing_transport_id,
      OutcomeReason::unknown_transport_id, OutcomeReason::correlation_mismatch,
      OutcomeReason::unsupported_status, OutcomeReason::invalid_identifier,
      OutcomeReason::invalid_quantity, OutcomeReason::quantity_status_conflict,
      OutcomeReason::invalid_sequence, OutcomeReason::stale_sequence,
      OutcomeReason::conflicting_terminal_state,
      OutcomeReason::persistence_unavailable,
      OutcomeReason::reconciliation_unresolved, OutcomeReason::internal_error};
  constexpr std::array reason_names{
      "none", "acknowledged", "resting", "partial_fill", "full_fill",
      "canceled_by_exchange", "exchange_rejected", "invalid_request",
      "unauthorized_principal", "duplicate_request", "ownership_conflict",
      "risk_rejected", "signer_unavailable", "signing_failed",
      "gateway_capacity", "gateway_shutdown", "dns_failure", "tcp_failure",
      "tls_failure", "websocket_failure", "response_timeout",
      "malformed_json", "missing_transport_id", "unknown_transport_id",
      "correlation_mismatch", "unsupported_status", "invalid_identifier",
      "invalid_quantity", "quantity_status_conflict", "invalid_sequence",
      "stale_sequence", "conflicting_terminal_state",
      "persistence_unavailable", "reconciliation_unresolved",
      "internal_error"};
  for (std::size_t index = 0; index < reasons.size(); ++index)
    assert(hyperliquid::to_string(reasons[index]) == reason_names[index]);
}

}  // namespace

int main() {
  test_http_accepted_and_rejected_states();
  test_http_malformed_and_non_object_are_not_accepted();
  test_http_request_id_and_local_transport_failure_remain_correlated();
  test_every_success_disposition_is_exact();
  test_exact_zero_quantity_is_not_treated_as_absent();
  test_exact_ids_quantities_and_sequence_survive_normalization();
  test_explicit_rejection_is_not_ambiguous();
  test_contradictory_and_unknown_statuses_are_indeterminate();
  test_malformed_matched_frames_complete_once_as_indeterminate();
  test_missing_zero_nonnumeric_and_overflow_ids_are_uncorrelated();
  test_quantity_and_sequence_failures_are_specific_and_ambiguous();
  test_body_identifiers_only_corroborate_reserved_ownership();
  test_stale_and_invalid_sequences_are_not_synthesized();
  test_malformed_transport_id_probe_is_top_level_and_bounded();
  test_unicode_escapes_decode_to_canonical_utf8_before_bounds();
  test_duplicate_unknown_and_uncorrelated_frames_never_recomplete();
  test_oversized_matched_frame_completes_as_bounded_ambiguity();
  test_native_hyperliquid_post_envelopes_correlate();
  test_canonical_tokens_are_closed_and_stable();
  test_http_raw_body_and_parse_category_contracts();
}
