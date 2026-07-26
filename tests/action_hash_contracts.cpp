#include "action_hash.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace {

using hyperliquid::digest_hex;
using hyperliquid::ActionHashErrorCode;
using hyperliquid::HashDigest;
using hyperliquid::keccak256;
using hyperliquid::l1_action_hash;

void test_keccak_empty_input_vector() {
  const std::array<std::uint8_t, 0> empty{};
  const HashDigest digest = keccak256(std::span<const std::uint8_t>(empty));

  // Ethereum Keccak-256, not FIPS 202 SHA3-256.
  assert(digest_hex(digest) ==
         "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
}

void test_dummy_action_exact_msgpack_vector() {
  // MessagePack's canonical encoding for an empty action map is exactly 0x80.
  constexpr std::array<std::uint8_t, 1> dummy_action{0x80};
  constexpr std::uint64_t nonce = 0x0102030405060708ULL;

  const auto result = l1_action_hash(std::span<const std::uint8_t>(dummy_action),
                                     nonce);
  assert(result.has_value());
  assert(digest_hex(*result) ==
         "8d358b931ddab430d66a22aa3a5f2859c3b79b542bf521e0fefba71ec65d6f69");

  // The raw-byte string_view overload must hash the same exact MessagePack bytes.
  const auto string_result = l1_action_hash(std::string_view("\x80", 1), nonce);
  assert(string_result.has_value());
  assert(*string_result == *result);
}

void test_nonce_vault_and_expiry_suffixes_differ() {
  constexpr std::array<std::uint8_t, 1> action{0x80};
  constexpr std::uint64_t nonce = 0x0102030405060708ULL;
  constexpr std::string_view vault =
      "0x1111111111111111111111111111111111111111";

  const auto base = l1_action_hash(std::span<const std::uint8_t>(action), nonce);
  const auto changed_nonce =
      l1_action_hash(std::span<const std::uint8_t>(action), nonce + 1U);
  const auto with_vault = l1_action_hash(
      std::span<const std::uint8_t>(action), nonce,
      std::optional<std::string_view>{vault});
  const auto with_expiry = l1_action_hash(
      std::span<const std::uint8_t>(action), nonce, std::nullopt,
      std::optional<std::uint64_t>{0x1112131415161718ULL});
  const auto with_vault_and_expiry = l1_action_hash(
      std::span<const std::uint8_t>(action), nonce,
      std::optional<std::string_view>{vault},
      std::optional<std::uint64_t>{0x1112131415161718ULL});

  assert(base.has_value());
  assert(changed_nonce.has_value());
  assert(with_vault.has_value());
  assert(with_expiry.has_value());
  assert(with_vault_and_expiry.has_value());
  assert(digest_hex(*base) ==
         "8d358b931ddab430d66a22aa3a5f2859c3b79b542bf521e0fefba71ec65d6f69");
  assert(digest_hex(*changed_nonce) ==
         "b4d74d442f85bfa76cb29b6a18c9c8965b420ec6ddb4e5cc645d155b8b8412b1");
  assert(digest_hex(*with_vault) ==
         "43595796dd18611905c4424df29571447bd3290a21827f0a251cc19b834310ce");
  assert(digest_hex(*with_expiry) ==
         "d33ebab5451fc28c8bd9eb2e32e5c68e5d03b6c91e385dc363bb86020073c990");
  assert(digest_hex(*with_vault_and_expiry) ==
         "d04cde9a1b4c11da1ca4841086d9f9431c560508be1b94ec087684b39e4ede1f");
  assert(*base != *changed_nonce);
  assert(*base != *with_vault);
  assert(*base != *with_expiry);
  assert(*with_vault != *with_vault_and_expiry);
  assert(*with_expiry != *with_vault_and_expiry);
}

void test_invalid_vault_rejected() {
  constexpr std::array<std::uint8_t, 1> action{0x80};
  constexpr std::array<std::string_view, 6> invalid_vaults{
      "", "0x", "0X1111111111111111111111111111111111111111", "0x1234",
      "0x111111111111111111111111111111111111111",  // 19 bytes
      "0x111111111111111111111111111111111111111g"};

  for (const std::string_view vault : invalid_vaults) {
    const auto result = l1_action_hash(
        std::span<const std::uint8_t>(action), 7U,
        std::optional<std::string_view>{vault});
    assert(!result.has_value());
    assert(result.error().code == ActionHashErrorCode::invalid_vault_address);
  }
}

}  // namespace

int main() {
  test_keccak_empty_input_vector();
  test_dummy_action_exact_msgpack_vector();
  test_nonce_vault_and_expiry_suffixes_differ();
  test_invalid_vault_rejected();
}
