#include "evm_signer.hpp"

#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace {

using hyperliquid::Secp256k1ActionSigner;
using hyperliquid::Secp256k1Network;
using hyperliquid::SignedActionErrorCode;
using hyperliquid::SigningRequest;

constexpr std::string_view kPrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
// This is the official Python SDK's deterministic dummy action:
// {"type":"dummy","num":float_to_int_for_hashing(1000)}.
constexpr std::string_view kDummyAction =
    R"({"type":"dummy","num":100000000000})";

struct ExpectedSignature {
  std::string_view r;
  std::string_view s;
  int v;
};

constexpr ExpectedSignature kMainnetSignature{
    "0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
    "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8",
    27};
constexpr ExpectedSignature kTestnetSignature{
    "0x542af61ef1f429707e3c76c5293c80d01f74ef853e34b76efffcb57e574f9510",
    "0x17b8b32f086e8cdede991f1e2c529f5dd5297cbe8128500e00cbaf766204a613",
    28};

void assert_hex_word(const nlohmann::json& value,
                     std::string_view expected) {
  assert(value.is_string());
  const std::string actual = value.get<std::string>();
  assert(actual == expected);
  assert(actual.size() == expected.size());
  assert(actual[0] == '0' && actual[1] == 'x');
  for (std::size_t i = 2; i < actual.size(); ++i) {
    assert(std::isxdigit(static_cast<unsigned char>(actual[i])) != 0);
  }
}

void assert_signature_shape_and_vector(std::string_view signature_json,
                                       const ExpectedSignature& expected) {
  const nlohmann::json signature =
      nlohmann::json::parse(std::string(signature_json));
  assert(signature.is_object());
  assert(signature.size() == 3);
  assert(signature.contains("r"));
  assert(signature.contains("s"));
  assert(signature.contains("v"));
  assert_hex_word(signature.at("r"), expected.r);
  assert_hex_word(signature.at("s"), expected.s);
  assert(signature.at("v").is_number_integer());
  assert(signature.at("v").get<int>() == expected.v);
  assert(expected.v == 27 || expected.v == 28);
}

void test_official_mainnet_vector() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);
  const SigningRequest request{kDummyAction, 0, std::nullopt, std::nullopt};
  const auto result = signer.sign(request);
  assert(result.has_value());
  assert_signature_shape_and_vector(*result, kMainnetSignature);
}

void test_official_testnet_vector() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::testnet);
  const SigningRequest request{kDummyAction, 0, std::nullopt, std::nullopt};
  const auto result = signer.sign(request);
  assert(result.has_value());
  assert_signature_shape_and_vector(*result, kTestnetSignature);
}

void test_invalid_private_keys_are_rejected() {
  constexpr std::array<std::string_view, 7> invalid_keys{
      "", "0x", "0x01",
      "0x0000000000000000000000000000000000000000000000000000000000000000",
      "0x012345678901234567890123456789012345678901234567890123456789012",
      "0x01234567890123456789012345678901234567890123456789012345678901234",
      "0x01234567890123456789012345678901234567890123456789012345678901g3"};
  for (const std::string_view key : invalid_keys) {
    bool rejected = false;
    try {
      Secp256k1ActionSigner signer(key, Secp256k1Network::mainnet);
      (void)signer;
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    assert(rejected);
  }
}

void test_invalid_actions_are_rejected() {
  Secp256k1ActionSigner signer(kPrivateKey, Secp256k1Network::mainnet);
  constexpr std::array<std::string_view, 4> invalid_actions{
      "", "not-json", R"({"type":"dummy",})", "[]"};
  for (const std::string_view action : invalid_actions) {
    const SigningRequest request{action, 0, std::nullopt, std::nullopt};
    const auto result = signer.sign(request);
    assert(!result.has_value());
    assert(result.error().code == SignedActionErrorCode::invalid_action_json);
  }
}

}  // namespace

int main() {
  test_official_mainnet_vector();
  test_official_testnet_vector();
  test_invalid_private_keys_are_rejected();
  test_invalid_actions_are_rejected();
}
