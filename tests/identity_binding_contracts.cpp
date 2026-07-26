#include "evm_signer.hpp"

#include <cassert>
#include <cctype>
#include <string>
#include <string_view>

namespace {

using hyperliquid::Secp256k1ActionSigner;
using hyperliquid::Secp256k1Network;

constexpr std::string_view kPrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr std::string_view kExpectedAddress =
    "0x14791697260e4c9a71f18484c9f997b308e59325";
// The configured address is intentionally represented in a different case and
// contains no private-key material.
constexpr std::string_view kConfiguredAddress =
    "0X14791697260E4C9A71F18484C9F997B308E59325";

[[nodiscard]] bool equal_case_insensitive(std::string_view left,
                                          std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t index = 0; index < left.size(); ++index) {
    const auto left_character =
        static_cast<unsigned char>(left[index]);
    const auto right_character =
        static_cast<unsigned char>(right[index]);
    if (std::tolower(left_character) != std::tolower(right_character)) {
      return false;
    }
  }
  return true;
}

void test_private_key_binds_to_canonical_agent_address() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);

  const std::string derived_address = signer.address();
  assert(derived_address == kExpectedAddress);
  assert(derived_address.size() == 42U);
  assert(derived_address[0] == '0');
  assert(derived_address[1] == 'x');
}

void test_configured_address_comparison_is_case_insensitive() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);

  const std::string derived_address = signer.address();
  assert(equal_case_insensitive(derived_address, kConfiguredAddress));
  assert(equal_case_insensitive(kConfiguredAddress, derived_address));
  assert(!equal_case_insensitive(derived_address,
                                 "0X14791697260E4C9A71F18484C9F997B308E59324"));
}

}  // namespace

int main() {
  test_private_key_binds_to_canonical_agent_address();
  test_configured_address_comparison_is_case_insensitive();
}
