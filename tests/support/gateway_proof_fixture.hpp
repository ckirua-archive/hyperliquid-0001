#pragma once
#include "account_lease.hpp"
#include "durable_order_store.hpp"
#include "order_gateway_adapter.hpp"
#include "startup_lifecycle.hpp"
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

namespace test_support {
class Clock final : public hyperliquid::runtime::LeaseClock {
 public: hyperliquid::runtime::LeaseTime now() const noexcept override { return {}; }
};
class Ledger final : public hyperliquid::DurableEpochLedger {
 public:
  explicit Ledger(hyperliquid::AccountBinding b) : binding_(std::move(b)) {}
  hyperliquid::StoreResult<std::uint64_t> advance_epoch(const hyperliquid::AccountBinding& b,
      std::optional<std::uint64_t> observed) override {
    assert(b == binding_); return highest_ = std::max(highest_, observed.value_or(0)) + 1;
  }
 private: hyperliquid::AccountBinding binding_; std::uint64_t highest_{};
};
class Durability final : public hyperliquid::runtime::AccountLeaseDurability {
 public:
  explicit Durability(hyperliquid::AccountBinding b) : binding_(std::move(b)) {}
  const hyperliquid::AccountBinding& account_binding() const noexcept override { return binding_; }
  std::expected<central::FenceToken, hyperliquid::runtime::LeaseError> install_epoch(
      const hyperliquid::AccountBinding& b, std::uint64_t epoch,
      hyperliquid::runtime::LeaseTime) override {
    if (b != binding_) return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
    current_ = {epoch, 0}; grant_.reset(); return current_;
  }
  std::expected<hyperliquid::runtime::LeaseGrant, hyperliquid::runtime::LeaseError> acquire(
      const hyperliquid::AccountBinding& b, hyperliquid::runtime::LeaseHolderId holder,
      hyperliquid::runtime::HostBootId boot, std::uint64_t epoch,
      hyperliquid::runtime::LeaseTime now, std::chrono::milliseconds ttl,
      std::chrono::milliseconds quarantine) override {
    if (b != binding_) return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
    if (epoch != current_.fence_epoch) return std::unexpected(hyperliquid::runtime::LeaseError::stale_epoch);
    ++current_.fence_counter;
    grant_ = hyperliquid::runtime::LeaseGrant{binding_, holder, boot, current_, 1, now, now,
                                               now + ttl, now + ttl + quarantine};
    return *grant_;
  }
  std::expected<hyperliquid::runtime::LeaseGrant, hyperliquid::runtime::LeaseError> renew(
      const hyperliquid::runtime::LeaseGrant& expected, hyperliquid::runtime::LeaseTime now,
      std::chrono::milliseconds ttl) override {
    if (!grant_ || expected.token != grant_->token) return std::unexpected(hyperliquid::runtime::LeaseError::stale_fence);
    grant_->renewed_at = now; grant_->expires_at = now + ttl; return *grant_;
  }
  std::expected<void, hyperliquid::runtime::LeaseError> release(
      const hyperliquid::runtime::LeaseGrant& expected, hyperliquid::runtime::LeaseTime,
      hyperliquid::runtime::LeaseReleaseReason reason) override {
    if (!grant_ || expected.token != grant_->token) return std::unexpected(hyperliquid::runtime::LeaseError::stale_fence);
    released_ = reason; return {};
  }
  std::expected<hyperliquid::runtime::LeaseStatus, hyperliquid::runtime::LeaseError> inspect(
      const hyperliquid::AccountBinding& b) const override {
    if (b != binding_) return std::unexpected(hyperliquid::runtime::LeaseError::account_mismatch);
    return hyperliquid::runtime::LeaseStatus{grant_, released_, current_};
  }
 private:
  hyperliquid::AccountBinding binding_; central::FenceToken current_{};
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
  std::optional<hyperliquid::runtime::LeaseReleaseReason> released_;
};
class LifecycleClock final : public central::LifecycleClock {
 public: std::chrono::steady_clock::time_point now() const noexcept override { return {}; }
};
class Scheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(std::chrono::steady_clock::time_point,
      std::function<void()>) override { return next_++; }
  void cancel(central::ScheduledTaskId) noexcept override {}
 private: central::ScheduledTaskId next_{1};
};
class Jitter final : public central::JitterSource { public: double next() override { return 0; } };
class Serving final {
 public:
  Serving(std::uint64_t generation, central::FenceToken fence)
      : generation_(generation), coordinator_("account-A", generation, clock_, scheduler_, jitter_) {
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
    apply(central::DependencyEvent::Kind::upstream_connected, 1, {}, 1);
    apply(central::DependencyEvent::Kind::recovery_scan_completed, 1);
    apply(central::DependencyEvent::Kind::projection_current, 1);
    apply(central::DependencyEvent::Kind::risk_validated, 1);
    apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1);
    apply(central::DependencyEvent::Kind::snapshot_committed, 1, {}, {}, 1);
    assert(coordinator_.snapshot().ready);
  }
  central::LifecycleWriteGate& gate() { return coordinator_.write_gate(); }
 private:
  void apply(central::DependencyEvent::Kind kind, std::uint64_t dependency = 0,
      std::optional<central::FenceToken> fence = {}, std::optional<std::uint64_t> transport = {},
      std::optional<std::uint64_t> snapshot = {}) {
    auto current = coordinator_.snapshot();
    central::DependencyEvent event{.kind=kind,.lifecycle_generation=generation_,.dependency_generation=dependency};
    event.fence_token = fence ? fence : (current.guards.fence_token == central::FenceToken{} ? std::nullopt : std::optional{current.guards.fence_token});
    event.transport_generation = transport ? transport : (current.guards.transport_generation == 0 ? std::nullopt : std::optional{current.guards.transport_generation});
    event.snapshot_generation = snapshot ? snapshot : (current.guards.snapshot_generation == 0 ? std::nullopt : std::optional{current.guards.snapshot_generation});
    assert(coordinator_.on_event(event) == central::EventDisposition::applied);
  }
  std::uint64_t generation_; LifecycleClock clock_; Scheduler scheduler_; Jitter jitter_;
  central::StartupCoordinator coordinator_;
};
class TokenFactory : public hyperliquid::DurableOrderStore {
 public: static hyperliquid::SubmissionToken make(hyperliquid::AccountBinding account,
      hyperliquid::RequestKey request, central::FenceToken fence) {
    return mint_submission_token(std::move(account), std::move(request), 1, fence);
  }
};
struct Proofs { central::LifecycleWritePermit lifecycle; hyperliquid::runtime::FencedSubmissionPermit fenced; hyperliquid::SubmissionToken token; };
class GatewayProofFixture final {
 public:
  static constexpr std::uint64_t generation = 7;
  GatewayProofFixture() : binding_(binding()), durability_(binding_), ledger_(binding_),
      leases_(durability_, ledger_, clock_), fence_(leases_) {
    assert(leases_.prepare_epoch({}).has_value());
    hyperliquid::runtime::LeaseHolderId holder; holder.bytes.fill(std::byte{0x11});
    hyperliquid::runtime::HostBootId boot; boot.bytes.fill(std::byte{0x22});
    auto acquired = leases_.acquire(holder, boot, std::chrono::seconds(60), std::chrono::milliseconds(0));
    assert(acquired); grant_.emplace(std::move(*acquired)); serving_.emplace(generation, grant_->token);
  }
  central::LifecycleWriteGate& lifecycle_gate() { return serving_->gate(); }
  hyperliquid::runtime::SubmissionFence& submission_fence() { return fence_; }
  Proofs issue(const hyperliquid::SubmissionContext& context) {
    auto request_id = hyperliquid::RequestId::parse(context.correlation.request_id);
    auto reservation = hyperliquid::RiskReservationId::parse("risk-" + context.correlation.request_id);
    assert(request_id && reservation);
    hyperliquid::RequestKey request{context.correlation.principal_id, std::move(*request_id)};
    auto lifecycle = lifecycle_gate().try_acquire();
    auto fenced = fence_.issue(*grant_, generation, request, std::move(*reservation), std::chrono::milliseconds(1));
    assert(lifecycle && fenced);
    return {std::move(*lifecycle), std::move(*fenced), TokenFactory::make(binding_, std::move(request), grant_->token)};
  }
 private:
  static hyperliquid::AccountBinding binding() {
    auto network = hyperliquid::NetworkId::parse("testnet"); assert(network);
    constexpr std::string_view account = "account-A";
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(account.data()),
           account.size(), digest.data());
    hyperliquid::Sha256Digest::Bytes bytes{};
    std::ranges::transform(digest, bytes.begin(),
                           [](unsigned char value) {
                             return static_cast<std::byte>(value);
                           });
    return {std::move(*network), hyperliquid::Sha256Digest{bytes}};
  }
  hyperliquid::AccountBinding binding_; Clock clock_; Durability durability_; Ledger ledger_;
  hyperliquid::runtime::AccountLeaseStore leases_; hyperliquid::runtime::SubmissionFence fence_;
  std::optional<hyperliquid::runtime::LeaseGrant> grant_; std::optional<Serving> serving_;
};
inline hyperliquid::SubmissionContext context(std::string_view suffix = "1") {
  auto principal = central::PrincipalId::parse("operator-a"); auto quantity = hyperliquid::parse_decimal_quantity("1");
  assert(principal && quantity);
  return {{std::move(*principal), "request-" + std::string(suffix), "order-" + std::string(suffix), {}, 0},
          hyperliquid::OrderGatewayEventKind::placement, hyperliquid::SubmissionPhase::reserved,
          {std::move(*quantity), {}, {}}, {}, {}};
}
} // namespace test_support
