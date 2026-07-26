#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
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

  // The upstream websocket destination. These fields are deliberately
  // separate from the full REST URLs in Endpoints so callers can validate the
  // host, service, and request target before constructing a transport.
  std::string endpoint_host{"api.hyperliquid-testnet.xyz"};
  std::string endpoint_port{"443"};
  std::string endpoint_target{"/ws"};

  std::size_t max_reconnect_attempts{3};
  std::chrono::milliseconds reconnect_initial_backoff{100};
  std::chrono::milliseconds reconnect_max_backoff{5000};
  double rate_limit{100.0};
  double rate_burst{20.0};
  std::size_t max_queue_depth{128};
  std::chrono::milliseconds request_timeout{std::chrono::seconds{30}};
};

enum class ConfigErrorCode {
  missing_user,
  missing_agent_address,
  missing_agent_key,
  invalid_network,
  invalid_user,
  invalid_agent_address,
  invalid_endpoint,
  invalid_reconnect,
  invalid_rate_limit,
  invalid_queue,
  invalid_timeout,
};

struct ConfigError {
  ConfigErrorCode code;
  std::string message;
};

using ConfigResult = std::expected<Config, ConfigError>;

// Validate transport and admission settings without reading the process
// environment. The returned diagnostics contain only setting names and fixed
// categories; values, including protected credentials, are never interpolated.
[[nodiscard]] ConfigResult validate_config(const Config& config);

// Read HL_USER, HL_AGENT_ADDRESS, HL_NETWORK, HL_AGENT_KEY,
// HL_ENABLE_LIVE_ORDERS, and HL_CONFIRM_MAINNET_LIVE_ORDERS from the process
// environment. HL_NETWORK defaults to testnet; all credentials are required
// and user/address must be Ethereum addresses with an optional 0x/0X prefix
// and exactly 40 hex digits. Optional transport settings use the
// HL_ENDPOINT_HOST, HL_ENDPOINT_PORT, HL_ENDPOINT_TARGET,
// HL_MAX_RECONNECT_ATTEMPTS, HL_RECONNECT_INITIAL_BACKOFF_MS,
// HL_RECONNECT_MAX_BACKOFF_MS, HL_RATE_LIMIT, HL_BURST,
// HL_MAX_QUEUE_DEPTH, and HL_REQUEST_TIMEOUT_MS names. Error messages contain
// names and fixed diagnostics, never values read from the environment.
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
