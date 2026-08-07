#pragma once

#include "account_state.hpp"
#include "audit.hpp"
#include "order_state.hpp"
#include "reconciliation.hpp"
#include "startup_lifecycle.hpp"
#include "risk_state.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace hyperliquid::runtime::startup_recovery {

enum class FailureClass : std::uint8_t {
  none,
  transient,
  permanent,
  blocking_uncertainty,
  canceled,
};

enum class FailureCode : std::uint8_t {
  none,
  invalid_configuration,
  account_binding_mismatch,
  writer_not_current,
  stale_lifecycle_generation,
  stale_transport_generation,
  pagination_contract,
  page_cap_exceeded,
  attempt_cap_exceeded,
  store_list_failed,
  store_claim_failed,
  recovery_unowned,
  query_failed,
  reconciliation_failed,
  audit_failed,
  outcome_commit_failed,
  checkpoint_failed,
  projection_failed,
  unresolved_evidence,
  canceled,
  dependency_exception,
};

struct RunResult final {
  FailureClass classification{FailureClass::none};
  FailureCode code{FailureCode::none};
  std::size_t pages_scanned{};
  std::size_t records_scanned{};
  std::size_t records_claimed{};
  std::size_t outcomes_committed{};
  std::size_t projections_applied{};
  bool complete_scan{};
  bool checkpoint_committed{};
  bool unresolved_blocking{};

  [[nodiscard]] bool succeeded() const noexcept;
  [[nodiscard]] bool retryable() const noexcept;
};

using SnapshotQuery =
    std::function<std::expected<SnapshotBundle, ReconciliationError>(
        std::string_view, const AccountBinding&,
        std::span<const RecoveryRecord>, std::uint64_t, std::size_t,
        std::size_t)>;
class RecoverySnapshotSource final {
 public:
  [[nodiscard]] SnapshotQuery query();
  // Refreshes account and market caches as one generation. The call is
  // bounded and publishes neither cache unless every authoritative component
  // validates.
  [[nodiscard]] std::expected<void, risk::SnapshotError> refresh();


  [[nodiscard]] std::expected<std::shared_ptr<const AccountStateSnapshot>,
                              risk::SnapshotError>
  account_risk_snapshot(std::string_view account) const;

  [[nodiscard]] std::expected<
      std::shared_ptr<const risk::MarketStateSnapshot>, risk::SnapshotError>
  market_risk_snapshot(std::span<const std::int64_t> assets) const;

 private:
  struct State;
  explicit RecoverySnapshotSource(std::shared_ptr<State> state);
  std::shared_ptr<State> state_;

  friend std::expected<std::shared_ptr<RecoverySnapshotSource>, FailureCode>
  make_authoritative_recovery_snapshot_source(
      AccountBinding, std::string, InfoPost,
      std::function<std::chrono::steady_clock::time_point()>,
      std::function<std::int64_t()>);
};

// Owns all bounded Hyperliquid info queries and publishes only complete,
// account-bound account/market snapshots. Risk reads remain unavailable until
// one authoritative recovery query has succeeded.
[[nodiscard]] std::expected<std::shared_ptr<RecoverySnapshotSource>,
                            FailureCode>
make_authoritative_recovery_snapshot_source(
    AccountBinding account_binding, std::string configured_account,
    InfoPost info_post,
    std::function<std::chrono::steady_clock::time_point()> steady_now,
    std::function<std::int64_t()> unix_now_ms);

using Reconcile =
    std::function<std::expected<InitialReconciliation, ReconciliationError>(
        const SnapshotBundle&, std::span<const RecoveryRecord>,
        const ReconciliationBinding&)>;
using LifecycleSnapshotRead = std::function<central::LifecycleSnapshot()>;
using LifecyclePublish =
    std::function<central::EventDisposition(const central::DependencyEvent&)>;

struct Config final {
  std::string account;
  AccountBinding account_binding;
  central::FenceToken fence_token;
  std::uint64_t lifecycle_generation{};
  std::uint64_t recovery_generation{};
  std::uint64_t transport_generation{};
  std::uint64_t snapshot_generation{};
  std::size_t page_limit{64U};
  std::size_t maximum_pages{16U};
  std::uint32_t maximum_reconcile_attempts{8U};
  std::chrono::milliseconds claim_duration{30'000};
  Sha256Digest service_version;
  std::string deployment_id;
};

struct Dependencies final {
  DurableOrderStore& store;
  AuditAppender& audit;
  CommittedOrderProjection& order_projection;
  AccountStateProjection& account_projection;
  SnapshotQuery query;
  Reconcile reconcile;
  LifecycleSnapshotRead lifecycle_snapshot;
  LifecyclePublish publish_lifecycle;
  std::function<std::chrono::steady_clock::time_point()> steady_now;
  std::function<std::int64_t()> unix_now_ms;
  std::function<AuditId()> next_audit_id;
  std::function<bool()> canceled;
};

using Invocation = std::function<RunResult()>;

// Captures one complete coordinator configuration. The returned invocation is
// the only production construction seam; callers never include this .cpp or
// redeclare its DTOs.
[[nodiscard]] Invocation make_startup_recovery_invocation(
    Config config, Dependencies dependencies);

}  // namespace hyperliquid::runtime::startup_recovery
