#pragma once

#include "account_state.hpp"
#include "reconciliation.hpp"
#include "risk.hpp"

#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace hyperliquid::risk {

// Immutable market input captured by the same authority that owns the durable
// reservation revision. A reader never observes a partially published feed.
struct MarketStateSnapshot {
  Revision generation{};
  std::vector<MarketPrice> prices;

  friend bool operator==(const MarketStateSnapshot&,
                         const MarketStateSnapshot&) = default;
};

// Durable fallback exposure. Account feed rows are preferred when they contain
// newer exact remaining quantities; these records ensure that a feed omission,
// disconnect, or restart cannot release reserved or indeterminate exposure.
struct DurableRiskDelta {
  RiskDelta delta;
  bool reduce_only{false};

  friend bool operator==(const DurableRiskDelta&,
                         const DurableRiskDelta&) = default;
};

struct DurableRiskReservationState {
  RiskReservationId reservation_id;
  central::PrincipalId principal_id;
  ClientOrderId client_order_id;
  RiskDisposition disposition;
  // Exchange watermark durably observed when this reservation state was
  // written. An account-feed row can supersede open exposure only when its
  // watermark is strictly newer and every risk-bearing field agrees exactly.
  Revision account_exchange_watermark{};
  std::vector<DurableRiskDelta> deltas;

  friend bool operator==(const DurableRiskReservationState&,
                         const DurableRiskReservationState&) = default;
};

struct DurableRiskLedgerSnapshot {
  Revision generation{};
  PolicyEpoch policy_epoch{};
  central::FenceToken fence{};
  bool initial_reconciliation_complete{false};
  std::vector<DurableRiskReservationState> reservations;

  // This is the durable process-global aggregate, including every managed
  // account. It is not reconstructed from this account's feed.
  AggregateRisk global_total{};

  friend bool operator==(const DurableRiskLedgerSnapshot&,
                         const DurableRiskLedgerSnapshot&) = default;
};

// All members are immutable and belong to one coherent read transaction. The
// authority must not return independently sampled objects under one view.
struct RiskStateView {
  std::shared_ptr<const AccountStateSnapshot> account;
  std::shared_ptr<const MarketStateSnapshot> market;
  std::shared_ptr<const DurableRiskLedgerSnapshot> ledger;
};

// Keeps the canonical ReservationError while preserving a typed durable-store
// cause such as StoreErrorCode::stale_fence or StoreErrorCode::full.
struct RiskStateTransactionError {
  ReservationError error;
  std::optional<StoreError> store_error;

  friend bool operator==(const RiskStateTransactionError&,
                         const RiskStateTransactionError&) = default;
};

// Durable implementation boundary. W6 implements this transactionally. The
// compare operation must validate account, market, ledger, policy, and the full
// FenceToken associated with context's durable request before inserting one
// aggregate reservation and its allow audit record. It must not retry.
class RiskStateAuthority {
 public:
  virtual ~RiskStateAuthority() = default;

  [[nodiscard]] virtual std::expected<RiskStateView, SnapshotError> read(
      std::string_view account, const central::PrincipalId& principal_id,
      std::span<const std::int64_t> assets) const = 0;

  [[nodiscard]] virtual std::expected<RiskPermit, RiskStateTransactionError>
  compare_and_reserve(const RiskContext& context, PolicyEpoch policy_epoch,
                      Revision expected_account, Revision expected_market,
                      Revision expected_ledger,
                      std::span<const RiskDelta> deltas,
                      const RiskDecisionRecord& allow_record,
                      RiskAuditSink& audit) = 0;

  [[nodiscard]] virtual std::expected<void, RiskStateTransactionError>
  apply_outcome(const RiskReservationId& reservation_id,
                const central::FenceToken& expected_fence,
                const NormalizedOrderOutcome& outcome) = 0;

  [[nodiscard]] virtual std::expected<void, RiskStateTransactionError>
  reconcile(const RiskReservationId& reservation_id,
            const central::FenceToken& expected_fence,
            const ReconciledRecoveryRecord& result) = 0;
};

// Exact adapter only: it owns no feed copy and no reservation authority.
class RiskStateAdapter final : public RiskSnapshotProvider,
                               public RiskReservationStore {
 public:
  explicit RiskStateAdapter(RiskStateAuthority& authority) noexcept;

  [[nodiscard]] std::expected<RiskSnapshot, SnapshotError> snapshot(
      std::string_view account, const central::PrincipalId& principal_id,
      std::span<const std::int64_t> assets) const override;

  [[nodiscard]] std::expected<RiskPermit, ReservationError>
  compare_and_reserve(const RiskContext& context, PolicyEpoch policy_epoch,
                      Revision expected_account, Revision expected_market,
                      Revision expected_ledger,
                      std::span<const RiskDelta> deltas,
                      const RiskDecisionRecord& allow_record,
                      RiskAuditSink& audit) override;

  [[nodiscard]] std::expected<void, RiskStateTransactionError> apply_outcome(
      const RiskReservationId& reservation_id,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& outcome);

  [[nodiscard]] std::expected<void, RiskStateTransactionError> reconcile(
      const RiskReservationId& reservation_id,
      const central::FenceToken& expected_fence,
      const ReconciledRecoveryRecord& result);

 private:
  RiskStateAuthority& authority_;
};

[[nodiscard]] constexpr bool retains_risk_exposure(
    RiskDisposition disposition) noexcept {
  return disposition != RiskDisposition::released;
}

// Canonical outcome-to-disposition rule used by durable implementations.
// Ambiguous outcomes always retain the maximum reservation.
[[nodiscard]] RiskDisposition risk_disposition_after(
    const NormalizedOrderOutcome& outcome) noexcept;

}  // namespace hyperliquid::risk
