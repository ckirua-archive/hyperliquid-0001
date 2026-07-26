#include "evm_signer.hpp"
#include "runtime.hpp"
#include "signed_action.hpp"

#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using hyperliquid::Secp256k1ActionSigner;
using hyperliquid::Secp256k1Network;
using hyperliquid::SignedActionBuilder;
using hyperliquid::runtime::Config;
using hyperliquid::runtime::NonceAllocator;

constexpr std::string_view kPrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr std::string_view kDummyAction =
    R"({"type":"dummy","num":100000000000})";

void test_signed_dummy_action_http_envelope() {
  // Starting just below the uint64 limit makes the first nonce independent of
  // the wall clock used by NonceAllocator.
  constexpr std::uint64_t kExpectedNonce =
      std::numeric_limits<std::uint64_t>::max() - 1U;
  NonceAllocator allocator(kExpectedNonce - 1U);
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::testnet);
  SignedActionBuilder builder(allocator, signer);

  const auto result = builder.build(kDummyAction);
  assert(result.has_value());
  assert(result->action_json() == kDummyAction);
  assert(result->nonce() == kExpectedNonce);
  assert(!result->signature_json().empty());

  const std::string serialized = result->serialize_http();
  std::string expected;
  expected.reserve(64U + kDummyAction.size() + result->signature_json().size());
  expected += R"({"action":)";
  expected += kDummyAction;
  expected += R"(,"nonce":)";
  expected += std::to_string(kExpectedNonce);
  expected += R"(,"signature":)";
  expected += result->signature_json();
  expected.push_back('}');
  assert(serialized == expected);
}

void test_live_orders_default_disabled() {
  const Config config{};
  assert(!config.live_orders_enabled);
}

}  // namespace

int main() {
  test_signed_dummy_action_http_envelope();
  test_live_orders_default_disabled();
}
