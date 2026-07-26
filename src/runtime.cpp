#include "runtime.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <cmath>
#include <optional>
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


[[nodiscard]] bool parse_unsigned(std::string_view text,
                                  std::uint64_t& result) noexcept {
  if (text.empty()) {
    return false;
  }
  const char* first = text.data();
  const char* last = first + text.size();
  auto parsed = std::from_chars(first, last, result);
  return parsed.ec == std::errc{} && parsed.ptr == last;
}

[[nodiscard]] bool parse_real(std::string_view text, double& result) noexcept {
  if (text.empty()) {
    return false;
  }
  std::string copy(text);
  char* end = nullptr;
  errno = 0;
  result = std::strtod(copy.c_str(), &end);
  return errno == 0 && end == copy.c_str() + copy.size() &&
         std::isfinite(result);
}

[[nodiscard]] bool valid_host(std::string_view host) noexcept {
  if (host.empty() || host.size() > 253U) {
    return false;
  }
  for (const unsigned char character : host) {
    if (std::isspace(character) != 0 || std::iscntrl(character) != 0 ||
        character == '/' || character == '?' || character == '#') {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool valid_port(std::string_view port) noexcept {
  std::uint64_t value = 0;
  return parse_unsigned(port, value) && value >= 1U && value <= 65535U;
}

[[nodiscard]] bool valid_target(std::string_view target) noexcept {
  if (target.empty() || target.size() > 2048U || target.front() != '/') {
    return false;
  }
  for (const unsigned char character : target) {
    if (std::iscntrl(character) != 0 || std::isspace(character) != 0) {
      return false;
    }
  }
  return true;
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

ConfigResult validate_config(const Config& config) {
  if (!valid_host(config.endpoint_host) || !valid_port(config.endpoint_port) ||
      !valid_target(config.endpoint_target)) {
    return std::unexpected(error(
        ConfigErrorCode::invalid_endpoint,
        "endpoint_host, endpoint_port, and endpoint_target are invalid"));
  }

  constexpr std::size_t kMaxReconnectAttempts = 1000U;
  constexpr auto kMaxBackoff = std::chrono::hours{1};
  if (config.max_reconnect_attempts == 0U ||
      config.max_reconnect_attempts > kMaxReconnectAttempts ||
      config.reconnect_initial_backoff <= std::chrono::milliseconds::zero() ||
      config.reconnect_max_backoff <= std::chrono::milliseconds::zero() ||
      config.reconnect_initial_backoff > kMaxBackoff ||
      config.reconnect_max_backoff > kMaxBackoff ||
      config.reconnect_max_backoff < config.reconnect_initial_backoff) {
    return std::unexpected(error(
        ConfigErrorCode::invalid_reconnect,
        "reconnect attempts and backoff bounds are invalid"));
  }

  constexpr double kMaxRate = 1'000'000.0;
  if (!std::isfinite(config.rate_limit) || config.rate_limit <= 0.0 ||
      config.rate_limit > kMaxRate || !std::isfinite(config.rate_burst) ||
      config.rate_burst <= 0.0 || config.rate_burst > kMaxRate) {
    return std::unexpected(error(
        ConfigErrorCode::invalid_rate_limit,
        "rate_limit and burst bounds are invalid"));
  }

  constexpr std::size_t kMaxQueueDepth = 1'000'000U;
  if (config.max_queue_depth == 0U ||
      config.max_queue_depth > kMaxQueueDepth) {
    return std::unexpected(
        error(ConfigErrorCode::invalid_queue, "max_queue_depth is invalid"));
  }

  constexpr auto kMaxTimeout = std::chrono::hours{24};
  if (config.request_timeout <= std::chrono::milliseconds::zero() ||
      config.request_timeout > kMaxTimeout) {
    return std::unexpected(
        error(ConfigErrorCode::invalid_timeout, "request_timeout is invalid"));
  }
  return config;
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
  if (network == Network::mainnet) {
    config.endpoint_host = "api.hyperliquid.xyz";
  }

  if (const char* value = std::getenv("HL_ENDPOINT_HOST"); value != nullptr) {
    config.endpoint_host = value;
  }
  if (const char* value = std::getenv("HL_ENDPOINT_PORT"); value != nullptr) {
    config.endpoint_port = value;
  }
  if (const char* value = std::getenv("HL_ENDPOINT_TARGET"); value != nullptr) {
    config.endpoint_target = value;
  }

  auto read_unsigned = [](const char* name, ConfigErrorCode code,
                          std::uint64_t& output) -> std::optional<ConfigError> {
    const char* value = std::getenv(name);
    if (value == nullptr) {
      return std::nullopt;
    }
    if (!parse_unsigned(value, output)) {
      return error(code, std::string(name) + " must be an unsigned integer");
    }
    return std::nullopt;
  };
  std::uint64_t unsigned_value = 0;
  if (const auto failure = read_unsigned(
          "HL_MAX_RECONNECT_ATTEMPTS", ConfigErrorCode::invalid_reconnect,
          unsigned_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_MAX_RECONNECT_ATTEMPTS") != nullptr) {
    config.max_reconnect_attempts =
        static_cast<std::size_t>(unsigned_value);
  }
  if (const auto failure = read_unsigned(
          "HL_RECONNECT_INITIAL_BACKOFF_MS", ConfigErrorCode::invalid_reconnect,
          unsigned_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_RECONNECT_INITIAL_BACKOFF_MS") != nullptr) {
    if (unsigned_value >
        static_cast<std::uint64_t>(
            std::chrono::milliseconds::max().count())) {
      return std::unexpected(error(ConfigErrorCode::invalid_reconnect,
                                   "HL_RECONNECT_INITIAL_BACKOFF_MS is invalid"));
    }
    config.reconnect_initial_backoff =
        std::chrono::milliseconds{static_cast<std::int64_t>(unsigned_value)};
  }
  if (const auto failure = read_unsigned(
          "HL_RECONNECT_MAX_BACKOFF_MS", ConfigErrorCode::invalid_reconnect,
          unsigned_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_RECONNECT_MAX_BACKOFF_MS") != nullptr) {
    if (unsigned_value >
        static_cast<std::uint64_t>(
            std::chrono::milliseconds::max().count())) {
      return std::unexpected(error(ConfigErrorCode::invalid_reconnect,
                                   "HL_RECONNECT_MAX_BACKOFF_MS is invalid"));
    }
    config.reconnect_max_backoff =
        std::chrono::milliseconds{static_cast<std::int64_t>(unsigned_value)};
  }

  auto read_real = [](const char* name, ConfigErrorCode code,
                      double& output) -> std::optional<ConfigError> {
    const char* value = std::getenv(name);
    if (value == nullptr) {
      return std::nullopt;
    }
    if (!parse_real(value, output)) {
      return error(code, std::string(name) + " must be a finite number");
    }
    return std::nullopt;
  };
  double real_value = 0.0;
  if (const auto failure = read_real("HL_RATE_LIMIT",
                                     ConfigErrorCode::invalid_rate_limit,
                                     real_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_RATE_LIMIT") != nullptr) {
    config.rate_limit = real_value;
  }
  if (const auto failure = read_real("HL_BURST",
                                     ConfigErrorCode::invalid_rate_limit,
                                     real_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_BURST") != nullptr) {
    config.rate_burst = real_value;
  }

  if (const auto failure = read_unsigned(
          "HL_MAX_QUEUE_DEPTH", ConfigErrorCode::invalid_queue,
          unsigned_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_MAX_QUEUE_DEPTH") != nullptr) {
    config.max_queue_depth = static_cast<std::size_t>(unsigned_value);
  }
  if (const auto failure = read_unsigned(
          "HL_REQUEST_TIMEOUT_MS", ConfigErrorCode::invalid_timeout,
          unsigned_value);
      failure.has_value()) {
    return std::unexpected(*failure);
  } else if (std::getenv("HL_REQUEST_TIMEOUT_MS") != nullptr) {
    if (unsigned_value >
        static_cast<std::uint64_t>(
            std::chrono::milliseconds::max().count())) {
      return std::unexpected(error(ConfigErrorCode::invalid_timeout,
                                   "HL_REQUEST_TIMEOUT_MS is invalid"));
    }
    config.request_timeout =
        std::chrono::milliseconds{static_cast<std::int64_t>(unsigned_value)};
  }

  const ConfigResult validated = validate_config(config);
  if (!validated.has_value()) {
    return validated;
  }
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
