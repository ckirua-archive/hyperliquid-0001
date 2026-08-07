#include "account_lease.hpp"

#include <mutex>
#include <utility>

namespace hyperliquid::runtime {
namespace {

[[nodiscard]] bool same_fence(const central::FenceToken& left,
                              const central::FenceToken& right) noexcept {
  return left == right;
}

// Request reservation advances schema_meta.fence_counter while the writer
// lease grant keeps the counter from acquire/renew. The lease remains valid
// for the epoch when its token is at or behind the authoritative store fence.
[[nodiscard]] bool fence_covers(const central::FenceToken& current,
                                const central::FenceToken& lease) noexcept {
  return current.fence_epoch == lease.fence_epoch &&
         current.fence_counter >= lease.fence_counter;
}

[[nodiscard]] bool deadline_after(LeaseTime now,
                                  std::chrono::milliseconds duration,
                                  LeaseTime& result) noexcept {
  if (duration <= std::chrono::milliseconds::zero()) return false;
  const auto available = LeaseTime::max() - now;
  if (duration >
      std::chrono::duration_cast<std::chrono::milliseconds>(available)) {
    return false;
  }
  result = now + duration;
  return true;
}

[[nodiscard]] bool grant_matches(const LeaseGrant& left,
                                 const LeaseGrant& right) noexcept {
  return left.account == right.account && left.holder == right.holder &&
         left.host_boot == right.host_boot && same_fence(left.token, right.token) &&
         left.lease_generation == right.lease_generation;
}

[[nodiscard]] LeaseError ledger_error(const StoreError& error) noexcept {
  if (error.code == StoreErrorCode::account_mismatch) {
    return LeaseError::account_mismatch;
  }
  if (error.code == StoreErrorCode::stale_fence) {
    return LeaseError::stale_epoch;
  }
  return LeaseError::unavailable;
}

}  // namespace

struct AccountLeaseStore::State final {
  State(AccountLeaseDurability& durability_value,
        DurableEpochLedger& epoch_ledger_value, LeaseClock& clock_value)
      : durability(&durability_value),
        epoch_ledger(&epoch_ledger_value),
        clock(&clock_value) {}
  AccountLeaseDurability* durability;
  DurableEpochLedger* epoch_ledger;
  LeaseClock* clock;
  mutable std::mutex mutex;
  bool epoch_prepared{};
  std::uint64_t installed_epoch{};
  bool dependencies_healthy{true};
  std::uint64_t issuer_generation{1};
};

AccountLeaseStore::AccountLeaseStore(AccountLeaseDurability& durability,
                                     DurableEpochLedger& epoch_ledger,
                                     LeaseClock& clock)
    : state_(std::make_shared<State>(durability, epoch_ledger, clock)) {}

AccountLeaseStore::~AccountLeaseStore() = default;

std::expected<central::FenceToken, LeaseError>
AccountLeaseStore::prepare_epoch(
    std::optional<std::uint64_t> observed_database_epoch) {
  std::scoped_lock lock(state_->mutex);
  const std::uint64_t previous_epoch = state_->installed_epoch;
  state_->epoch_prepared = false;
  state_->dependencies_healthy = false;
  ++state_->issuer_generation;
  const auto& bound = state_->durability->account_binding();
  auto advanced =
      state_->epoch_ledger->advance_epoch(bound, observed_database_epoch);
  if (!advanced) return std::unexpected(ledger_error(advanced.error()));
  if (*advanced == 0 ||
      (observed_database_epoch.has_value() &&
       *advanced <= *observed_database_epoch) ||
      (previous_epoch != 0 && *advanced <= previous_epoch)) {
    return std::unexpected(LeaseError::epoch_not_advanced);
  }

  auto installed =
      state_->durability->install_epoch(bound, *advanced, state_->clock->now());
  if (!installed) {
    return std::unexpected(installed.error());
  }
  if (installed->fence_epoch != *advanced ||
      installed->fence_counter != 0) {
    return std::unexpected(LeaseError::invalid_record);
  }

  state_->installed_epoch = *advanced;
  state_->epoch_prepared = true;
  state_->dependencies_healthy = true;
  ++state_->issuer_generation;
  return *installed;
}

std::expected<LeaseGrant, LeaseError> AccountLeaseStore::acquire(
    LeaseHolderId holder, HostBootId host_boot, std::chrono::milliseconds ttl,
    std::chrono::milliseconds quarantine) {
  std::scoped_lock lock(state_->mutex);
  if (!state_->epoch_prepared) {
    return std::unexpected(LeaseError::epoch_not_prepared);
  }
  if (ttl <= std::chrono::milliseconds::zero() ||
      quarantine < std::chrono::milliseconds::zero()) {
    return std::unexpected(LeaseError::invalid_timing);
  }
  LeaseTime expires;
  LeaseTime takeover;
  const LeaseTime now = state_->clock->now();
  if (!deadline_after(now, ttl, expires) ||
      (quarantine > std::chrono::milliseconds::zero() &&
       !deadline_after(expires, quarantine, takeover))) {
    return std::unexpected(LeaseError::invalid_timing);
  }
  if (quarantine == std::chrono::milliseconds::zero()) takeover = expires;

  const auto& account = state_->durability->account_binding();
  auto acquired = state_->durability->acquire(
      account, holder, host_boot, state_->installed_epoch, now, ttl, quarantine);
  if (!acquired) return std::unexpected(acquired.error());

  if (acquired->account != account || acquired->holder != holder ||
      acquired->host_boot != host_boot ||
      acquired->token.fence_epoch != state_->installed_epoch ||
      acquired->token.fence_counter == 0 || acquired->lease_generation == 0 ||
      acquired->acquired_at != now || acquired->renewed_at != now ||
      acquired->expires_at != expires ||
      acquired->takeover_not_before != takeover) {
    state_->dependencies_healthy = false;
    ++state_->issuer_generation;
    return std::unexpected(LeaseError::invalid_record);
  }
  return std::move(*acquired);
}

std::expected<LeaseGrant, LeaseError> AccountLeaseStore::renew(
    const LeaseGrant& grant, std::chrono::milliseconds ttl) {
  std::scoped_lock lock(state_->mutex);
  if (!state_->epoch_prepared) {
    return std::unexpected(LeaseError::epoch_not_prepared);
  }
  if (!state_->dependencies_healthy) {
    return std::unexpected(LeaseError::dependency_unavailable);
  }
  if (grant.account != state_->durability->account_binding()) {
    return std::unexpected(LeaseError::account_mismatch);
  }
  if (grant.token.fence_epoch != state_->installed_epoch) {
    return std::unexpected(LeaseError::stale_epoch);
  }
  LeaseTime expected_expiry;
  const LeaseTime now = state_->clock->now();
  if (!deadline_after(now, ttl, expected_expiry)) {
    return std::unexpected(LeaseError::invalid_timing);
  }
  if (now >= grant.expires_at) {
    state_->dependencies_healthy = false;
    ++state_->issuer_generation;
    return std::unexpected(LeaseError::expired);
  }

  auto renewed = state_->durability->renew(grant, now, ttl);
  if (!renewed) {
    state_->dependencies_healthy = false;
    ++state_->issuer_generation;
    return std::unexpected(renewed.error());
  }
  if (!grant_matches(*renewed, grant) ||
      renewed->acquired_at != grant.acquired_at ||
      renewed->renewed_at != now || renewed->expires_at != expected_expiry ||
      renewed->takeover_not_before < renewed->expires_at ||
      renewed->takeover_not_before - renewed->expires_at !=
          grant.takeover_not_before - grant.expires_at) {
    state_->dependencies_healthy = false;
    ++state_->issuer_generation;
    return std::unexpected(LeaseError::invalid_record);
  }
  return std::move(*renewed);
}

std::expected<void, LeaseError> AccountLeaseStore::release(
    const LeaseGrant& grant, LeaseReleaseReason reason) {
  std::scoped_lock lock(state_->mutex);
  state_->dependencies_healthy = false;
  ++state_->issuer_generation;
  if (!state_->epoch_prepared) {
    return std::unexpected(LeaseError::epoch_not_prepared);
  }
  if (grant.account != state_->durability->account_binding()) {
    return std::unexpected(LeaseError::account_mismatch);
  }
  if (grant.token.fence_epoch != state_->installed_epoch) {
    return std::unexpected(LeaseError::stale_epoch);
  }
  return state_->durability->release(grant, state_->clock->now(), reason);
}

std::expected<LeaseStatus, LeaseError> AccountLeaseStore::inspect() const {
  std::scoped_lock lock(state_->mutex);
  return state_->durability->inspect(state_->durability->account_binding());
}

void AccountLeaseStore::dependency_lost() noexcept {
  std::scoped_lock lock(state_->mutex);
  state_->dependencies_healthy = false;
  ++state_->issuer_generation;
}

void AccountLeaseStore::dependencies_restored() noexcept {
  std::scoped_lock lock(state_->mutex);
  if (state_->epoch_prepared) state_->dependencies_healthy = true;
}

bool AccountLeaseStore::issuance_enabled() const noexcept {
  std::scoped_lock lock(state_->mutex);
  return state_->epoch_prepared && state_->dependencies_healthy;
}

FencedSubmissionPermit::FencedSubmissionPermit(
    std::weak_ptr<AccountLeaseStore::State> issuer,
    std::uint64_t issuer_generation, const LeaseGrant& grant,
    std::uint64_t lifecycle_generation, RequestKey request,
    RiskReservationId reservation,
    std::chrono::milliseconds minimum_remaining) noexcept
    : issuer_(std::move(issuer)),
      issuer_generation_(issuer_generation),
      account_(grant.account),
      holder_(grant.holder),
      fence_(grant.token),
      lease_generation_(grant.lease_generation),
      lifecycle_generation_(lifecycle_generation),
      request_(std::move(request)),
      reservation_(std::move(reservation)),
      lease_deadline_(grant.expires_at),
      minimum_remaining_(minimum_remaining) {}

FencedSubmissionPermit::FencedSubmissionPermit(
    FencedSubmissionPermit&& other) noexcept
    : issuer_(std::move(other.issuer_)),
      issuer_generation_(other.issuer_generation_),
      account_(std::move(other.account_)),
      holder_(other.holder_),
      fence_(other.fence_),
      lease_generation_(other.lease_generation_),
      lifecycle_generation_(other.lifecycle_generation_),
      request_(std::move(other.request_)),
      reservation_(std::move(other.reservation_)),
      lease_deadline_(other.lease_deadline_),
      minimum_remaining_(other.minimum_remaining_),
      consumed_(other.consumed_.exchange(true, std::memory_order_acq_rel)) {}

FencedSubmissionPermit& FencedSubmissionPermit::operator=(
    FencedSubmissionPermit&& other) noexcept {
  if (this == &other) return *this;
  issuer_ = std::move(other.issuer_);
  issuer_generation_ = other.issuer_generation_;
  account_ = std::move(other.account_);
  holder_ = other.holder_;
  fence_ = other.fence_;
  lease_generation_ = other.lease_generation_;
  lifecycle_generation_ = other.lifecycle_generation_;
  request_ = std::move(other.request_);
  reservation_ = std::move(other.reservation_);
  lease_deadline_ = other.lease_deadline_;
  minimum_remaining_ = other.minimum_remaining_;
  consumed_.store(other.consumed_.exchange(true, std::memory_order_acq_rel),
                  std::memory_order_release);
  return *this;
}

const AccountBinding& FencedSubmissionPermit::account() const noexcept {
  return account_;
}

const LeaseHolderId& FencedSubmissionPermit::holder() const noexcept {
  return holder_;
}

const central::FenceToken& FencedSubmissionPermit::fence() const noexcept {
  return fence_;
}

std::uint64_t FencedSubmissionPermit::lifecycle_generation() const noexcept {
  return lifecycle_generation_;
}

const RequestKey& FencedSubmissionPermit::request() const noexcept {
  return request_;
}

const RiskReservationId& FencedSubmissionPermit::reservation() const noexcept {
  return reservation_;
}

LeaseTime FencedSubmissionPermit::lease_deadline() const noexcept {
  return lease_deadline_;
}

bool FencedSubmissionPermit::unconsumed() const noexcept {
  return !consumed_.load(std::memory_order_acquire);
}

SubmissionFence::SubmissionFence(AccountLeaseStore& leases) noexcept
    : state_(leases.state_) {}

std::expected<FencedSubmissionPermit, LeaseError> SubmissionFence::issue(
    const LeaseGrant& grant, std::uint64_t lifecycle_generation,
    RequestKey request, RiskReservationId reservation,
    std::chrono::milliseconds minimum_remaining) const {
  auto state = state_.lock();
  if (!state) return std::unexpected(LeaseError::dependency_unavailable);
  std::scoped_lock lock(state->mutex);
  if (!state->epoch_prepared) {
    return std::unexpected(LeaseError::epoch_not_prepared);
  }
  if (!state->dependencies_healthy) {
    return std::unexpected(LeaseError::dependency_unavailable);
  }
  if (lifecycle_generation == 0 ||
      minimum_remaining <= std::chrono::milliseconds::zero()) {
    return std::unexpected(LeaseError::invalid_timing);
  }
  if (grant.account != state->durability->account_binding()) {
    return std::unexpected(LeaseError::account_mismatch);
  }
  if (grant.token.fence_epoch != state->installed_epoch) {
    return std::unexpected(LeaseError::stale_epoch);
  }

  auto status = state->durability->inspect(grant.account);
  if (!status) return std::unexpected(status.error());
  // Authoritative store fence may be ahead of the lease grant after request
  // reservation allocates a newer counter in the same epoch.
  if (!status->current_fence.has_value() ||
      !fence_covers(*status->current_fence, grant.token)) {
    return std::unexpected(LeaseError::stale_fence);
  }
  if (!status->grant.has_value() || status->release_reason.has_value()) {
    return std::unexpected(LeaseError::released);
  }
  // Durable storage quantizes LeaseTime to milliseconds. Compare on that
  // grid so in-memory grants still match inspect() round-trips.
  const auto same_lease_ms = [](LeaseTime left, LeaseTime right) noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               left.time_since_epoch()) ==
           std::chrono::duration_cast<std::chrono::milliseconds>(
               right.time_since_epoch());
  };
  if (!grant_matches(*status->grant, grant) ||
      !same_lease_ms(status->grant->expires_at, grant.expires_at)) {
    return std::unexpected(LeaseError::stale_fence);
  }

  const LeaseTime now = state->clock->now();
  LeaseTime required_deadline;
  if (!deadline_after(now, minimum_remaining, required_deadline)) {
    return std::unexpected(LeaseError::invalid_timing);
  }
  if (now >= grant.expires_at || required_deadline > grant.expires_at) {
    return std::unexpected(LeaseError::insufficient_lifetime);
  }

  return FencedSubmissionPermit{state, state->issuer_generation, grant,
                                lifecycle_generation, std::move(request),
                                std::move(reservation), minimum_remaining};
}

std::expected<void, LeaseError> SubmissionFence::validate_for_enqueue(
    FencedSubmissionPermit& permit) const {
  if (permit.consumed_.exchange(true, std::memory_order_acq_rel)) {
    return std::unexpected(LeaseError::permit_consumed);
  }
  auto state = state_.lock();
  auto issuer = permit.issuer_.lock();
  if (!state || !issuer || state.get() != issuer.get()) {
    return std::unexpected(LeaseError::permit_mismatch);
  }

  std::scoped_lock lock(state->mutex);
  if (!state->dependencies_healthy ||
      permit.issuer_generation_ != state->issuer_generation) {
    return std::unexpected(LeaseError::permit_revoked);
  }
  if (!state->epoch_prepared ||
      permit.fence_.fence_epoch != state->installed_epoch) {
    return std::unexpected(LeaseError::stale_epoch);
  }
  const LeaseTime now = state->clock->now();
  LeaseTime required_deadline;
  if (!deadline_after(now, permit.minimum_remaining_, required_deadline) ||
      now >= permit.lease_deadline_ ||
      required_deadline > permit.lease_deadline_) {
    return std::unexpected(LeaseError::expired);
  }

  auto status = state->durability->inspect(permit.account_);
  if (!status) return std::unexpected(status.error());
  if (!status->current_fence.has_value() ||
      !fence_covers(*status->current_fence, permit.fence_)) {
    return std::unexpected(LeaseError::stale_fence);
  }
  if (!status->grant.has_value() || status->release_reason.has_value() ||
      status->grant->account != permit.account_ ||
      status->grant->holder != permit.holder_ ||
      !same_fence(status->grant->token, permit.fence_) ||
      status->grant->lease_generation != permit.lease_generation_ ||
      std::chrono::duration_cast<std::chrono::milliseconds>(
          status->grant->expires_at.time_since_epoch()) <
          std::chrono::duration_cast<std::chrono::milliseconds>(
              permit.lease_deadline_.time_since_epoch())) {
    return std::unexpected(LeaseError::permit_mismatch);
  }
  return {};
}

}  // namespace hyperliquid::runtime
