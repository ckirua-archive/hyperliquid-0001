#include "action_hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <vector>

namespace hyperliquid {
namespace {

constexpr std::size_t kRateBytes = 136U;
constexpr std::size_t kDigestBytes = 32U;

constexpr std::array<std::uint64_t, 24> kRoundConstants = {
    0x0000000000000001ULL, 0x0000000000008082ULL,
    0x800000000000808AULL, 0x8000000080008000ULL,
    0x000000000000808BULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008AULL, 0x0000000000000088ULL,
    0x0000000080008009ULL, 0x000000008000000AULL,
    0x000000008000808BULL, 0x800000000000008BULL,
    0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800AULL, 0x800000008000000AULL,
    0x8000000080008081ULL, 0x8000000000008080ULL,
    0x0000000080000001ULL, 0x8000000080008008ULL};

constexpr std::array<unsigned, 25> kRotationOffsets = {
    0U, 1U, 62U, 28U, 27U, 36U, 44U, 6U, 55U, 20U,
    3U, 10U, 43U, 25U, 39U, 41U, 45U, 15U, 21U, 8U,
    18U, 2U, 61U, 56U, 14U};

[[nodiscard]] constexpr std::uint64_t load_le(const std::uint8_t* bytes) noexcept {
  return static_cast<std::uint64_t>(bytes[0]) |
         (static_cast<std::uint64_t>(bytes[1]) << 8U) |
         (static_cast<std::uint64_t>(bytes[2]) << 16U) |
         (static_cast<std::uint64_t>(bytes[3]) << 24U) |
         (static_cast<std::uint64_t>(bytes[4]) << 32U) |
         (static_cast<std::uint64_t>(bytes[5]) << 40U) |
         (static_cast<std::uint64_t>(bytes[6]) << 48U) |
         (static_cast<std::uint64_t>(bytes[7]) << 56U);
}

void store_le(std::uint8_t* bytes, std::uint64_t value) noexcept {
  for (std::size_t index = 0; index < 8U; ++index) {
    bytes[index] = static_cast<std::uint8_t>(value >> (index * 8U));
  }
}

void keccak_f1600(std::array<std::uint64_t, 25>& state) noexcept {
  for (const std::uint64_t round_constant : kRoundConstants) {
    std::array<std::uint64_t, 5> column{};
    for (std::size_t x = 0; x < 5U; ++x) {
      column[x] = state[x] ^ state[x + 5U] ^ state[x + 10U] ^
                  state[x + 15U] ^ state[x + 20U];
    }
    for (std::size_t x = 0; x < 5U; ++x) {
      const std::uint64_t delta =
          column[(x + 4U) % 5U] ^ std::rotl(column[(x + 1U) % 5U], 1);
      for (std::size_t y = 0; y < 5U; ++y) {
        state[x + 5U * y] ^= delta;
      }
    }

    std::array<std::uint64_t, 25> rotated{};
    for (std::size_t x = 0; x < 5U; ++x) {
      for (std::size_t y = 0; y < 5U; ++y) {
        const std::size_t index = x + 5U * y;
        rotated[y + 5U * ((2U * x + 3U * y) % 5U)] =
            std::rotl(state[index], kRotationOffsets[index]);
      }
    }
    for (std::size_t x = 0; x < 5U; ++x) {
      for (std::size_t y = 0; y < 5U; ++y) {
        const std::size_t index = x + 5U * y;
        state[index] = rotated[index] ^
                       ((~rotated[(x + 1U) % 5U + 5U * y]) &
                        rotated[(x + 2U) % 5U + 5U * y]);
      }
    }
    state[0] ^= round_constant;
  }
}

[[nodiscard]] HashDigest keccak_impl(
    std::span<const std::uint8_t> bytes) noexcept {
  std::array<std::uint64_t, 25> state{};
  while (bytes.size() >= kRateBytes) {
    for (std::size_t index = 0; index < kRateBytes / 8U; ++index) {
      state[index] ^= load_le(bytes.data() + index * 8U);
    }
    keccak_f1600(state);
    bytes = bytes.subspan(kRateBytes);
  }

  std::array<std::uint8_t, kRateBytes> block{};
  std::copy(bytes.begin(), bytes.end(), block.begin());
  block[bytes.size()] ^= 0x01U;  // Keccak domain suffix (not SHA3's 0x06).
  block[kRateBytes - 1U] ^= 0x80U;
  for (std::size_t index = 0; index < kRateBytes / 8U; ++index) {
    state[index] ^= load_le(block.data() + index * 8U);
  }
  keccak_f1600(state);

  HashDigest digest{};
  for (std::size_t index = 0; index < kDigestBytes / 8U; ++index) {
    store_le(digest.data() + index * 8U, state[index]);
  }
  return digest;
}

[[nodiscard]] bool hex_digit(char value) noexcept {
  return (value >= '0' && value <= '9') ||
         (value >= 'a' && value <= 'f') ||
         (value >= 'A' && value <= 'F');
}

[[nodiscard]] std::uint8_t hex_value(char value) noexcept {
  if (value >= '0' && value <= '9') {
    return static_cast<std::uint8_t>(value - '0');
  }
  if (value >= 'a' && value <= 'f') {
    return static_cast<std::uint8_t>(value - 'a' + 10);
  }
  return static_cast<std::uint8_t>(value - 'A' + 10);
}

[[nodiscard]] ActionHashError invalid_vault() {
  return {ActionHashErrorCode::invalid_vault_address,
          "vault_address must be a 0x-prefixed 40-hex-character address"};
}

[[nodiscard]] bool decode_vault(std::string_view text,
                                std::array<std::uint8_t, 20>& output) noexcept {
  if (text.size() != 42U || text[0] != '0' || text[1] != 'x') {
    return false;
  }
  for (std::size_t index = 0; index < output.size(); ++index) {
    const char high = text[2U + index * 2U];
    const char low = text[3U + index * 2U];
    if (!hex_digit(high) || !hex_digit(low)) {
      return false;
    }
    output[index] = static_cast<std::uint8_t>((hex_value(high) << 4U) |
                                               hex_value(low));
  }
  return true;
}

void append_be64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
  for (unsigned shift = 56U;; shift -= 8U) {
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    if (shift == 0U) {
      break;
    }
  }
}

}  // namespace

bool operator==(const ActionHashError& left,
                const ActionHashError& right) noexcept {
  return left.code == right.code && left.message == right.message;
}

HashDigest keccak256(std::span<const std::uint8_t> bytes) noexcept {
  return keccak_impl(bytes);
}

HashDigest keccak256(std::span<const std::byte> bytes) noexcept {
  return keccak_impl(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

HashDigest keccak256(std::string_view bytes) noexcept {
  return keccak_impl(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

std::string digest_hex(const HashDigest& digest) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(digest.size() * 2U);
  for (const std::uint8_t value : digest) {
    result.push_back(digits[value >> 4U]);
    result.push_back(digits[value & 0x0fU]);
  }
  return result;
}

std::string keccak256_hex(std::span<const std::uint8_t> bytes) {
  return digest_hex(keccak256(bytes));
}

std::string keccak256_hex(std::span<const std::byte> bytes) {
  return digest_hex(keccak256(bytes));
}

std::string keccak256_hex(std::string_view bytes) {
  return digest_hex(keccak256(bytes));
}

HashResult l1_action_hash(std::span<const std::uint8_t> msgpack_bytes,
                          std::uint64_t nonce,
                          std::optional<std::string_view> vault_address,
                          std::optional<std::uint64_t> expires_after) noexcept {
  std::array<std::uint8_t, 20> vault{};
  if (vault_address.has_value() && !decode_vault(*vault_address, vault)) {
    return std::unexpected(invalid_vault());
  }

  std::vector<std::uint8_t> preimage;
  preimage.reserve(msgpack_bytes.size() + 8U + 1U +
                   (vault_address.has_value() ? vault.size() : 0U) +
                   (expires_after.has_value() ? 9U : 0U));
  preimage.insert(preimage.end(), msgpack_bytes.begin(), msgpack_bytes.end());
  append_be64(preimage, nonce);
  if (vault_address.has_value()) {
    preimage.push_back(0x01U);
    preimage.insert(preimage.end(), vault.begin(), vault.end());
  } else {
    preimage.push_back(0x00U);
  }
  if (expires_after.has_value()) {
    preimage.push_back(0x00U);
    append_be64(preimage, *expires_after);
  }
  return keccak256(std::span<const std::uint8_t>(preimage));
}

HashResult l1_action_hash(std::span<const std::byte> msgpack_bytes,
                          std::uint64_t nonce,
                          std::optional<std::string_view> vault_address,
                          std::optional<std::uint64_t> expires_after) noexcept {
  return l1_action_hash(
      std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(msgpack_bytes.data()),
          msgpack_bytes.size()),
      nonce, vault_address, expires_after);
}

HashResult l1_action_hash(std::string_view msgpack_bytes, std::uint64_t nonce,
                          std::optional<std::string_view> vault_address,
                          std::optional<std::uint64_t> expires_after) noexcept {
  return l1_action_hash(
      std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(msgpack_bytes.data()),
          msgpack_bytes.size()),
      nonce, vault_address, expires_after);
}

}  // namespace hyperliquid
