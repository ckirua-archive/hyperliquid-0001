#include "evm_signer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <secp256k1_recovery.h>

#include "action_hash.hpp"

namespace hyperliquid {
namespace {

using OrderedJson = nlohmann::ordered_json;
using Byte = std::uint8_t;

void secure_wipe(void* memory, std::size_t size) noexcept {
  volatile Byte* bytes = static_cast<volatile Byte*>(memory);
  while (size != 0U) {
    *bytes = 0U;
    ++bytes;
    --size;
  }
}

[[nodiscard]] int hex_digit(char value) noexcept {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

[[nodiscard]] std::array<unsigned char, 32> parse_private_key(
    std::string_view text) {
  if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2U);
  if (text.size() != 64U) {
    throw std::invalid_argument("private key must contain exactly 32 bytes of hexadecimal");
  }
  std::array<unsigned char, 32> key{};
  for (std::size_t index = 0; index < key.size(); ++index) {
    const int high = hex_digit(text[index * 2U]);
    const int low = hex_digit(text[index * 2U + 1U]);
    if (high < 0 || low < 0) {
      secure_wipe(key.data(), key.size());
      throw std::invalid_argument("private key contains non-hexadecimal characters");
    }
    key[index] = static_cast<unsigned char>((high << 4) | low);
  }
  return key;
}

[[nodiscard]] Secp256k1Network parse_source(std::string_view source) {
  if (source == "a" || source == "mainnet") return Secp256k1Network::mainnet;
  if (source == "b" || source == "testnet") return Secp256k1Network::testnet;
  throw std::invalid_argument("source must be mainnet, testnet, a, or b");
}

void append_digest(std::vector<Byte>& bytes, const HashDigest& digest) {
  bytes.insert(bytes.end(), digest.begin(), digest.end());
}

void append_u256(std::vector<Byte>& bytes, std::uint64_t value) {
  bytes.insert(bytes.end(), 24U, Byte{0});
  for (int shift = 56; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<Byte>((value >> shift) & 0xffU));
  }
}

[[nodiscard]] HashDigest hash_domain() {
  const HashDigest type_hash = keccak256(
      "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)");
  const HashDigest name_hash = keccak256("Exchange");
  const HashDigest version_hash = keccak256("1");
  std::vector<Byte> encoded;
  encoded.reserve(160U);
  append_digest(encoded, type_hash);
  append_digest(encoded, name_hash);
  append_digest(encoded, version_hash);
  append_u256(encoded, 1337U);
  encoded.insert(encoded.end(), 32U, Byte{0});
  return keccak256(std::span<const Byte>(encoded.data(), encoded.size()));
}

[[nodiscard]] HashDigest agent_digest(const HashDigest& connection_id,
                                      Secp256k1Network network) {
  const HashDigest type_hash =
      keccak256("Agent(string source,bytes32 connectionId)");
  const HashDigest source_hash =
      keccak256(network == Secp256k1Network::mainnet ? "a" : "b");
  std::vector<Byte> encoded;
  encoded.reserve(96U);
  append_digest(encoded, type_hash);
  append_digest(encoded, source_hash);
  append_digest(encoded, connection_id);
  return keccak256(std::span<const Byte>(encoded.data(), encoded.size()));
}

[[nodiscard]] HashDigest eip712_digest(const HashDigest& connection_id,
                                       Secp256k1Network network) {
  const HashDigest domain = hash_domain();
  const HashDigest agent = agent_digest(connection_id, network);
  std::array<Byte, 66> encoded{};
  encoded[0] = 0x19U;
  encoded[1] = 0x01U;
  std::copy(domain.begin(), domain.end(), encoded.begin() + 2);
  std::copy(agent.begin(), agent.end(), encoded.begin() + 34);
  return keccak256(std::span<const Byte>(encoded.data(), encoded.size()));
}

[[nodiscard]] std::string hex_bytes(const unsigned char* bytes,
                                    std::size_t size) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(size * 2U + 2U);
  result = "0x";
  bool nonzero_seen = false;
  for (std::size_t index = 0; index < size; ++index) {
    const unsigned char byte = bytes[index];
    const unsigned char high_nibble = byte >> 4U;
    const unsigned char low_nibble = byte & 0x0fU;
    if (!nonzero_seen) {
      if (high_nibble != 0U) {
        result.push_back(digits[high_nibble]);
        result.push_back(digits[low_nibble]);
        nonzero_seen = true;
      } else if (low_nibble != 0U) {
        result.push_back(digits[low_nibble]);
        nonzero_seen = true;
      }
    } else {
      result.push_back(digits[high_nibble]);
      result.push_back(digits[low_nibble]);
    }
  }
  if (!nonzero_seen) {
    result.push_back('0');
  }
  return result;
}

[[nodiscard]] std::string address_hex(const HashDigest& digest) {
  constexpr char digits[] = "0123456789abcdef";
  constexpr std::size_t address_size = 20U;
  std::string result;
  result.reserve(2U + address_size * 2U);
  result = "0x";
  for (std::size_t index = digest.size() - address_size; index < digest.size();
       ++index) {
    const unsigned char byte = digest[index];
    result.push_back(digits[byte >> 4U]);
    result.push_back(digits[byte & 0x0fU]);
  }
  return result;
}

[[nodiscard]] SignedActionError make_error(SignedActionErrorCode code,
                                            std::string message) {
  return SignedActionError{code, std::move(message)};
}

}  // namespace

Secp256k1ActionSigner::Secp256k1ActionSigner(std::string_view private_key_hex,
                                             Secp256k1Network network)
    : Secp256k1ActionSigner(parse_private_key(private_key_hex), network) {}

Secp256k1ActionSigner::Secp256k1ActionSigner(std::string_view private_key_hex,
                                             std::string_view source)
    : Secp256k1ActionSigner(private_key_hex, parse_source(source)) {}

Secp256k1ActionSigner::Secp256k1ActionSigner(std::array<unsigned char, 32> key,
                                             Secp256k1Network network)
    : key_(key), network_(network) {
  context_ = secp256k1_context_create(SECP256K1_CONTEXT_SIGN |
                                      SECP256K1_CONTEXT_VERIFY);
  if (context_ == nullptr) {
    secure_wipe(key_.data(), key_.size());
    secure_wipe(key.data(), key.size());
    throw std::runtime_error("unable to create secp256k1 signing context");
  }
  if (secp256k1_ec_seckey_verify(context_, key_.data()) != 1) {
    destroy();
    secure_wipe(key.data(), key.size());
    throw std::invalid_argument("private key is outside secp256k1 range");
  }
  secure_wipe(key.data(), key.size());
}

Secp256k1ActionSigner::Secp256k1ActionSigner(
    Secp256k1ActionSigner&& other) noexcept
    : key_(other.key_), network_(other.network_), context_(other.context_) {
  secure_wipe(other.key_.data(), other.key_.size());
  other.context_ = nullptr;
}

Secp256k1ActionSigner& Secp256k1ActionSigner::operator=(
    Secp256k1ActionSigner&& other) noexcept {
  if (this == &other) return *this;
  destroy();
  key_ = other.key_;
  network_ = other.network_;
  context_ = other.context_;
  secure_wipe(other.key_.data(), other.key_.size());
  other.context_ = nullptr;
  return *this;
}

Secp256k1ActionSigner::~Secp256k1ActionSigner() { destroy(); }

void Secp256k1ActionSigner::destroy() noexcept {
  if (context_ != nullptr) {
    secp256k1_context_destroy(context_);
    context_ = nullptr;
  }
  secure_wipe(key_.data(), key_.size());
}

std::string Secp256k1ActionSigner::address() const {
  if (context_ == nullptr) {
    throw std::runtime_error("secp256k1 signing context is unavailable");
  }

  secp256k1_pubkey public_key{};
  std::array<unsigned char, 65> serialized{};
  std::size_t serialized_size = serialized.size();
  if (secp256k1_ec_pubkey_create(context_, &public_key, key_.data()) != 1 ||
      secp256k1_ec_pubkey_serialize(context_, serialized.data(),
                                    &serialized_size, &public_key,
                                    SECP256K1_EC_UNCOMPRESSED) != 1 ||
      serialized_size != serialized.size() || serialized[0] != 0x04U) {
    throw std::runtime_error("unable to derive secp256k1 public address");
  }

  const HashDigest digest = keccak256(
      std::span<const Byte>(serialized.data() + 1U, serialized.size() - 1U));
  return address_hex(digest);
}

Secp256k1ActionSigner::Result Secp256k1ActionSigner::sign(
    const SigningRequest& request) {
  if (context_ == nullptr) {
    return std::unexpected(make_error(
        SignedActionErrorCode::signer_unavailable,
        "secp256k1 signing context is unavailable"));
  }

  OrderedJson action;
  try {
    action = OrderedJson::parse(request.action_json.begin(),
                                request.action_json.end());
  } catch (const nlohmann::json::parse_error&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json is malformed JSON"));
  } catch (const nlohmann::json::type_error&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json has an invalid JSON type"));
  } catch (const nlohmann::json::exception&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json could not be parsed"));
  } catch (...) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json could not be parsed"));
  }
  if (!action.is_object()) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json must be a complete JSON object"));
  }

  std::vector<Byte> packed;
  try {
    packed = OrderedJson::to_msgpack(action);
  } catch (const nlohmann::json::type_error&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json cannot be MessagePack encoded"));
  } catch (const nlohmann::json::exception&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json cannot be MessagePack encoded"));
  } catch (...) {
    return std::unexpected(make_error(
        SignedActionErrorCode::invalid_action_json,
        "action_json cannot be MessagePack encoded"));
  }

  try {
    const HashResult connection = l1_action_hash(
        std::span<const Byte>(packed.data(), packed.size()), request.nonce,
        request.vault_address, request.expires_after);
    if (!connection.has_value()) {
      return std::unexpected(make_error(
          SignedActionErrorCode::invalid_vault_address, connection.error().message));
    }
    const HashDigest digest = eip712_digest(*connection, network_);

    secp256k1_ecdsa_recoverable_signature signature{};
    if (secp256k1_ecdsa_sign_recoverable(context_, &signature, digest.data(),
                                        key_.data(), nullptr, nullptr) != 1) {
      return std::unexpected(make_error(
          SignedActionErrorCode::signing_failed,
          "secp256k1 failed to create a recoverable signature"));
    }
    unsigned char compact[64]{};
    int recovery_id = 0;
    secp256k1_ecdsa_recoverable_signature_serialize_compact(
        context_, compact, &recovery_id, &signature);
    if (recovery_id < 0 || recovery_id > 1) {
      secure_wipe(compact, sizeof(compact));
      return std::unexpected(make_error(
          SignedActionErrorCode::signing_failed,
          "secp256k1 returned an unsupported recovery identifier"));
    }

    std::string output = R"({"r":")";
    output += hex_bytes(compact, 32U);
    output += "\",\"s\":\"";
    output += hex_bytes(compact + 32U, 32U);
    output += "\",\"v\":";
    output += std::to_string(27 + recovery_id);
    output.push_back('}');
    secure_wipe(compact, sizeof(compact));
    return output;
  } catch (const nlohmann::json::exception&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::signing_failed,
        "secp256k1 signing failed"));
  } catch (const std::exception&) {
    return std::unexpected(make_error(
        SignedActionErrorCode::signing_failed,
        "secp256k1 signing failed"));
  } catch (...) {
    return std::unexpected(make_error(
        SignedActionErrorCode::signing_failed,
        "secp256k1 signing failed"));
  }
}

}  // namespace hyperliquid
