#pragma once

#include "durable_order_store.hpp"
#include "risk_decimal.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
namespace hyperliquid {

struct AccountSnapshotCoverage {
  bool positions{false};
  bool balances{false};
  bool margin{false};
  bool exposure{false};
  bool open_orders{false};
  bool indeterminate_submissions{false};

  [[nodiscard]] constexpr bool complete() const noexcept {
    return positions && balances && margin && exposure && open_orders &&
           indeterminate_submissions;
  }

  friend bool operator==(const AccountSnapshotCoverage&,
                         const AccountSnapshotCoverage&) = default;
};

struct AccountPositionState {
  std::int64_t asset{};
  risk::SignedDecimal18 settled_quantity{risk::SignedDecimal18::zero()};

  friend bool operator==(const AccountPositionState&,
                         const AccountPositionState&) = default;
};

struct AccountBalanceState {
  std::string asset;
  risk::Decimal18 total;
  risk::Decimal18 hold;
  risk::Decimal18 available;

  friend bool operator==(const AccountBalanceState&,
                         const AccountBalanceState&) = default;
};

struct AccountMarginState {
  risk::SignedDecimal18 account_value{risk::SignedDecimal18::zero()};
  risk::Decimal18 withdrawable;
  risk::Decimal18 margin_used;
  risk::NotionalUnits total_reference_exposure{};

  friend bool operator==(const AccountMarginState&,
                         const AccountMarginState&) = default;
};

// Exposure components are scale-36 exact reference notionals. The total must
// equal the checked sum of the other three components.
struct AccountAssetExposure {
  std::int64_t asset{};
  risk::NotionalUnits position_reference_notional{};
  risk::NotionalUnits open_order_reference_notional{};
  risk::NotionalUnits unknown_submission_reference_notional{};
  risk::NotionalUnits total_reference_notional{};

  friend bool operator==(const AccountAssetExposure&,
                         const AccountAssetExposure&) = default;
};

struct AccountOpenOrderState {
  ClientOrderKey client_order;
  ExchangeOrderId exchange_order_id;
  std::int64_t asset{};
  risk::SignedDecimal18 remaining_quantity{risk::SignedDecimal18::zero()};
  risk::NotionalUnits reserved_reference_notional{};
  bool reduce_only{false};

  friend bool operator==(const AccountOpenOrderState&,
                         const AccountOpenOrderState&) = default;
};

// An indeterminate exchange submission is represented separately from an open
// order so snapshot absence cannot accidentally release its maximum exposure.
struct IndeterminateSubmissionReservation {
  RiskReservationId reservation_id;
  ClientOrderKey client_order;
  std::int64_t asset{};
  risk::SignedDecimal18 maximum_quantity{risk::SignedDecimal18::zero()};
  risk::NotionalUnits reserved_reference_notional{};
  bool reduce_only{false};

  friend bool operator==(const IndeterminateSubmissionReservation&,
                         const IndeterminateSubmissionReservation&) = default;
};

struct AccountStateSnapshot {
  std::string account;
  std::uint64_t snapshot_generation{};
  std::uint64_t exchange_watermark{};
  std::chrono::steady_clock::time_point fetched_at;
  AccountSnapshotCoverage coverage;
  std::vector<AccountPositionState> positions;
  std::vector<AccountBalanceState> balances;
  AccountMarginState margin;
  std::vector<AccountAssetExposure> exposure;
  std::vector<AccountOpenOrderState> open_orders;
  std::vector<IndeterminateSubmissionReservation>
      indeterminate_submissions;

  friend bool operator==(const AccountStateSnapshot&,
                         const AccountStateSnapshot&) = default;
};

enum class AccountStateProjectionError : std::uint8_t {
  unavailable,
  incomplete_snapshot,
  stale_snapshot,
  future_snapshot,
  account_mismatch,
  out_of_order,
  contradictory_data,
};

enum class AccountStateApplyDisposition : std::uint8_t {
  applied,
  idempotent,
};

class AccountStateProjection final {
 public:
  AccountStateProjection(std::string expected_account,
                         std::chrono::steady_clock::duration maximum_age);

  [[nodiscard]] std::expected<AccountStateApplyDisposition,
                              AccountStateProjectionError>
  apply(AccountStateSnapshot snapshot,
        std::chrono::steady_clock::time_point now);

  [[nodiscard]] std::expected<
      std::reference_wrapper<const AccountStateSnapshot>,
      AccountStateProjectionError>
  current(std::chrono::steady_clock::time_point now) const noexcept;

  [[nodiscard]] bool ready(
      std::chrono::steady_clock::time_point now) const noexcept;

 private:
  std::string expected_account_;
  std::chrono::steady_clock::duration maximum_age_;
  std::optional<AccountStateSnapshot> current_;
};

enum class AccountStateErrorCode {
  invalid_user,
  callback_unavailable,
  callback_failure,
  malformed_response,
  missing_field,
  invalid_number,
};

struct AccountStateError {
  AccountStateErrorCode code{AccountStateErrorCode::malformed_response};
  std::string message;
  std::string endpoint;
};

struct PerpAccountState {
  long double account_value{0.0L};
  long double withdrawable{0.0L};
};

struct SpotUsdcState {
  long double total{0.0L};
  long double hold{0.0L};
  long double available{0.0L};
};

struct UnifiedSnapshot {
  SpotUsdcState spot_usdc;
  long double perp_account_value{0.0L};
  long double perp_withdrawable{0.0L};
};

using AccountStateResult = std::expected<UnifiedSnapshot, AccountStateError>;
using PerpStateResult = std::expected<PerpAccountState, AccountStateError>;
using SpotStateResult = std::expected<SpotUsdcState, AccountStateError>;

// The callback owns HTTP, authentication, retries, and endpoint selection. It
// receives the JSON body for an info request and returns the response body. An
// exception is converted into AccountStateError by AccountStateService.
using InfoPost = std::function<std::string(std::string)>;

class AccountStateService {
 public:
  explicit AccountStateService(InfoPost info_post);

  // Reads the composite webData2 response. The response must contain both the
  // perp clearinghouse and a spot USDC balance.
  [[nodiscard]] AccountStateResult query(std::string_view user) const;
  [[nodiscard]] AccountStateResult query_web_data2(std::string_view user) const;

  [[nodiscard]] PerpStateResult query_clearinghouse_state(std::string_view user) const;
  [[nodiscard]] SpotStateResult query_spot_clearinghouse_state(std::string_view user) const;

  // Pure extraction helpers are useful for callers that already own a response
  // body and make parsing independent from any network implementation.
  [[nodiscard]] static PerpStateResult parse_clearinghouse_state(std::string_view body);
  [[nodiscard]] static SpotStateResult parse_spot_clearinghouse_state(std::string_view body);
  [[nodiscard]] static AccountStateResult parse_web_data2(std::string_view body);

 private:
  InfoPost info_post_;
};

}  // namespace hyperliquid
