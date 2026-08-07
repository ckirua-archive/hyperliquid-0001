#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "hyperliquid.hpp"
#include "runtime.hpp"

namespace hyperliquid {

enum class SignedActionErrorCode {
  invalid_action_json,
  missing_signature,
  invalid_signature_json,
  invalid_vault_address,
  nonce_allocator_unavailable,
  signer_unavailable,
  signing_failed,
};

struct SignedActionError {
  SignedActionErrorCode code;
  std::string message;
};

[[nodiscard]] bool operator==(const SignedActionError& left,
                              const SignedActionError& right) noexcept;

// The input supplied to an ActionSigner is deliberately structured, rather than
// an invented cryptographic preimage.  A signer may apply Hyperliquid's exact
// protocol and return the resulting signature object as JSON.
struct SigningRequest {
  std::string_view action_json;
  std::uint64_t nonce{0};
  std::optional<std::string_view> vault_address;
  std::optional<std::uint64_t> expires_after;
};

class ActionSigner {
 public:
  using Result = std::expected<std::string, SignedActionError>;

  virtual ~ActionSigner() = default;
  [[nodiscard]] virtual Result sign(const SigningRequest& request) = 0;
};

// A validated, immutable signed action.  Construction is intentionally gated by
// create(): unsigned or non-object signature values cannot become envelopes.
class SignedAction {
 public:
  using Result = std::expected<SignedAction, SignedActionError>;

  [[nodiscard]] static Result create(
      std::string action_json, std::uint64_t nonce, std::string signature_json,
      std::optional<std::string> vault_address = std::nullopt,
      std::optional<std::uint64_t> expires_after = std::nullopt);

  // Alias for callers that prefer the terminology used by the exchange API.
  [[nodiscard]] static Result from_parts(
      std::string action_json, std::uint64_t nonce, std::string signature_json,
      std::optional<std::string> vault_address = std::nullopt,
      std::optional<std::uint64_t> expires_after = std::nullopt);

  [[nodiscard]] std::string_view action_json() const noexcept {
    return action_json_;
  }
  [[nodiscard]] std::uint64_t nonce() const noexcept { return nonce_; }
  [[nodiscard]] std::string_view signature_json() const noexcept {
    return signature_json_;
  }
  [[nodiscard]] const std::optional<std::string>& vault_address() const noexcept {
    return vault_address_;
  }
  [[nodiscard]] const std::optional<std::uint64_t>& expires_after() const noexcept {
    return expires_after_;
  }

  // Deterministic HTTP POST /exchange JSON.  These methods never call a signer.
  [[nodiscard]] std::string serialize_http() const;

  // Deterministic WebSocket post request wrapping the same action payload.
  [[nodiscard]] std::string serialize_websocket(std::uint64_t id) const;

 private:
  SignedAction(std::string action_json, std::uint64_t nonce,
               std::string signature_json,
               std::optional<std::string> vault_address,
               std::optional<std::uint64_t> expires_after);

  std::string action_json_;
  std::uint64_t nonce_;
  std::string signature_json_;
  std::optional<std::string> vault_address_;
  std::optional<std::uint64_t> expires_after_;
};

// The API also calls a signed action an action envelope.
using ActionEnvelope = SignedAction;

class SignedActionBuilder {
 public:
  SignedActionBuilder(runtime::NonceAllocator& nonce_allocator,
                       ActionSigner& signer) noexcept;

  [[nodiscard]] SignedAction::Result build(
      std::string_view action_json,
      std::optional<std::string_view> vault_address = std::nullopt,
      std::optional<std::uint64_t> expires_after = std::nullopt);

 private:
  runtime::NonceAllocator* nonce_allocator_;
  ActionSigner* signer_;
};

using ActionEnvelopeBuilder = SignedActionBuilder;

}  // namespace hyperliquid
