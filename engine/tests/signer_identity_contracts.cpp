#include "evm_signer.hpp"

#include <cassert>
#include <cctype>
#include <string_view>

namespace {

using hyperliquid::Secp256k1ActionSigner;
using hyperliquid::Secp256k1Network;

constexpr std::string_view kPrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";

void assert_canonical_address(std::string_view address) {
  assert(address.size() == 42);
  assert(address[0] == '0');
  assert(address[1] == 'x');
  for (std::size_t index = 2; index < address.size(); ++index) {
    const unsigned char character =
        static_cast<unsigned char>(address[index]);
    assert(std::isdigit(character) != 0 ||
           (character >= 'a' && character <= 'f'));
    assert(std::isupper(character) == 0);
  }
}

void test_address_identity_contract() {
  Secp256k1ActionSigner first(kPrivateKey, Secp256k1Network::mainnet);
  Secp256k1ActionSigner second(kPrivateKey, Secp256k1Network::mainnet);

  const std::string first_address = first.address();
  const std::string second_address = second.address();

  assert_canonical_address(first_address);
  assert_canonical_address(second_address);
  assert(first_address == second_address);
  assert(first_address.find(kPrivateKey) == std::string_view::npos);
  assert(first_address.find(kPrivateKey.substr(2)) == std::string_view::npos);
}

}  // namespace

int main() {
  test_address_identity_contract();
}
