#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace hyperliquid::runtime {

// The network determines the default Hyperliquid API endpoints.  Testnet is
// deliberately the default used by load_config when HL_NETWORK is absent.
enum class Network {
  mainnet,
  testnet,
};

struct Endpoints {
  std::string info;
  std::string exchange;
  std::string websocket;
};

// Runtime credentials and transport destinations.  agent_key is intentionally
// only carried as data; this module never writes it to logs or error messages.
// Live order submission is opt-in and remains disabled unless HL_ENABLE_LIVE_ORDERS
// is exactly 1, true, or yes (case-insensitive).  Mainnet additionally requires
// the explicit HL_CONFIRM_MAINNET_LIVE_ORDERS opt-in.
struct Config {
  std::string user;
  std::string agent_address;
  Network network{Network::testnet};
  std::string agent_key;
  Endpoints endpoints;
  bool live_orders_enabled{false};
};

enum class ConfigErrorCode {
  missing_user,
  missing_agent_address,
  missing_agent_key,
  invalid_network,
  invalid_user,
  invalid_agent_address,
};

struct ConfigError {
  ConfigErrorCode code;
  std::string message;
};

using ConfigResult = std::expected<Config, ConfigError>;

// Read HL_USER, HL_AGENT_ADDRESS, HL_NETWORK, HL_AGENT_KEY,
// HL_ENABLE_LIVE_ORDERS, and HL_CONFIRM_MAINNET_LIVE_ORDERS from the process
// environment. HL_NETWORK defaults to testnet; all credentials are required
// and user/address must be Ethereum addresses with an optional 0x/0X prefix
// and exactly 40 hex digits. Error messages contain names and fixed
// diagnostics, never the values read from the environment. Parse the opt-in
// live-order settings without exposing any environment value.
[[nodiscard]] bool parse_live_orders_enabled(
    std::string_view value) noexcept;
[[nodiscard]] ConfigResult load_config();

[[nodiscard]] const char* network_name(Network network) noexcept;
[[nodiscard]] Endpoints endpoints_for(Network network);

// Allocates exchange nonces that are at least the current Unix timestamp in
// milliseconds and strictly increase for every successful allocation. The
// atomic compare/exchange makes this safe for concurrent transport callers.
class NonceAllocator {
 public:
  explicit NonceAllocator(std::uint64_t initial = 0) noexcept;

  NonceAllocator(const NonceAllocator&) = delete;
  NonceAllocator& operator=(const NonceAllocator&) = delete;

  [[nodiscard]] std::uint64_t next();

 private:
  std::atomic<std::uint64_t> last_;
};

[[nodiscard]] std::uint64_t unix_time_milliseconds() noexcept;

}  // namespace hyperliquid::runtime
