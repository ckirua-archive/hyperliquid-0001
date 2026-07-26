#include "runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace hyperliquid::runtime {
namespace {

[[nodiscard]] bool has_non_blank_text(const char* value) noexcept {
  if (value == nullptr || *value == '\0') {
    return false;
  }
  for (const unsigned char* current =
           reinterpret_cast<const unsigned char*>(value);
       *current != '\0'; ++current) {
    if (std::isspace(*current) == 0) {
      return true;
    }
  }
  return false;
}
[[nodiscard]] bool is_ethereum_address(std::string_view value) noexcept {
  if (value.size() == 42U && value[0] == '0' &&
      (value[1] == 'x' || value[1] == 'X')) {
    value.remove_prefix(2U);
  }
  if (value.size() != 40U) {
    return false;
  }
  for (const char character : value) {
    if (std::isxdigit(static_cast<unsigned char>(character)) == 0) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool live_orders_confirmation_from_environment() noexcept {
  const char* value = std::getenv("HL_CONFIRM_MAINNET_LIVE_ORDERS");
  return value != nullptr && parse_live_orders_enabled(value);
}

[[nodiscard]] ConfigError error(ConfigErrorCode code,
                                std::string_view message) {
  // Keep this constructor centralized so adding diagnostics cannot accidentally
  // interpolate a credential or address into an error string.
  return ConfigError{code, std::string(message)};
}

[[nodiscard]] bool equals_case_insensitive(std::string_view value,
                                           std::string_view expected) noexcept {
  if (value.size() != expected.size()) {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    const auto character = static_cast<unsigned char>(value[index]);
    const auto expected_character =
        static_cast<unsigned char>(expected[index]);
    if (std::tolower(character) != std::tolower(expected_character)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool live_orders_enabled_from_environment() noexcept {
  const char* value = std::getenv("HL_ENABLE_LIVE_ORDERS");
  return value != nullptr && parse_live_orders_enabled(value);
}
}  // namespace

bool parse_live_orders_enabled(std::string_view value) noexcept {
  return value == "1" || equals_case_insensitive(value, "true") ||
         equals_case_insensitive(value, "yes");
}

const char* network_name(Network network) noexcept {
  switch (network) {
    case Network::mainnet:
      return "mainnet";
    case Network::testnet:
      return "testnet";
  }
  return "unknown";
}

Endpoints endpoints_for(Network network) {
  switch (network) {
    case Network::mainnet:
      return Endpoints{
          "https://api.hyperliquid.xyz/info",
          "https://api.hyperliquid.xyz/exchange",
          "wss://api.hyperliquid.xyz/ws",
      };
    case Network::testnet:
      return Endpoints{
          "https://api.hyperliquid-testnet.xyz/info",
          "https://api.hyperliquid-testnet.xyz/exchange",
          "wss://api.hyperliquid-testnet.xyz/ws",
      };
  }
  // A Config can only contain a Network value returned by load_config, but a
  // defensive empty result keeps this helper total for a malformed enum cast.
  return Endpoints{};
}

ConfigResult load_config() {
  const char* user = std::getenv("HL_USER");
  if (!has_non_blank_text(user)) {
    return std::unexpected(
        error(ConfigErrorCode::missing_user, "HL_USER is required"));
  }
  if (!is_ethereum_address(user)) {
    return std::unexpected(error(
        ConfigErrorCode::invalid_user,
        "HL_USER must be a valid Ethereum address"));
  }

  const char* agent_address = std::getenv("HL_AGENT_ADDRESS");
  if (!has_non_blank_text(agent_address)) {
    return std::unexpected(error(ConfigErrorCode::missing_agent_address,
                                 "HL_AGENT_ADDRESS is required"));
  }
  if (!is_ethereum_address(agent_address)) {
    return std::unexpected(error(
        ConfigErrorCode::invalid_agent_address,
        "HL_AGENT_ADDRESS must be a valid Ethereum address"));
  }

  const char* agent_key = std::getenv("HL_AGENT_KEY");
  if (!has_non_blank_text(agent_key)) {
    return std::unexpected(
        error(ConfigErrorCode::missing_agent_key, "HL_AGENT_KEY is required"));
  }

  const char* network_value = std::getenv("HL_NETWORK");
  Network network = Network::testnet;
  if (network_value != nullptr && *network_value != '\0') {
    const std::string_view value(network_value);
    if (value == "mainnet") {
      network = Network::mainnet;
    } else if (value == "testnet") {
      network = Network::testnet;
    } else {
      return std::unexpected(error(ConfigErrorCode::invalid_network,
                                   "HL_NETWORK must be mainnet or testnet"));
    }
  }

  bool live_orders_enabled = live_orders_enabled_from_environment();
  if (network == Network::mainnet &&
      !live_orders_confirmation_from_environment()) {
    live_orders_enabled = false;
  }

  Config config;
  config.user = user;
  config.agent_address = agent_address;
  config.network = network;
  config.live_orders_enabled = live_orders_enabled;
  config.agent_key = agent_key;
  config.endpoints = endpoints_for(network);
  return config;
}

NonceAllocator::NonceAllocator(std::uint64_t initial) noexcept : last_(initial) {}

std::uint64_t NonceAllocator::next() {
  const std::uint64_t timestamp = unix_time_milliseconds();
  std::uint64_t observed = last_.load(std::memory_order_relaxed);
  for (;;) {
    if (observed == std::numeric_limits<std::uint64_t>::max()) {
      throw std::overflow_error("nonce allocator exhausted");
    }
    const std::uint64_t candidate = std::max(timestamp, observed + 1U);
    if (last_.compare_exchange_weak(observed, candidate,
                                    std::memory_order_relaxed,
                                    std::memory_order_relaxed)) {
      return candidate;
    }
  }
}

std::uint64_t unix_time_milliseconds() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto milliseconds =
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  if (milliseconds <= 0) {
    return 0;
  }
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  if (static_cast<std::uintmax_t>(milliseconds) >
      static_cast<std::uintmax_t>(max)) {
    return max;
  }
  return static_cast<std::uint64_t>(milliseconds);
}

}  // namespace hyperliquid::runtime
