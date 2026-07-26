#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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

// A modify/amend action identifies the existing order and supplies a complete
// replacement limit order.  Partial updates are intentionally not represented.
struct AmendRequest {
  std::uint64_t order_id{0};
  OrderRequest order;
};

using ModifyRequest = AmendRequest;

struct BatchOrderRequest {
  std::vector<OrderRequest> orders;
};

using BatchPlaceRequest = BatchOrderRequest;

struct BatchCancelRequest {
  std::vector<CancelRequest> cancels;
};

enum class ErrorCode {
  invalid_asset,
  missing_price,
  invalid_price,
  missing_size,
  invalid_size,
  invalid_time_in_force,
  invalid_order_id,
  empty_batch,
  invalid_batch,
  signer_unavailable,
  signing_failed,
  gateway_unavailable,
  callback_unavailable,
};

// Stable categories describe the failure boundary independently of the
// legacy ErrorCode taxonomy.
enum class FailureCategory {
  validation,
  signing,
  timeout,
  dns,
  tcp,
  tls,
  websocket,
  exchange_rejection,
  malformed_response,
  shutdown,
  capacity,
  unknown,
};

[[nodiscard]] std::string_view to_string(FailureCategory category) noexcept;


struct Error {
  ErrorCode code;
  std::string message;
  FailureCategory category{FailureCategory::unknown};
};

[[nodiscard]] bool operator==(const Error&, const Error&) noexcept;

// Returns no value when valid and a stable, machine-readable error otherwise.
[[nodiscard]] std::optional<Error> validate(const OrderRequest& request);
[[nodiscard]] std::optional<Error> validate(const CancelRequest& request);

[[nodiscard]] std::optional<Error> validate(const AmendRequest& request);
[[nodiscard]] std::optional<Error> validate(const BatchOrderRequest& request);
[[nodiscard]] std::optional<Error> validate(const BatchCancelRequest& request);
// Escapes a UTF-8 string according to JSON string rules.  The input is not
// otherwise interpreted or normalized.
[[nodiscard]] std::string escape_json_string(std::string_view value);

// Deterministic Hyperliquid exchange action payloads.  They contain no nonce,
// signature, or transport-specific fields; those belong to the injected boundary.
[[nodiscard]] std::optional<Error> order_payload(const OrderRequest& request,
                                                 std::string& payload);
[[nodiscard]] std::optional<Error> cancel_payload(const CancelRequest& request,
                                                  std::string& payload);
[[nodiscard]] std::optional<Error> amend_payload(const AmendRequest& request,
                                                 std::string& payload);
[[nodiscard]] std::optional<Error> batch_order_payload(
    const BatchOrderRequest& request, std::string& payload);
[[nodiscard]] std::optional<Error> batch_cancel_payload(
    const BatchCancelRequest& request, std::string& payload);

// Descriptive aliases retained for callers that use the command terminology.
[[nodiscard]] std::optional<Error> modify_payload(const ModifyRequest& request,
                                                  std::string& payload);
[[nodiscard]] std::optional<Error> batch_place_payload(
    const BatchPlaceRequest& request, std::string& payload);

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

  // Correlation and order identifiers; empty when the response omits them.
  std::string request_id;
  std::string exchange_order_id;
  std::string client_order_id;
  // Bounded, redacted textual metadata only; raw responses and credentials are
  // never retained in this result.
  std::string status;
  std::string reason;
  // Quantities are base-asset units; zero means the response omitted the value.
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  // Exchange sequence number; zero means unavailable.
  std::uint64_t sequence{0};
  FailureCategory category{FailureCategory::unknown};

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
