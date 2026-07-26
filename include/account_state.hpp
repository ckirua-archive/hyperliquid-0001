#pragma once

#include <expected>
#include <functional>
#include <string>
#include <string_view>

namespace hyperliquid {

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
