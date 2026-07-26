#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace hyperliquid {

// Hyperliquid's action wire format uses decimal numbers encoded as strings.  Keeping
// them as strings avoids a lossy binary floating-point round trip before signing.
struct OrderRequest {
  std::int64_t asset{-1};
  bool is_buy{false};
  std::string price;
  std::string size;
  bool reduce_only{false};
  std::string time_in_force{"Gtc"};
};

struct CancelRequest {
  std::int64_t asset{-1};
  std::uint64_t order_id{0};
};

enum class ErrorCode {
  invalid_asset,
  missing_price,
  invalid_price,
  missing_size,
  invalid_size,
  invalid_time_in_force,
  invalid_order_id,
  signer_unavailable,
  signing_failed,
  gateway_unavailable,
  callback_unavailable,
};

struct Error {
  ErrorCode code;
  std::string message;
};

[[nodiscard]] bool operator==(const Error&, const Error&) noexcept;

// Returns no value when valid and a stable, machine-readable error otherwise.
[[nodiscard]] std::optional<Error> validate(const OrderRequest& request);
[[nodiscard]] std::optional<Error> validate(const CancelRequest& request);

// Escapes a UTF-8 string according to JSON string rules.  The input is not
// otherwise interpreted or normalized.
[[nodiscard]] std::string escape_json_string(std::string_view value);

// Deterministic Hyperliquid exchange action payloads.  They contain no nonce,
// signature, or transport-specific fields; those belong to the injected boundary.
[[nodiscard]] std::optional<Error> order_payload(const OrderRequest& request,
                                                 std::string& payload);
[[nodiscard]] std::optional<Error> cancel_payload(const CancelRequest& request,
                                                  std::string& payload);

struct SignResult {
  std::string signature;
  std::optional<Error> error;
  [[nodiscard]] bool ok() const noexcept { return !error.has_value(); }
};

// Signing is deliberately an injected concern.  This interface does not make
// cryptographic claims and has no dependency on a particular signing library.
class Signer {
 public:
  virtual ~Signer() = default;
  [[nodiscard]] virtual SignResult sign(std::string_view payload) = 0;
};

struct SubmitResult {
  bool accepted{false};
  std::optional<Error> error;
  [[nodiscard]] bool ok() const noexcept { return accepted && !error.has_value(); }
};

using SubmitCallback = std::function<void(SubmitResult)>;

// A gateway owns transport and exchange response handling.  Implementations must
// call callback when the submission receives a definitive result; this boundary
// never performs network I/O itself.
class ExchangeGateway {
 public:
  virtual ~ExchangeGateway() = default;
  virtual void submit(std::string payload, std::string signature,
                      SubmitCallback callback) = 0;
};

// Validates, serializes, signs, and delegates an action.  A successful return
// from submit_* means only that the gateway was invoked; acceptance is reported
// exclusively through SubmitCallback.
class PrivateActionBoundary {
 public:
  PrivateActionBoundary(Signer* signer, ExchangeGateway* gateway) noexcept;

  // The callback is required even for immediate failures, so callers never infer
  // acceptance from a missing callback or from a void return.
  void submit_order(const OrderRequest& request, SubmitCallback callback) const;
  void submit_cancel(const CancelRequest& request, SubmitCallback callback) const;

 private:
  void submit_payload(std::string payload, SubmitCallback callback) const;

  Signer* signer_;
  ExchangeGateway* gateway_;
};

}  // namespace hyperliquid
