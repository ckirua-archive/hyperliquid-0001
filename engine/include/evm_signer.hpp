#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <secp256k1.h>

#include "signed_action.hpp"

namespace hyperliquid {

enum class Secp256k1Network { mainnet, testnet };

// Signs Hyperliquid action payloads with an Ethereum secp256k1 private key.
// The key is accepted as exactly 32 bytes of hexadecimal, with an optional
// 0x/0X prefix. Invalid keys are rejected by the constructors with
// std::invalid_argument.
class Secp256k1ActionSigner final : public ActionSigner {
 public:
  using Network = Secp256k1Network;

  explicit Secp256k1ActionSigner(
      std::string_view private_key_hex,
      Secp256k1Network network = Secp256k1Network::mainnet);
  explicit Secp256k1ActionSigner(std::string_view private_key_hex,
                                 std::string_view source);

  Secp256k1ActionSigner(const Secp256k1ActionSigner&) = delete;
  Secp256k1ActionSigner& operator=(const Secp256k1ActionSigner&) = delete;
  Secp256k1ActionSigner(Secp256k1ActionSigner&& other) noexcept;
  Secp256k1ActionSigner& operator=(Secp256k1ActionSigner&& other) noexcept;
  ~Secp256k1ActionSigner() override;

  [[nodiscard]] Result sign(const SigningRequest& request) override;
  [[nodiscard]] std::string address() const;
  [[nodiscard]] Secp256k1Network network() const noexcept { return network_; }

 private:
  Secp256k1ActionSigner(std::array<unsigned char, 32> key,
                        Secp256k1Network network);
  void destroy() noexcept;

  std::array<unsigned char, 32> key_{};
  Secp256k1Network network_{Secp256k1Network::mainnet};
  secp256k1_context* context_{nullptr};
};

}  // namespace hyperliquid
