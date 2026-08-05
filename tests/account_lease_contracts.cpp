#include "account_lease.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <latch>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using hyperliquid::AccountBinding;
using hyperliquid::RequestKey;
using hyperliquid::RiskReservationId;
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

static_assert(!std::is_default_constructible_v<FencedSubmissionPermit>);
static_assert(!std::is_copy_constructible_v<FencedSubmissionPermit>);
static_assert(!std::is_copy_assignable_v<FencedSubmissionPermit>);
static_assert(std::is_move_constructible_v<FencedSubmissionPermit>);
static_assert(std::is_move_assignable_v<FencedSubmissionPermit>);

AccountBinding account(std::string_view network = "testnet",
                       std::byte marker = std::byte{0x42}) {
  auto parsed_network = hyperliquid::NetworkId::parse(network);
  assert(parsed_network.has_value());
  hyperliquid::Sha256Digest::Bytes fingerprint{};
  fingerprint.fill(marker);
  return AccountBinding{.network = std::move(*parsed_network),
                        .signer_account_fingerprint =
                            hyperliquid::Sha256Digest{fingerprint}};
}

LeaseHolderId holder(std::uint8_t marker) {
  LeaseHolderId result;
  result.bytes.fill(static_cast<std::byte>(marker));
  return result;
}

HostBootId boot(std::uint8_t marker) {
  HostBootId result;
  result.bytes.fill(static_cast<std::byte>(marker));
  return result;
}

RequestKey request(std::string_view suffix = "1") {
  auto principal = central::PrincipalId::parse("operator-a");
  auto request_id = hyperliquid::RequestId::parse(
      std::string("request-") + std::string(suffix));
  assert(principal.has_value() && request_id.has_value());
  return RequestKey{.principal_id = std::move(*principal),
                    .request_id = std::move(*request_id)};
}

RiskReservationId reservation(std::string_view suffix = "1") {
  auto parsed = hyperliquid::RiskReservationId::parse(
      std::string("reservation-") + std::string(suffix));
  assert(parsed.has_value());
  return std::move(*parsed);
}

class FakeClock final : public LeaseClock {
 public:
  LeaseTime now() const noexcept override { return now_; }
  void advance(std::chrono::milliseconds amount) { now_ += amount; }

 private:
  LeaseTime now_{};
};

class FakeEpochLedger final : public hyperliquid::DurableEpochLedger {
 public:
  explicit FakeEpochLedger(AccountBinding bound, std::uint64_t highest = 0)
      : bound_(std::move(bound)), highest_(highest) {}

  hyperliquid::StoreResult<std::uint64_t> advance_epoch(
      const AccountBinding& account_value,
      std::optional<std::uint64_t> observed_database_epoch) override {
    std::scoped_lock lock(mutex_);
    ++calls;
    if (failure.has_value()) return std::unexpected(*failure);
    if (account_value != bound_) {
      return std::unexpected(hyperliquid::StoreError{
          .code = hyperliquid::StoreErrorCode::account_mismatch,
          .boundary = hyperliquid::TransactionBoundary::epoch_install});
    }
    highest_ = std::max(highest_, observed_database_epoch.value_or(0)) + 1;
    return highest_;
  }


  AccountBinding bound_;
  std::uint64_t highest_{};
  std::optional<hyperliquid::StoreError> failure;
  std::size_t calls{};
  std::mutex mutex_;
};

class StaleEpochLedger final : public hyperliquid::DurableEpochLedger {
 public:
  hyperliquid::StoreResult<std::uint64_t> advance_epoch(
      const AccountBinding&,
      std::optional<std::uint64_t> observed_database_epoch) override {
    return observed_database_epoch.value_or(0);
  }
};

class FakeLeaseDurability final : public AccountLeaseDurability {
 public:
  explicit FakeLeaseDurability(AccountBinding bound,
                               std::uint64_t database_epoch = 0)
      : bound_(std::move(bound)),
        current_fence_{.fence_epoch = database_epoch, .fence_counter = 0} {}

  const AccountBinding& account_binding() const noexcept override {
    return bound_;
  }

  std::expected<central::FenceToken, LeaseError> install_epoch(
      const AccountBinding& account_value, std::uint64_t epoch,
      LeaseTime now) override {
    std::scoped_lock lock(mutex_);
    if (account_value != bound_) {
      return std::unexpected(LeaseError::account_mismatch);
    }
    if (epoch <= current_fence_.fence_epoch) {
      return std::unexpected(LeaseError::stale_epoch);
    }
    if (grant_.has_value() && now < grant_->takeover_not_before) {
      return std::unexpected(LeaseError::writer_held);
    }
    current_fence_ = central::FenceToken{.fence_epoch = epoch,
                                         .fence_counter = 0};
    grant_.reset();
    release_reason_.reset();
    return current_fence_;
  }

  std::expected<LeaseGrant, LeaseError> acquire(
      const AccountBinding& account_value, LeaseHolderId holder_value,
      HostBootId host_boot, std::uint64_t installed_epoch, LeaseTime now,
      std::chrono::milliseconds ttl,
      std::chrono::milliseconds takeover_quarantine) override {
    std::scoped_lock lock(mutex_);
    ++acquire_calls;
    if (account_value != bound_) {
      return std::unexpected(LeaseError::account_mismatch);
    }
    if (installed_epoch != current_fence_.fence_epoch) {
      return std::unexpected(LeaseError::stale_epoch);
    }
    if (grant_.has_value() &&
        (now < grant_->expires_at || now < grant_->takeover_not_before)) {
      return std::unexpected(LeaseError::writer_held);
    }
    ++current_fence_.fence_counter;
    ++lease_generation_;
    grant_ = LeaseGrant{
        .account = bound_,
        .holder = holder_value,
        .host_boot = host_boot,
        .token = current_fence_,
        .lease_generation = lease_generation_,
        .acquired_at = now,
        .renewed_at = now,
        .expires_at = now + ttl,
        .takeover_not_before = now + ttl + takeover_quarantine,
    };
    release_reason_.reset();
    return *grant_;
  }

  std::expected<LeaseGrant, LeaseError> renew(
      const LeaseGrant& expected, LeaseTime now,
      std::chrono::milliseconds ttl) override {
    std::scoped_lock lock(mutex_);
    ++renew_calls;
    if (!grant_.has_value() || release_reason_.has_value()) {
      return std::unexpected(LeaseError::released);
    }
    if (!same_identity(expected, *grant_)) {
      return std::unexpected(expected.token.fence_epoch !=
                                     current_fence_.fence_epoch
                                 ? LeaseError::stale_epoch
                                 : LeaseError::stale_fence);
    }
    if (now >= grant_->expires_at) {
      return std::unexpected(LeaseError::expired);
    }
    const auto quarantine = grant_->takeover_not_before - grant_->expires_at;
    grant_->renewed_at = now;
    grant_->expires_at = now + ttl;
    grant_->takeover_not_before = grant_->expires_at + quarantine;
    return *grant_;
  }

  std::expected<void, LeaseError> release(
      const LeaseGrant& expected, LeaseTime,
      LeaseReleaseReason reason) override {
    std::scoped_lock lock(mutex_);
    ++release_calls;
    if (!grant_.has_value()) return std::unexpected(LeaseError::stale_fence);
    if (!same_identity(expected, *grant_)) {
      return std::unexpected(LeaseError::stale_fence);
    }
    if (release_reason_.has_value()) return {};
    release_reason_ = reason;
    return {};
  }

  std::expected<LeaseStatus, LeaseError> inspect(
      const AccountBinding& account_value) const override {
    std::scoped_lock lock(mutex_);
    if (account_value != bound_) {
      return std::unexpected(LeaseError::account_mismatch);
    }
    return LeaseStatus{.grant = grant_,
                       .release_reason = release_reason_,
                       .current_fence = current_fence_};
  }

  static bool same_identity(const LeaseGrant& left,
                            const LeaseGrant& right) noexcept {
    return left.account == right.account && left.holder == right.holder &&
           left.host_boot == right.host_boot && left.token == right.token &&
           left.lease_generation == right.lease_generation;
  }

  AccountBinding bound_;
  mutable std::mutex mutex_;
  central::FenceToken current_fence_;
  std::optional<LeaseGrant> grant_;
  std::optional<LeaseReleaseReason> release_reason_;
  std::uint64_t lease_generation_{};
  std::size_t acquire_calls{};
  std::size_t renew_calls{};
  std::size_t release_calls{};
};

void prepare(AccountLeaseStore& leases, std::uint64_t observed = 0) {
  auto token = leases.prepare_epoch(observed);
  assert(token.has_value());
  assert(token->fence_epoch > observed);
  assert(token->fence_counter == 0);
}

void epoch_ledger_and_restore_contract() {
  auto bound = account();
  FakeClock clock;
  FakeLeaseDurability durability(bound, 7);
  FakeEpochLedger ledger(bound, 4);
  AccountLeaseStore leases(durability, ledger, clock);

  auto installed = leases.prepare_epoch(7);
  assert(installed.has_value());
  assert(installed->fence_epoch == 8);
  assert(ledger.calls == 1);

  auto first = leases.acquire(holder(1), boot(1));
  assert(first.has_value());
  auto released =
      leases.release(*first, LeaseReleaseReason::graceful_shutdown);
  assert(released.has_value());
  clock.advance(40s);

  auto restored = leases.prepare_epoch(5);
  assert(restored.has_value());
  assert(restored->fence_epoch == 9);
  assert(first->token.fence_epoch < restored->fence_epoch);
  leases.dependencies_restored();
  auto stale_renew = leases.renew(*first);
  assert(!stale_renew.has_value());
  assert(stale_renew.error() == LeaseError::stale_epoch);

  StaleEpochLedger stale_ledger;
  FakeLeaseDurability restored_db(bound, 12);
  AccountLeaseStore unsafe(restored_db, stale_ledger, clock);
  auto refused = unsafe.prepare_epoch(12);
  assert(!refused.has_value());
  assert(refused.error() == LeaseError::epoch_not_advanced);
  auto no_acquire = unsafe.acquire(holder(2), boot(2));
  assert(!no_acquire.has_value());
  assert(no_acquire.error() == LeaseError::epoch_not_prepared);

  FakeLeaseDurability account_bound_store(bound);
  FakeEpochLedger wrong_account_ledger(account("testnet", std::byte{0x77}));
  AccountLeaseStore mismatched(account_bound_store, wrong_account_ledger, clock);
  auto binding_failure = mismatched.prepare_epoch(0);
  assert(!binding_failure.has_value());
  assert(binding_failure.error() == LeaseError::account_mismatch);
  assert(!mismatched.issuance_enabled());
}

void sole_writer_acquisition_race_contract() {
  auto bound = account();
  FakeClock clock;
  FakeLeaseDurability durability(bound);
  FakeEpochLedger ledger(bound);
  AccountLeaseStore leases(durability, ledger, clock);
  prepare(leases);

  constexpr std::size_t contenders = 32;
  std::latch ready(contenders);
  std::latch start(1);
  std::atomic_size_t winners{};
  std::vector<std::thread> threads;
  threads.reserve(contenders);
  for (std::size_t index = 0; index < contenders; ++index) {
    threads.emplace_back([&, index] {
      ready.count_down();
      start.wait();
      auto result = leases.acquire(holder(static_cast<std::uint8_t>(index + 1)),
                                   boot(1));
      if (result.has_value()) {
        winners.fetch_add(1, std::memory_order_relaxed);
      } else {
        assert(result.error() == LeaseError::writer_held);
      }
    });
  }
  ready.wait();
  start.count_down();
  for (auto& thread : threads) thread.join();

  assert(winners.load(std::memory_order_relaxed) == 1);
  assert(durability.acquire_calls == contenders);
  auto status = leases.inspect();
  assert(status.has_value() && status->grant.has_value());
  assert(status->grant->token.fence_counter == 1);

  AccountLeaseStore competing_process(durability, ledger, clock);
  auto competing_epoch = competing_process.prepare_epoch(
      status->grant->token.fence_epoch);
  assert(!competing_epoch.has_value());
  assert(competing_epoch.error() == LeaseError::writer_held);
  auto competing_acquire =
      competing_process.acquire(holder(99), boot(99), 30s, 10s);
  assert(!competing_acquire.has_value());
  assert(competing_acquire.error() == LeaseError::epoch_not_prepared);
}

void heartbeat_expiry_and_quarantine_contract() {
  auto bound = account();
  FakeClock clock;
  FakeLeaseDurability durability(bound);
  FakeEpochLedger ledger(bound);
  AccountLeaseStore leases(durability, ledger, clock);
  prepare(leases);

  auto first = leases.acquire(holder(1), boot(1), 30s, 10s);
  assert(first.has_value());
  clock.advance(29s);
  auto renewed = leases.renew(*first, 30s);
  assert(renewed.has_value());
  assert(renewed->expires_at == LeaseTime{} + 59s);
  assert(renewed->takeover_not_before == LeaseTime{} + 69s);

  auto blocked = leases.acquire(holder(2), boot(2), 30s, 10s);
  assert(!blocked.has_value() && blocked.error() == LeaseError::writer_held);
  clock.advance(30s);
  auto at_expiry = leases.renew(*renewed, 30s);
  assert(!at_expiry.has_value() && at_expiry.error() == LeaseError::expired);
  assert(!leases.issuance_enabled());

  auto quarantined = leases.acquire(holder(2), boot(2), 30s, 10s);
  assert(!quarantined.has_value() &&
         quarantined.error() == LeaseError::writer_held);
  clock.advance(10s);
  auto successor = leases.acquire(holder(2), boot(2), 30s, 10s);
  assert(successor.has_value());
  assert(successor->token.fence_epoch == renewed->token.fence_epoch);
  assert(successor->token.fence_counter > renewed->token.fence_counter);
}

void one_use_lifetime_and_dependency_contract() {
  auto bound = account();
  FakeClock clock;
  FakeLeaseDurability durability(bound);
  FakeEpochLedger ledger(bound);
  AccountLeaseStore leases(durability, ledger, clock);
  SubmissionFence fence(leases);
  prepare(leases);

  auto grant = leases.acquire(holder(3), boot(9), 30s, 10s);
  assert(grant.has_value());
  auto issued = fence.issue(*grant, 17, request("a"), reservation("a"), 15s);
  assert(issued.has_value());
  assert(issued->account() == bound);
  assert(issued->holder() == grant->holder);
  assert(issued->fence() == grant->token);
  assert(issued->lifecycle_generation() == 17);
  assert(issued->request() == request("a"));
  assert(issued->reservation() == reservation("a"));
  assert(issued->unconsumed());

  FencedSubmissionPermit moved = std::move(*issued);
  assert(!issued->unconsumed());
  auto valid = fence.validate_for_enqueue(moved);
  assert(valid.has_value());
  assert(!moved.unconsumed());
  auto reused = fence.validate_for_enqueue(moved);
  assert(!reused.has_value() && reused.error() == LeaseError::permit_consumed);

  auto aging = fence.issue(*grant, 18, request("b"), reservation("b"), 15s);
  assert(aging.has_value());
  clock.advance(16s);
  auto too_old = fence.validate_for_enqueue(*aging);
  assert(!too_old.has_value() && too_old.error() == LeaseError::expired);

  auto short_lived =
      fence.issue(*grant, 19, request("c"), reservation("c"), 15s);
  assert(!short_lived.has_value());
  assert(short_lived.error() == LeaseError::insufficient_lifetime);

  auto renewed = leases.renew(*grant, 30s);
  assert(renewed.has_value());
  auto revoked =
      fence.issue(*renewed, 20, request("d"), reservation("d"), 15s);
  assert(revoked.has_value());
  leases.dependency_lost();
  assert(!leases.issuance_enabled());
  auto dependency_denied =
      fence.issue(*renewed, 21, request("e"), reservation("e"), 15s);
  assert(!dependency_denied.has_value());
  assert(dependency_denied.error() == LeaseError::dependency_unavailable);
  auto revoked_validation = fence.validate_for_enqueue(*revoked);
  assert(!revoked_validation.has_value());
  assert(revoked_validation.error() == LeaseError::permit_revoked);

  leases.dependencies_restored();
  auto fresh = fence.issue(*renewed, 22, request("f"), reservation("f"), 15s);
  assert(fresh.has_value());
  auto fresh_validation = fence.validate_for_enqueue(*fresh);
  assert(fresh_validation.has_value());
}

void stale_fence_and_release_last_contract() {
  auto bound = account();
  FakeClock clock;
  FakeLeaseDurability durability(bound);
  FakeEpochLedger ledger(bound);
  AccountLeaseStore leases(durability, ledger, clock);
  SubmissionFence fence(leases);
  prepare(leases);

  LeaseGrant first = *leases.acquire(holder(1), boot(1), 30s, 10s);
  {
    LeaseGrant copy = first;
    (void)copy;
  }
  assert(durability.release_calls == 0);
  auto still_held = leases.inspect();
  assert(still_held.has_value() && still_held->grant.has_value());
  assert(!still_held->release_reason.has_value());

  auto pending =
      fence.issue(first, 30, request("release"), reservation("release"), 15s);
  assert(pending.has_value());
  std::vector<int> shutdown_order;
  shutdown_order.push_back(1);  // write admission closed
  shutdown_order.push_back(2);  // upstream write resource closed
  auto released =
      leases.release(first, LeaseReleaseReason::graceful_shutdown);
  shutdown_order.push_back(3);  // durable lease released last
  assert(released.has_value());
  assert((shutdown_order == std::vector<int>{1, 2, 3}));
  assert(durability.release_calls == 1);
  auto idempotent =
      leases.release(first, LeaseReleaseReason::graceful_shutdown);
  assert(idempotent.has_value());
  auto cannot_enqueue = fence.validate_for_enqueue(*pending);
  assert(!cannot_enqueue.has_value());
  assert(cannot_enqueue.error() == LeaseError::permit_revoked);

  clock.advance(39s);
  auto early = leases.acquire(holder(2), boot(2), 30s, 10s);
  assert(!early.has_value() && early.error() == LeaseError::writer_held);
  clock.advance(1s);
  auto successor = leases.acquire(holder(2), boot(2), 30s, 10s);
  assert(successor.has_value());
  assert(successor->token.fence_counter > first.token.fence_counter);

  leases.dependencies_restored();
  auto lower_fence = fence.issue(first, 31, request("stale"),
                                 reservation("stale"), 1s);
  assert(!lower_fence.has_value());
  assert(lower_fence.error() == LeaseError::stale_fence);

  LeaseGrant wrong_holder = *successor;
  wrong_holder.holder = holder(99);
  auto wrong_release =
      leases.release(wrong_holder, LeaseReleaseReason::graceful_shutdown);
  assert(!wrong_release.has_value());
  assert(wrong_release.error() == LeaseError::stale_fence);
}

}  // namespace

int main() {
  epoch_ledger_and_restore_contract();
  sole_writer_acquisition_race_contract();
  heartbeat_expiry_and_quarantine_contract();
  one_use_lifetime_and_dependency_contract();
  stale_fence_and_release_last_contract();
}
