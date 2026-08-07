#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace hyperliquid {

// The 32-byte result of Ethereum's Keccak-256 (the pre-standardisation
// Keccak padding, not NIST SHA3 padding).
using HashDigest = std::array<std::uint8_t, 32>;

enum class ActionHashErrorCode {
  invalid_vault_address,
};

struct ActionHashError {
  ActionHashErrorCode code;
  std::string message;
};

[[nodiscard]] bool operator==(const ActionHashError& left,
                              const ActionHashError& right) noexcept;

using HashResult = std::expected<HashDigest, ActionHashError>;

// Hash the exact canonical MessagePack bytes supplied by the caller.  This
// function deliberately does not encode or otherwise interpret the action.
//
// The L1 preimage is, byte-for-byte:
//   msgpack(action)
//   || nonce as unsigned 64-bit big-endian
//   || 0x00 when vault_address is absent
//      or 0x01 || the 20 raw address bytes when it is present
//   || (0x00 || expires_after as unsigned 64-bit big-endian) when present.
//
// vault_address must be a 0x-prefixed, exactly 40-hex-digit Ethereum address.
// expires_after is an unsigned millisecond timestamp; its presence is encoded
// by the marker above, and it is not MessagePack encoded.
[[nodiscard]] HashResult l1_action_hash(
    std::span<const std::uint8_t> msgpack_bytes, std::uint64_t nonce,
    std::optional<std::string_view> vault_address = std::nullopt,
    std::optional<std::uint64_t> expires_after = std::nullopt) noexcept;

[[nodiscard]] HashResult l1_action_hash(
    std::span<const std::byte> msgpack_bytes, std::uint64_t nonce,
    std::optional<std::string_view> vault_address = std::nullopt,
    std::optional<std::uint64_t> expires_after = std::nullopt) noexcept;

[[nodiscard]] HashResult l1_action_hash(
    std::string_view msgpack_bytes, std::uint64_t nonce,
    std::optional<std::string_view> vault_address = std::nullopt,
    std::optional<std::uint64_t> expires_after = std::nullopt) noexcept;

// Dependency-free Ethereum Keccak-256 helpers.  They hash exactly the bytes
// passed in, including an empty span; no MessagePack or protocol suffix is
// added by these functions.
[[nodiscard]] HashDigest keccak256(
    std::span<const std::uint8_t> bytes) noexcept;
[[nodiscard]] HashDigest keccak256(std::span<const std::byte> bytes) noexcept;
[[nodiscard]] HashDigest keccak256(std::string_view bytes) noexcept;

[[nodiscard]] std::string digest_hex(const HashDigest& digest);
[[nodiscard]] std::string keccak256_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string keccak256_hex(std::span<const std::byte> bytes);
[[nodiscard]] std::string keccak256_hex(std::string_view bytes);

}  // namespace hyperliquid
