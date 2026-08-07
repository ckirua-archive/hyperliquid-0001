#pragma once

#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace central {

using ClientId = std::uint64_t;

enum class PrincipalError {
  empty,
  too_long,
  invalid_character,
  invalid_path_segment,
  trailing_slash,
};

class PrincipalId {
 public:
  static constexpr std::size_t max_size = 128;

  [[nodiscard]] static std::expected<PrincipalId, PrincipalError> parse(
      std::string_view value) {
    if (value.empty()) return std::unexpected(PrincipalError::empty);
    if (value.size() > max_size)
      return std::unexpected(PrincipalError::too_long);
    if (!ascii_alnum(static_cast<unsigned char>(value.front())))
      return std::unexpected(PrincipalError::invalid_character);
    if (value.back() == '/')
      return std::unexpected(PrincipalError::trailing_slash);

    std::size_t segment_begin = 0;
    for (std::size_t index = 0; index < value.size(); ++index) {
      const auto character = static_cast<unsigned char>(value[index]);
      if (!principal_character(character))
        return std::unexpected(PrincipalError::invalid_character);
      if (character == static_cast<unsigned char>('/')) {
        if (value.substr(segment_begin, index - segment_begin) == "..")
          return std::unexpected(PrincipalError::invalid_path_segment);
        segment_begin = index + 1U;
      }
    }
    if (value.substr(segment_begin) == "..")
      return std::unexpected(PrincipalError::invalid_path_segment);
    return PrincipalId{std::string{value}};
  }

  [[nodiscard]] std::string_view value() const noexcept { return value_; }

  friend bool operator==(const PrincipalId&, const PrincipalId&) = default;
  friend std::strong_ordering operator<=>(const PrincipalId& lhs,
                                           const PrincipalId& rhs) noexcept {
    return lhs.value_ <=> rhs.value_;
  }

 private:
  [[nodiscard]] static constexpr bool ascii_alnum(
      unsigned char character) noexcept {
    return (character >= static_cast<unsigned char>('A') &&
            character <= static_cast<unsigned char>('Z')) ||
           (character >= static_cast<unsigned char>('a') &&
            character <= static_cast<unsigned char>('z')) ||
           (character >= static_cast<unsigned char>('0') &&
            character <= static_cast<unsigned char>('9'));
  }

  [[nodiscard]] static constexpr bool principal_character(
      unsigned char character) noexcept {
    return ascii_alnum(character) ||
           character == static_cast<unsigned char>('.') ||
           character == static_cast<unsigned char>('_') ||
           character == static_cast<unsigned char>(':') ||
           character == static_cast<unsigned char>('@') ||
           character == static_cast<unsigned char>('/') ||
           character == static_cast<unsigned char>('-');
  }

  explicit PrincipalId(std::string value) : value_(std::move(value)) {}

  std::string value_;
};

enum class AuthMethod { proxy_mtls, bearer, legacy_read_only };

class AuthenticatedConnection {
 public:
  static constexpr std::size_t max_credential_id_size = 64;

  AuthenticatedConnection(
      ClientId connection_id_value, PrincipalId principal_id_value,
      AuthMethod method_value, std::string credential_id_value,
      std::chrono::system_clock::time_point authenticated_at_value,
      std::chrono::system_clock::time_point reauthenticate_at_value,
      bool can_submit_orders_value, bool can_operate_value = false)
      : connection_id(connection_id_value),
        principal_id(std::move(principal_id_value)),
        method(method_value),
        credential_id(validate_credential_id(std::move(credential_id_value))),
        authenticated_at(authenticated_at_value),
        reauthenticate_at(reauthenticate_at_value),
        can_submit_orders(can_submit_orders_value),
        can_operate(can_operate_value) {
    if (reauthenticate_at < authenticated_at) {
      throw std::invalid_argument("reauthentication precedes authentication");
    }
  }

  AuthenticatedConnection(const AuthenticatedConnection&) = default;
  AuthenticatedConnection(AuthenticatedConnection&&) = default;
  AuthenticatedConnection& operator=(const AuthenticatedConnection&) = delete;
  AuthenticatedConnection& operator=(AuthenticatedConnection&&) = delete;

  const ClientId connection_id;
  const PrincipalId principal_id;
  const AuthMethod method;
  const std::string credential_id;
  const std::chrono::system_clock::time_point authenticated_at;
  const std::chrono::system_clock::time_point reauthenticate_at;
  const bool can_submit_orders;
  const bool can_operate;

 private:
  [[nodiscard]] static std::string validate_credential_id(std::string value) {
    if (value.empty() || value.size() > max_credential_id_size) {
      throw std::invalid_argument("invalid credential id");
    }
    for (const char raw_character : value) {
      const auto character = static_cast<unsigned char>(raw_character);
      if (character < 0x21U || character > 0x7eU) {
        throw std::invalid_argument("invalid credential id");
      }
    }
    return value;
  }
};

}  // namespace central
