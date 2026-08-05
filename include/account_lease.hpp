#pragma once

#include "durable_order_store.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

namespace hyperliquid::runtime {

using LeaseTime = std::chrono::steady_clock::time_point;

struct LeaseHolderId final {
  std::array<std::byte, 16> bytes{};
  friend bool operator==(const LeaseHolderId&, const LeaseHolderId&) = default;
};

struct HostBootId final {
  std::array<std::byte, 16> bytes{};
  friend bool operator==(const HostBootId&, const HostBootId&) = default;
};

enum class LeaseReleaseReason : std::uint8_t {
  graceful_shutdown,
  startup_failed,
  dependency_lost,
};

enum class LeaseError : std::uint8_t {
  unavailable,
  account_mismatch,
  writer_held,
  epoch_not_prepared,
  epoch_not_advanced,
  stale_epoch,
  stale_fence,
  wrong_holder,
  expired,
  released,
  invalid_timing,
  invalid_record,
  dependency_unavailable,
  insufficient_lifetime,
  permit_mismatch,
  permit_consumed,
  permit_revoked,
};

struct LeaseGrant final {
  AccountBinding account;
  LeaseHolderId holder;
  HostBootId host_boot;
  central::FenceToken token;
  std::uint64_t lease_generation{};
  LeaseTime acquired_at{};
  LeaseTime renewed_at{};
  LeaseTime expires_at{};
  LeaseTime takeover_not_before{};

  friend bool operator==(const LeaseGrant&, const LeaseGrant&) = default;
};

struct LeaseStatus final {
  std::optional<LeaseGrant> grant;
  std::optional<LeaseReleaseReason> release_reason;
  std::optional<central::FenceToken> current_fence;
};

// The operations-side transaction port implemented by the sole account-bound
// durable store. Each method is one atomic write transaction. Implementations
// allocate, persist, and compare the complete FenceToken; this interface is not
// a second store and does not define a SQLite schema.
class AccountLeaseDurability {
 public:
  virtual ~AccountLeaseDurability() = default;

  [[nodiscard]] virtual const AccountBinding& account_binding() const noexcept =
      0;
  [[nodiscard]] virtual std::expected<central::FenceToken, LeaseError>
  install_epoch(const AccountBinding& account, std::uint64_t epoch,
                LeaseTime now) = 0;
  [[nodiscard]] virtual std::expected<LeaseGrant, LeaseError> acquire(
      const AccountBinding& account, LeaseHolderId holder, HostBootId host_boot,
      std::uint64_t installed_epoch, LeaseTime now,
      std::chrono::milliseconds ttl,
      std::chrono::milliseconds takeover_quarantine) = 0;
  [[nodiscard]] virtual std::expected<LeaseGrant, LeaseError> renew(
      const LeaseGrant& expected, LeaseTime now,
      std::chrono::milliseconds ttl) = 0;
  [[nodiscard]] virtual std::expected<void, LeaseError> release(
      const LeaseGrant& expected, LeaseTime now,
      LeaseReleaseReason reason) = 0;
  [[nodiscard]] virtual std::expected<LeaseStatus, LeaseError> inspect(
      const AccountBinding& account) const = 0;
};

class LeaseClock {
 public:
  virtual ~LeaseClock() = default;
  [[nodiscard]] virtual LeaseTime now() const noexcept = 0;
};

class FencedSubmissionPermit;
class SubmissionFence;

class AccountLeaseStore final {
 public:
  static constexpr std::chrono::seconds lease_ttl{30};
  static constexpr std::chrono::seconds renewal_interval{5};
  static constexpr std::chrono::seconds submission_minimum_remaining{15};
  static constexpr std::chrono::seconds submit_hard_deadline{10};
  static constexpr std::chrono::seconds takeover_quarantine{10};

  AccountLeaseStore(AccountLeaseDurability& durability,
                    DurableEpochLedger& epoch_ledger, LeaseClock& clock);
  ~AccountLeaseStore();
  AccountLeaseStore(const AccountLeaseStore&) = delete;
  AccountLeaseStore& operator=(const AccountLeaseStore&) = delete;

  // Must run under the external advisory writer lock with private egress
  // disabled. The ledger advances and fsyncs before install_epoch is called.
  [[nodiscard]] std::expected<central::FenceToken, LeaseError> prepare_epoch(
      std::optional<std::uint64_t> observed_database_epoch);

  [[nodiscard]] std::expected<LeaseGrant, LeaseError> acquire(
      LeaseHolderId holder, HostBootId host_boot,
      std::chrono::milliseconds ttl = lease_ttl,
      std::chrono::milliseconds quarantine = takeover_quarantine);
  // Renewal is the lease heartbeat. An expiry instant is not renewable.
  [[nodiscard]] std::expected<LeaseGrant, LeaseError> renew(
      const LeaseGrant& grant,
      std::chrono::milliseconds ttl = lease_ttl);
  // Explicit release is intentionally not RAII: callers close every other
  // write-capable resource first, then release the lease last.
  [[nodiscard]] std::expected<void, LeaseError> release(
      const LeaseGrant& grant, LeaseReleaseReason reason);
  [[nodiscard]] std::expected<LeaseStatus, LeaseError> inspect() const;

  // Revocation is synchronous and permanent for already-issued permits. A
  // subsequent healthy notification permits only freshly issued proofs and
  // every issue/validation still rechecks the durable grant.
  void dependency_lost() noexcept;
  void dependencies_restored() noexcept;
  [[nodiscard]] bool issuance_enabled() const noexcept;

 private:
  friend class SubmissionFence;
  friend class FencedSubmissionPermit;
  struct State;
  std::shared_ptr<State> state_;
};

class FencedSubmissionPermit final {
 public:
  ~FencedSubmissionPermit() = default;
  FencedSubmissionPermit(const FencedSubmissionPermit&) = delete;
  FencedSubmissionPermit& operator=(const FencedSubmissionPermit&) = delete;
  FencedSubmissionPermit(FencedSubmissionPermit&& other) noexcept;
  FencedSubmissionPermit& operator=(FencedSubmissionPermit&& other) noexcept;

  [[nodiscard]] const AccountBinding& account() const noexcept;
  [[nodiscard]] const LeaseHolderId& holder() const noexcept;
  [[nodiscard]] const central::FenceToken& fence() const noexcept;
  [[nodiscard]] std::uint64_t lifecycle_generation() const noexcept;
  [[nodiscard]] const RequestKey& request() const noexcept;
  [[nodiscard]] const RiskReservationId& reservation() const noexcept;
  [[nodiscard]] LeaseTime lease_deadline() const noexcept;
  [[nodiscard]] bool unconsumed() const noexcept;

 private:
  friend class SubmissionFence;
  FencedSubmissionPermit(std::weak_ptr<AccountLeaseStore::State> issuer,
                         std::uint64_t issuer_generation,
                         const LeaseGrant& grant,
                         std::uint64_t lifecycle_generation,
                         RequestKey request, RiskReservationId reservation,
                         std::chrono::milliseconds minimum_remaining) noexcept;

  std::weak_ptr<AccountLeaseStore::State> issuer_;
  std::uint64_t issuer_generation_{};
  AccountBinding account_;
  LeaseHolderId holder_{};
  central::FenceToken fence_{};
  std::uint64_t lease_generation_{};
  std::uint64_t lifecycle_generation_{};
  RequestKey request_;
  RiskReservationId reservation_;
  LeaseTime lease_deadline_{};
  std::chrono::milliseconds minimum_remaining_{};
  std::atomic_bool consumed_{false};
};

class SubmissionFence final {
 public:
  explicit SubmissionFence(AccountLeaseStore& leases) noexcept;

  [[nodiscard]] std::expected<FencedSubmissionPermit, LeaseError> issue(
      const LeaseGrant& grant, std::uint64_t lifecycle_generation,
      RequestKey request, RiskReservationId reservation,
      std::chrono::milliseconds minimum_remaining =
          AccountLeaseStore::submission_minimum_remaining) const;

  // Every validation attempt consumes the proof, including a failed attempt.
  [[nodiscard]] std::expected<void, LeaseError> validate_for_enqueue(
      FencedSubmissionPermit& permit) const;

 private:
  std::weak_ptr<AccountLeaseStore::State> state_;
};

}  // namespace hyperliquid::runtime
