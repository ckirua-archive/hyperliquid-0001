#include "signed_action.hpp"

#include <cstddef>
#include <exception>
#include <utility>

namespace hyperliquid {
namespace {

[[nodiscard]] SignedActionError make_error(SignedActionErrorCode code,
                                           std::string message) {
  return SignedActionError{code, std::move(message)};
}

[[nodiscard]] bool whitespace(const char value) noexcept {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r';
}

[[nodiscard]] bool hex_digit(const char value) noexcept {
  return (value >= '0' && value <= '9') ||
         (value >= 'a' && value <= 'f') ||
         (value >= 'A' && value <= 'F');
}

// This parser answers the structural question needed at this boundary. The
// generic object path does not interpret action members; signature_document()
// additionally validates the required Hyperliquid signature fields.
class JsonParser {
 public:
  explicit JsonParser(std::string_view text) : text_(text) {}

  [[nodiscard]] bool object_document() {
    skip_space();
    if (!parse_object(0U)) return false;
    skip_space();
    return position_ == text_.size();
  }
  [[nodiscard]] bool signature_document() {
    skip_space();
    if (position_ >= text_.size() || text_[position_] != '{') return false;
    ++position_;
    skip_space();
    bool has_r = false;
    bool has_s = false;
    bool has_v = false;
    if (position_ < text_.size() && text_[position_] == '}') return false;
    for (;;) {
      skip_space();
      const std::size_t key_start = position_;
      if (!parse_string()) return false;
      const std::string_view key =
          text_.substr(key_start, position_ - key_start);
      skip_space();
      if (position_ >= text_.size() || text_[position_] != ':') return false;
      ++position_;
      if (key == R"("r")") {
        if (has_r || !parse_hex_string()) return false;
        has_r = true;
      } else if (key == R"("s")") {
        if (has_s || !parse_hex_string()) return false;
        has_s = true;
      } else if (key == R"("v")") {
        if (has_v || !parse_version()) return false;
        has_v = true;
      } else if (!parse_value(0U)) {
        return false;
      }
      skip_space();
      if (position_ >= text_.size()) return false;
      if (text_[position_] == '}') {
        ++position_;
        break;
      }
      if (text_[position_] != ',') return false;
      ++position_;
    }
    skip_space();
    return has_r && has_s && has_v && position_ == text_.size();
  }

 private:
  [[nodiscard]] bool parse_hex_string() {
    if (position_ >= text_.size() || text_[position_] != '"') return false;
    ++position_;
    if (position_ + 2U > text_.size() || text_[position_] != '0' ||
        text_[position_ + 1U] != 'x') {
      return false;
    }
    position_ += 2U;
    const std::size_t digit_start = position_;
    while (position_ < text_.size() && hex_digit(text_[position_])) {
      ++position_;
    }
    if (position_ == digit_start || position_ >= text_.size() ||
        text_[position_] != '"') {
      return false;
    }
    ++position_;
    return true;
  }

  [[nodiscard]] bool parse_version() {
    const std::size_t start = position_;
    if (!parse_number()) return false;
    const std::string_view version = text_.substr(start, position_ - start);
    return version == "27" || version == "28";
  }

  void skip_space() noexcept {
    while (position_ < text_.size() && whitespace(text_[position_])) ++position_;
  }

  [[nodiscard]] bool parse_value(std::size_t depth) {
    if (depth > 128U) return false;
    skip_space();
    if (position_ >= text_.size()) return false;
    switch (text_[position_]) {
      case '{':
        return parse_object(depth + 1U);
      case '[':
        return parse_array(depth + 1U);
      case '"':
        return parse_string();
      case 't':
        return parse_literal("true");
      case 'f':
        return parse_literal("false");
      case 'n':
        return parse_literal("null");
      default:
        return parse_number();
    }
  }

  [[nodiscard]] bool parse_object(std::size_t depth) {
    if (position_ >= text_.size() || text_[position_] != '{') return false;
    ++position_;
    skip_space();
    if (position_ < text_.size() && text_[position_] == '}') {
      ++position_;
      return true;
    }
    for (;;) {
      skip_space();
      if (!parse_string()) return false;
      skip_space();
      if (position_ >= text_.size() || text_[position_] != ':') return false;
      ++position_;
      if (!parse_value(depth)) return false;
      skip_space();
      if (position_ >= text_.size()) return false;
      if (text_[position_] == '}') {
        ++position_;
        return true;
      }
      if (text_[position_] != ',') return false;
      ++position_;
    }
  }

  [[nodiscard]] bool parse_array(std::size_t depth) {
    if (position_ >= text_.size() || text_[position_] != '[') return false;
    ++position_;
    skip_space();
    if (position_ < text_.size() && text_[position_] == ']') {
      ++position_;
      return true;
    }
    for (;;) {
      if (!parse_value(depth)) return false;
      skip_space();
      if (position_ >= text_.size()) return false;
      if (text_[position_] == ']') {
        ++position_;
        return true;
      }
      if (text_[position_] != ',') return false;
      ++position_;
    }
  }

  [[nodiscard]] bool parse_string() {
    if (position_ >= text_.size() || text_[position_] != '"') return false;
    ++position_;
    while (position_ < text_.size()) {
      const unsigned char value = static_cast<unsigned char>(text_[position_++]);
      if (value == '"') return true;
      if (value < 0x20U) return false;
      if (value != '\\') continue;
      if (position_ >= text_.size()) return false;
      const char escaped = text_[position_++];
      switch (escaped) {
        case '"':
        case '\\':
        case '/':
        case 'b':
        case 'f':
        case 'n':
        case 'r':
        case 't':
          break;
        case 'u':
          if (position_ + 4U > text_.size()) return false;
          for (std::size_t index = 0; index < 4U; ++index) {
            if (!hex_digit(text_[position_ + index])) return false;
          }
          position_ += 4U;
          break;
        default:
          return false;
      }
    }
    return false;
  }

  [[nodiscard]] bool parse_literal(std::string_view literal) {
    if (text_.substr(position_, literal.size()) != literal) return false;
    position_ += literal.size();
    return true;
  }

  [[nodiscard]] bool parse_number() {
    const std::size_t start = position_;
    if (position_ < text_.size() && text_[position_] == '-') ++position_;
    if (position_ >= text_.size()) return false;
    if (text_[position_] == '0') {
      ++position_;
      if (position_ < text_.size() && text_[position_] >= '0' &&
          text_[position_] <= '9') {
        return false;
      }
    } else {
      if (text_[position_] < '1' || text_[position_] > '9') return false;
      while (position_ < text_.size() && text_[position_] >= '0' &&
             text_[position_] <= '9') {
        ++position_;
      }
    }
    if (position_ < text_.size() && text_[position_] == '.') {
      ++position_;
      const std::size_t fraction_start = position_;
      while (position_ < text_.size() && text_[position_] >= '0' &&
             text_[position_] <= '9') {
        ++position_;
      }
      if (fraction_start == position_) return false;
    }
    if (position_ < text_.size() &&
        (text_[position_] == 'e' || text_[position_] == 'E')) {
      ++position_;
      if (position_ < text_.size() &&
          (text_[position_] == '+' || text_[position_] == '-')) {
        ++position_;
      }
      const std::size_t exponent_start = position_;
      while (position_ < text_.size() && text_[position_] >= '0' &&
             text_[position_] <= '9') {
        ++position_;
      }
      if (exponent_start == position_) return false;
    }
    return position_ != start;
  }

  std::string_view text_;
  std::size_t position_{0};
};

[[nodiscard]] bool valid_signature_json(std::string_view value) {
  JsonParser parser(value);
  return parser.signature_document();
}

[[nodiscard]] bool valid_vault_address(std::string_view value) noexcept {
  if (value.size() != 42U || value[0] != '0' || value[1] != 'x') {
    return false;
  }
  for (std::size_t index = 2U; index < value.size(); ++index) {
    if (!hex_digit(value[index])) return false;
  }
  return true;
}
[[nodiscard]] bool object_json(std::string_view value) {
  return !value.empty() && JsonParser(value).object_document();
}

}  // namespace

bool operator==(const SignedActionError& left,
                const SignedActionError& right) noexcept {
  return left.code == right.code && left.message == right.message;
}

SignedAction::SignedAction(std::string action_json, std::uint64_t nonce,
                           std::string signature_json,
                           std::optional<std::string> vault_address,
                           std::optional<std::uint64_t> expires_after)
    : action_json_(std::move(action_json)),
      nonce_(nonce),
      signature_json_(std::move(signature_json)),
      vault_address_(std::move(vault_address)),
      expires_after_(expires_after) {}

SignedAction::Result SignedAction::create(
    std::string action_json, std::uint64_t nonce, std::string signature_json,
    std::optional<std::string> vault_address,
    std::optional<std::uint64_t> expires_after) {
  if (!object_json(action_json)) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json must be a complete JSON object"));
  }
  if (signature_json.empty()) {
    return std::unexpected(make_error(SignedActionErrorCode::missing_signature,
                                      "signature JSON is required"));
  }
  if (!valid_signature_json(signature_json)) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_signature_json,
        "signature_json must contain valid r, s, and v fields"));
  }
  if (vault_address.has_value() &&
      !valid_vault_address(*vault_address)) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_vault_address,
        "vault_address must be a 0x-prefixed 40-hex-character address"));
  }
  return SignedAction(std::move(action_json), nonce, std::move(signature_json),
                      std::move(vault_address), expires_after);
}

SignedAction::Result SignedAction::from_parts(
    std::string action_json, std::uint64_t nonce, std::string signature_json,
    std::optional<std::string> vault_address,
    std::optional<std::uint64_t> expires_after) {
  return create(std::move(action_json), nonce, std::move(signature_json),
                std::move(vault_address), expires_after);
}

std::string SignedAction::serialize_http() const {
  std::string payload;
  payload.reserve(64U + action_json_.size() + signature_json_.size() +
                  (vault_address_.has_value() ? vault_address_->size() : 0U));
  payload += R"({"action":)";
  payload += action_json_;
  payload += R"(,"nonce":)";
  payload += std::to_string(nonce_);
  payload += R"(,"signature":)";
  payload += signature_json_;
  if (vault_address_.has_value()) {
    payload += R"(,"vaultAddress":")";
    payload += escape_json_string(*vault_address_);
    payload += '"';
  }
  if (expires_after_.has_value()) {
    payload += R"(,"expiresAfter":)";
    payload += std::to_string(*expires_after_);
  }
  payload += '}';
  return payload;
}

std::string SignedAction::serialize_websocket(std::uint64_t id) const {
  const std::string http_payload = serialize_http();
  std::string envelope;
  envelope.reserve(64U + http_payload.size());
  envelope += R"({"method":"post","id":)";
  envelope += std::to_string(id);
  envelope += R"(,"request":{"type":"action","payload":)";
  envelope += http_payload;
  envelope += R"(}})";
  return envelope;
}

SignedActionBuilder::SignedActionBuilder(runtime::NonceAllocator& nonce_allocator,
                                         ActionSigner& signer) noexcept
    : nonce_allocator_(&nonce_allocator), signer_(&signer) {}

SignedAction::Result SignedActionBuilder::build(
    std::string_view action_json, std::optional<std::string_view> vault_address,
    std::optional<std::uint64_t> expires_after) {
  if (!object_json(action_json)) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json must be a complete JSON object"));
  }
  if (vault_address.has_value() &&
      !valid_vault_address(*vault_address)) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_vault_address,
        "vault_address must be a 0x-prefixed 40-hex-character address"));
  }
  if (nonce_allocator_ == nullptr) {
    return std::unexpected(make_error(
        SignedActionErrorCode::nonce_allocator_unavailable,
        "a nonce allocator is required"));
  }
  if (signer_ == nullptr) {
    return std::unexpected(make_error(SignedActionErrorCode::signer_unavailable,
                                      "an action signer is required"));
  }

  std::uint64_t nonce = 0;
  try {
    nonce = nonce_allocator_->next();
  } catch (const std::exception& exception) {
    return std::unexpected(make_error(
        SignedActionErrorCode::nonce_allocator_unavailable,
        std::string("nonce allocation failed: ") + exception.what()));
  } catch (...) {
    return std::unexpected(make_error(
        SignedActionErrorCode::nonce_allocator_unavailable,
        "nonce allocation failed"));
  }

  const SigningRequest request{action_json, nonce, vault_address, expires_after};
  ActionSigner::Result signature;
  try {
    signature = signer_->sign(request);
  } catch (const std::exception& exception) {
    return std::unexpected(make_error(
        SignedActionErrorCode::signing_failed,
        std::string("action signer failed: ") + exception.what()));
  } catch (...) {
    return std::unexpected(make_error(SignedActionErrorCode::signing_failed,
                                      "action signer failed"));
  }
  if (!signature.has_value()) return std::unexpected(std::move(signature.error()));

  std::optional<std::string> copied_vault;
  if (vault_address.has_value()) copied_vault = std::string(*vault_address);
  return SignedAction::create(std::string(action_json), nonce,
                              std::move(*signature), std::move(copied_vault),
                              expires_after);
}

}  // namespace hyperliquid
