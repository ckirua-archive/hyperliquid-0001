#pragma once

#include "durable_order_store.hpp"
#include "risk_config.hpp"
#include "risk_decimal.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hyperliquid::risk {

using Revision = std::uint64_t;

enum class IntentKind : std::uint8_t {
  place,
  cancel,
  amend,
  batch_place,
  batch_cancel,
};

// These values own the parser's canonical representation. Risk never retains a
// view into a transport buffer and never rewrites an intent before signing.
struct PlaceIntent {
  OrderRequest order;
};
struct CancelIntent {
  std::uint64_t exchange_order_id;
};
struct AmendIntent {
  std::uint64_t exchange_order_id;
  OrderRequest replacement;
};
struct BatchPlaceIntent {
  std::vector<OrderRequest> orders;
};
struct BatchCancelIntent {
  std::vector<std::uint64_t> exchange_order_ids;
};
using OrderIntent =
    std::variant<PlaceIntent, CancelIntent, AmendIntent, BatchPlaceIntent,
                 BatchCancelIntent>;

struct RiskContext {
  std::string account;
  PolicyNetwork network;
  central::PrincipalId principal_id;
  RequestId request_id;
  ClientOrderId client_order_id;
  std::chrono::steady_clock::time_point evaluated_at;
};

enum class RiskCode : std::uint8_t {
  kill_switch,
  asset_not_allowed,
  decimal_out_of_range,
  arithmetic_overflow,
  batch_size_limit,
  order_size_limit,
  order_notional_limit,
  market_snapshot_unavailable,
  market_data_stale,
  reference_price_unavailable,
  price_band,
  account_snapshot_unavailable,
  account_state_stale,
  initial_reconciliation_required,
  reduce_only_no_position,
  reduce_only_wrong_side,
  reduce_only_exceeds_position,
  position_limit,
  asset_exposure_limit,
  principal_open_order_limit,
  principal_notional_limit,
  principal_exposure_limit,
  account_open_order_limit,
  account_notional_limit,
  account_exposure_limit,
  global_open_order_limit,
  global_notional_limit,
  global_exposure_limit,
  amend_target_unknown,
  amend_ownership_conflict,
  state_conflict,
  audit_unavailable,
  internal_failure,
};

[[nodiscard]] std::string_view risk_code(RiskCode code) noexcept;

struct RiskRejection {
  RiskCode code;
  std::optional<std::int64_t> asset;
  std::optional<std::size_t> item_index;
  PolicyEpoch policy_epoch;
  Revision snapshot_revision;

  friend bool operator==(const RiskRejection&, const RiskRejection&) = default;
};

struct RiskDelta {
  std::int64_t asset;
  SignedDecimal18 worst_case_quantity;
  NotionalUnits reserved_reference_notional;
  std::uint32_t open_order_count;
  // Amend is represented as one replacement mutation. These fields identify
  // the owned exposure removed by the same compare-and-reserve transaction.
  NotionalUnits released_reference_notional{};
  std::uint32_t released_open_order_count{};

  friend bool operator==(const RiskDelta&, const RiskDelta&) = default;
};

class RiskPermit final {
 public:
  RiskPermit(RiskReservationId reservation_id, PolicyEpoch policy_epoch,
             Revision snapshot_revision, std::vector<RiskDelta> deltas);
  RiskPermit(const RiskPermit&) = delete;
  RiskPermit& operator=(const RiskPermit&) = delete;
  RiskPermit(RiskPermit&&) noexcept = default;
  RiskPermit& operator=(RiskPermit&&) noexcept = default;

  [[nodiscard]] const RiskReservationId& reservation_id() const noexcept;
  [[nodiscard]] PolicyEpoch policy_epoch() const noexcept;
  [[nodiscard]] Revision snapshot_revision() const noexcept;
  [[nodiscard]] std::span<const RiskDelta> deltas() const noexcept;

 private:
  RiskReservationId reservation_id_;
  PolicyEpoch policy_epoch_;
  Revision snapshot_revision_;
  std::vector<RiskDelta> deltas_;
};

struct MarketPrice {
  std::int64_t asset;
  Decimal18 reference_price;
  std::chrono::steady_clock::time_point observed_at;
  std::chrono::system_clock::time_point exchange_time;
  std::uint64_t sequence;
  bool feed_healthy;
};

struct PositionState {
  std::int64_t asset;
  SignedDecimal18 settled_quantity;
};

struct OpenRisk {
  std::int64_t asset;
  central::PrincipalId principal_id;
  std::string client_order_id;
  std::optional<std::uint64_t> exchange_order_id;
  SignedDecimal18 remaining_quantity;
  NotionalUnits reserved_reference_notional;
  bool reduce_only;
  hyperliquid::RiskDisposition disposition;
};

struct AggregateRisk {
  std::uint32_t open_order_count;
  NotionalUnits reserved_reference_notional;
  NotionalUnits gross_reference_exposure;
};

struct RiskSnapshot {
  std::string account;
  Revision account_revision;
  Revision market_revision;
  Revision ledger_revision;
  std::chrono::steady_clock::time_point account_observed_at;
  bool account_healthy;
  bool initial_reconciliation_complete;
  std::vector<MarketPrice> prices;
  std::vector<PositionState> positions;
  std::vector<OpenRisk> open_risk;
  AggregateRisk principal;
  AggregateRisk account_total;
  AggregateRisk global_total;
};

enum class SnapshotError : std::uint8_t {
  market_unavailable,
  account_unavailable,
  unavailable,
  internal,
};

class RiskSnapshotProvider {
 public:
  virtual ~RiskSnapshotProvider() = default;
  [[nodiscard]] virtual std::expected<RiskSnapshot, SnapshotError> snapshot(
      std::string_view account, const central::PrincipalId& principal_id,
      std::span<const std::int64_t> assets) const = 0;
};

enum class ReservationError : std::uint8_t {
  state_conflict,
  audit_unavailable,
  unavailable,
  internal,
};
struct RiskDecisionRecord;
class RiskAuditSink;


class RiskReservationStore {
 public:
  virtual ~RiskReservationStore() = default;
  // Atomically compares all three revisions, creates one aggregate
  // reservation, and persists the completed allow audit record. The supplied
  // record is a draft whose reservation_id is filled by the transaction. A
  // replay returns the original permit and never reserves or audits twice.
  [[nodiscard]] virtual std::expected<RiskPermit, ReservationError>
  compare_and_reserve(const RiskContext& context, PolicyEpoch policy_epoch,
                      Revision expected_account, Revision expected_market,
                      Revision expected_ledger,
                      std::span<const RiskDelta> deltas,
                      const RiskDecisionRecord& allow_record,
                      RiskAuditSink& audit) = 0;
};

enum class RiskDecision : std::uint8_t { allowed, rejected };

struct RiskDecisionRecord {
  RiskDecision decision;
  IntentKind intent_kind;
  central::PrincipalId principal_id;
  RequestId request_id;
  ClientOrderId client_order_id;
  std::string account;
  PolicyNetwork network;
  PolicyEpoch policy_epoch;
  Revision account_revision;
  Revision market_revision;
  Revision ledger_revision;
  std::optional<RiskCode> rejection_code;
  std::optional<std::int64_t> asset;
  std::optional<std::size_t> item_index;
  std::optional<RiskReservationId> reservation_id;
  std::chrono::steady_clock::time_point evaluated_at;
  std::vector<std::int64_t> assets;
};

enum class AuditError : std::uint8_t { unavailable, internal };

class RiskAuditSink {
 public:
  virtual ~RiskAuditSink() = default;
  [[nodiscard]] virtual std::expected<void, AuditError> record(
      const RiskDecisionRecord& decision) = 0;
};

enum class KillReason : std::uint8_t {
  startup,
  operator_request,
  provider_unhealthy,
  arithmetic_failure,
  store_unavailable,
  audit_unavailable,
  internal_failure,
};

struct KillSwitchSnapshot {
  bool engaged;
  std::uint64_t generation;
  KillReason reason;
};

enum class KillSwitchError : std::uint8_t {
  invalid_reason,
  generation_conflict,
};

class RuntimeRiskControl final {
 public:
  RuntimeRiskControl() noexcept = default;
  explicit RuntimeRiskControl(bool initially_engaged) noexcept
      : state_{initially_engaged, 1U, KillReason::startup} {}

  [[nodiscard]] KillSwitchSnapshot snapshot() const noexcept;
  void engage(KillReason reason) noexcept;
  [[nodiscard]] std::expected<KillSwitchSnapshot, KillSwitchError> disengage(
      const central::PrincipalId& operator_principal, std::string_view reason,
      std::uint64_t expected_generation) noexcept;

 private:
  mutable std::mutex state_mutex_;
  KillSwitchSnapshot state_{true, 1, KillReason::startup};
};

class RiskService final {
 public:
  RiskService(const RiskPolicyPublisher& policies, RuntimeRiskControl& control,
              const RiskSnapshotProvider& snapshots,
              RiskReservationStore& reservations, RiskAuditSink& audit) noexcept;

  [[nodiscard]] std::expected<RiskPermit, RiskRejection> evaluate_and_reserve(
      const OrderIntent& intent, const RiskContext& context) noexcept;

 private:
  const RiskPolicyPublisher& policies_;
  RuntimeRiskControl& control_;
  const RiskSnapshotProvider& snapshots_;
  RiskReservationStore& reservations_;
  RiskAuditSink& audit_;
  mutable std::mutex sequence_mutex_;
  mutable std::map<std::int64_t, std::uint64_t> highest_market_sequences_;
};

}  // namespace hyperliquid::risk
