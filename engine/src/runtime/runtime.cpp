#include "runtime.hpp"

#include "risk_config.hpp"
#include "secret_provider.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace hyperliquid::runtime {
namespace {

[[nodiscard]] bool has_text(const char* value) noexcept {
  if (value == nullptr || *value == '\0') return false;
  for (const unsigned char* cursor =
           reinterpret_cast<const unsigned char*>(value);
       *cursor != '\0'; ++cursor) {
    if (std::isspace(*cursor) != 0 || std::iscntrl(*cursor) != 0) return false;
  }
  return true;
}

[[nodiscard]] bool is_ethereum_address(std::string_view value) noexcept {
  if (value.size() == 42U && value[0] == '0' &&
      (value[1] == 'x' || value[1] == 'X')) {
    value.remove_prefix(2U);
  }
  if (value.size() != 40U) return false;
  return std::ranges::all_of(value, [](unsigned char character) {
    return std::isxdigit(character) != 0;
  });
}

[[nodiscard]] bool equals_case_insensitive(std::string_view value,
                                           std::string_view expected) noexcept {
  if (value.size() != expected.size()) return false;
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (std::tolower(static_cast<unsigned char>(value[index])) !=
        std::tolower(static_cast<unsigned char>(expected[index]))) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] ConfigError failure(ConfigErrorCode code,
                                  std::string_view message) {
  return {code, std::string{message}};
}

[[nodiscard]] bool parse_unsigned(std::string_view text,
                                  std::uint64_t& result) noexcept {
  if (text.empty() || text.front() == '+' || text.front() == '-') return false;
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), result);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] bool parse_real(std::string_view text, double& result) noexcept {
  if (text.empty()) return false;
  std::string copy{text};
  char* end = nullptr;
  errno = 0;
  result = std::strtod(copy.c_str(), &end);
  return errno == 0 && end == copy.c_str() + copy.size() &&
         std::isfinite(result);
}

[[nodiscard]] bool valid_host(std::string_view host) noexcept {
  if (host.empty() || host.size() > 253U || host.front() == '.' ||
      host.back() == '.') {
    return false;
  }
  return std::ranges::all_of(host, [](unsigned char character) {
    return std::isalnum(character) != 0 || character == '.' ||
           character == '-';
  });
}

[[nodiscard]] bool valid_port(std::string_view port) noexcept {
  std::uint64_t value{};
  return parse_unsigned(port, value) && value > 0U && value <= 65535U;
}

[[nodiscard]] bool valid_target(std::string_view target) noexcept {
  return !target.empty() && target.size() <= 2048U && target.front() == '/' &&
         target.find_first_of(" \t\r\n?#") == std::string_view::npos;
}

[[nodiscard]] bool valid_secure_url(std::string_view value,
                                    std::string_view scheme,
                                    std::string_view required_path) noexcept {
  if (!value.starts_with(scheme) || value.size() > 2048U ||
      value.find('@') != std::string_view::npos ||
      value.find_first_of(" \t\r\n?#") != std::string_view::npos) {
    return false;
  }
  value.remove_prefix(scheme.size());
  const auto slash = value.find('/');
  if (slash == std::string_view::npos || value.substr(slash) != required_path) {
    return false;
  }
  const auto authority = value.substr(0, slash);
  const auto colon = authority.rfind(':');
  if (colon == std::string_view::npos) return valid_host(authority);
  return valid_host(authority.substr(0, colon)) &&
         valid_port(authority.substr(colon + 1U));
}

[[nodiscard]] bool valid_proxy(std::string_view value) noexcept {
  constexpr std::string_view prefix{"https://"};
  if (!value.starts_with(prefix) || value.size() > 2048U ||
      value.find('@') != std::string_view::npos ||
      value.find_first_of(" \t\r\n?#") != std::string_view::npos) {
    return false;
  }
  value.remove_prefix(prefix.size());
  const auto slash = value.find('/');
  if (slash != std::string_view::npos && value.substr(slash) != "/") {
    return false;
  }
  const auto authority = value.substr(0, slash);
  const auto colon = authority.rfind(':');
  return colon == std::string_view::npos
             ? valid_host(authority)
             : valid_host(authority.substr(0, colon)) &&
                   valid_port(authority.substr(colon + 1U));
}

[[nodiscard]] bool absolute_secure_path(std::string_view value) {
  if (value.empty() || value.size() > 4096U ||
      value.find_first_of("\r\n\0", 0U, 3U) != std::string_view::npos) {
    return false;
  }
  const std::filesystem::path path{value};
  if (!path.is_absolute()) return false;
  for (const auto& component : path) {
    if (component == ".." || component == ".") return false;
  }
  return path.lexically_normal() == path;
}

[[nodiscard]] bool valid_origin(std::string_view origin) noexcept {
  constexpr std::string_view prefix{"https://"};
  if (!origin.starts_with(prefix) ||
      origin.find_first_of(" \t\r\n/?#@", prefix.size()) !=
          std::string_view::npos) {
    return false;
  }
  origin.remove_prefix(prefix.size());
  const auto colon = origin.rfind(':');
  return colon == std::string_view::npos
             ? valid_host(origin)
             : valid_host(origin.substr(0, colon)) &&
                   valid_port(origin.substr(colon + 1U));
}

template <typename Rep, typename Period>
[[nodiscard]] bool positive_bounded(
    std::chrono::duration<Rep, Period> value,
    std::chrono::milliseconds maximum) noexcept {
  const auto milliseconds =
      std::chrono::duration_cast<std::chrono::milliseconds>(value);
  return milliseconds > std::chrono::milliseconds::zero() &&
         milliseconds <= maximum;
}

[[nodiscard]] std::optional<ConfigError> read_unsigned_env(
    const char* name, ConfigErrorCode code, std::uint64_t& output) {
  const char* value = std::getenv(name);
  if (value == nullptr) return std::nullopt;
  if (!parse_unsigned(value, output)) {
    return failure(code, std::string{name} + " is invalid");
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<ConfigError> read_milliseconds_env(
    const char* name, ConfigErrorCode code,
    std::chrono::milliseconds& output) {
  std::uint64_t value{};
  if (auto error = read_unsigned_env(name, code, value)) return error;
  if (std::getenv(name) == nullptr) return std::nullopt;
  if (value > static_cast<std::uint64_t>(
                  std::chrono::milliseconds::max().count())) {
    return failure(code, std::string{name} + " is invalid");
  }
  output = std::chrono::milliseconds{static_cast<std::int64_t>(value)};
  return std::nullopt;
}

}  // namespace

bool parse_live_orders_enabled(std::string_view value) noexcept {
  return value == "1" || equals_case_insensitive(value, "true") ||
         equals_case_insensitive(value, "yes");
}

const char* network_name(Network network) noexcept {
  switch (network) {
    case Network::mainnet: return "mainnet";
    case Network::testnet: return "testnet";
  }
  return "unknown";
}

Endpoints endpoints_for(Network network) {
  switch (network) {
    case Network::mainnet:
      return {"https://api.hyperliquid.xyz/info",
              "https://api.hyperliquid.xyz/exchange",
              "wss://api.hyperliquid.xyz/ws"};
    case Network::testnet:
      return {"https://api.hyperliquid-testnet.xyz/info",
              "https://api.hyperliquid-testnet.xyz/exchange",
              "wss://api.hyperliquid-testnet.xyz/ws"};
  }
  return {};
}

ConfigResult validate_config(const Config& config) {
  if (!is_ethereum_address(config.user)) {
    return std::unexpected(
        failure(ConfigErrorCode::invalid_user, "HL_USER is invalid"));
  }
  if (!is_ethereum_address(config.agent_address)) {
    return std::unexpected(failure(ConfigErrorCode::invalid_agent_address,
                                   "HL_AGENT_ADDRESS is invalid"));
  }
  if (!config.agent_key.empty()) {
    return std::unexpected(failure(ConfigErrorCode::forbidden_inline_secret,
                                   "HL_AGENT_KEY is forbidden"));
  }
  if (!SecretRef::parse(config.signer_secret_ref)) {
    return std::unexpected(failure(ConfigErrorCode::invalid_secret_reference,
                                   "HL_SIGNER_SECRET_REF is invalid"));
  }
  if (!config.secret_provider_endpoint.starts_with("unix:/") ||
      !absolute_secure_path(
          std::string_view{config.secret_provider_endpoint}.substr(5U)) ||
      config.workload_identity_audience.empty() ||
      config.workload_identity_audience.size() > 256U ||
      !std::ranges::all_of(config.workload_identity_audience,
                           [](unsigned char value) {
                             return value >= 0x21U && value <= 0x7eU;
                           }) ||
      !positive_bounded(config.secret_provider_timeout,
                        std::chrono::seconds{30})) {
    return std::unexpected(failure(
        ConfigErrorCode::invalid_secret_reference,
        "secret provider workload identity policy is invalid"));
  }
  if (!absolute_secure_path(config.durable_database_path) ||
      !absolute_secure_path(config.epoch_ledger_path) ||
      !absolute_secure_path(config.risk_config_path) ||
      config.durable_database_path == config.epoch_ledger_path ||
      config.durable_database_path.ends_with(".writer.lock") ||
      config.epoch_ledger_path.ends_with(".writer.lock")) {
    return std::unexpected(failure(ConfigErrorCode::invalid_durable_path,
                                   "durable path policy is invalid"));
  }
  if (!valid_secure_url(config.endpoints.info, "https://", "/info") ||
      !valid_secure_url(config.endpoints.exchange, "https://", "/exchange") ||
      !valid_secure_url(config.endpoints.websocket, "wss://", "/ws") ||
      !valid_host(config.endpoint_host) || !valid_port(config.endpoint_port) ||
      !valid_target(config.endpoint_target)) {
    return std::unexpected(failure(ConfigErrorCode::invalid_endpoint,
                                   "network endpoint policy is invalid"));
  }
  if (!valid_host(config.tls_server_name) ||
      config.tls_server_name != config.endpoint_host ||
      (!config.tls_ca_file.empty() &&
       !absolute_secure_path(config.tls_ca_file))) {
    return std::unexpected(failure(ConfigErrorCode::invalid_tls_identity,
                                   "TLS identity policy is invalid"));
  }
  if (config.https_proxy && !valid_proxy(*config.https_proxy)) {
    return std::unexpected(failure(ConfigErrorCode::invalid_proxy,
                                   "HTTPS proxy policy is invalid"));
  }
  if (!config.client_listen.starts_with("unix:/") ||
      !absolute_secure_path(
          std::string_view{config.client_listen}.substr(5U)) ||
      (config.client_auth_mode == ClientAuthMode::proxy_mtls &&
       !config.trusted_proxy_uid.has_value()) ||
      (config.client_auth_mode == ClientAuthMode::bearer &&
       !absolute_secure_path(config.client_credential_registry_path)) ||
      std::ranges::any_of(config.allowed_origins,
                          [](const std::string& origin) {
                            return !valid_origin(origin);
                          })) {
    return std::unexpected(failure(ConfigErrorCode::invalid_client_identity,
                                   "client identity policy is invalid"));
  }

  constexpr auto one_hour = std::chrono::hours{1};
  if (config.max_reconnect_attempts == 0U ||
      config.max_reconnect_attempts > 1000U ||
      !positive_bounded(config.reconnect_initial_backoff, one_hour) ||
      !positive_bounded(config.reconnect_max_backoff, one_hour) ||
      config.reconnect_max_backoff < config.reconnect_initial_backoff) {
    return std::unexpected(failure(ConfigErrorCode::invalid_reconnect,
                                   "reconnect bounds are invalid"));
  }
  constexpr double maximum_rate = 1'000'000.0;
  if (!std::isfinite(config.rate_limit) || config.rate_limit <= 0.0 ||
      config.rate_limit > maximum_rate || !std::isfinite(config.rate_burst) ||
      config.rate_burst <= 0.0 || config.rate_burst > maximum_rate) {
    return std::unexpected(failure(ConfigErrorCode::invalid_rate_limit,
                                   "rate bounds are invalid"));
  }
  if (config.max_queue_depth == 0U ||
      config.max_queue_depth > 1'000'000U ||
      config.max_request_bytes == 0U ||
      config.max_request_bytes > 1024U * 1024U ||
      config.max_response_bytes == 0U ||
      config.max_response_bytes > 4096U) {
    return std::unexpected(failure(ConfigErrorCode::invalid_queue,
                                   "resource bounds are invalid"));
  }
  constexpr auto one_day = std::chrono::hours{24};
  if (!positive_bounded(config.request_timeout, one_day) ||
      !positive_bounded(config.handshake_timeout, one_day) ||
      !positive_bounded(config.idle_timeout, one_day) ||
      !positive_bounded(config.pong_timeout, one_day) ||
      !positive_bounded(config.max_session, one_day) ||
      !positive_bounded(config.drain_grace, one_day) ||
      config.pong_timeout >= config.idle_timeout) {
    return std::unexpected(failure(ConfigErrorCode::invalid_timeout,
                                   "runtime timing bounds are invalid"));
  }
  if (config.recovery_page_limit == 0U ||
      config.recovery_page_limit > 256U ||
      config.recovery_maximum_pages == 0U ||
      config.recovery_maximum_pages > 4096U ||
      config.recovery_maximum_attempts == 0U ||
      config.recovery_maximum_attempts > 1000U ||
      !positive_bounded(config.recovery_claim_duration, one_day) ||
      config.durability_retry_limit == 0U ||
      config.durability_retry_limit > 1000U) {
    return std::unexpected(failure(ConfigErrorCode::invalid_recovery,
                                   "recovery bounds are invalid"));
  }
  if (config.live_orders_enabled &&
      (!config.private_egress_enabled ||
       (config.network == Network::mainnet &&
        !config.mainnet_live_orders_confirmed))) {
    return std::unexpected(failure(ConfigErrorCode::invalid_live_gate,
                                   "live order gates are incomplete"));
  }
  return config;
}

ConfigResult load_config() {
  Config config;
  const auto required = [](const char* name, ConfigErrorCode code)
      -> std::expected<std::string, ConfigError> {
    const char* value = std::getenv(name);
    if (!has_text(value)) return std::unexpected(failure(code, std::string{name} + " is required"));
    return std::string{value};
  };

  auto user = required("HL_USER", ConfigErrorCode::missing_user);
  if (!user) return std::unexpected(user.error());
  config.user = std::move(*user);
  auto agent = required("HL_AGENT_ADDRESS",
                        ConfigErrorCode::missing_agent_address);
  if (!agent) return std::unexpected(agent.error());
  config.agent_address = std::move(*agent);
  auto secret = required("HL_SIGNER_SECRET_REF",
                         ConfigErrorCode::missing_signer_secret);
  if (!secret) return std::unexpected(secret.error());
  config.signer_secret_ref = std::move(*secret);
  auto database = required("HL_DURABLE_DB_PATH",
                           ConfigErrorCode::missing_durable_database);
  if (!database) return std::unexpected(database.error());
  config.durable_database_path = std::move(*database);
  auto ledger = required("HL_EPOCH_LEDGER_PATH",
                         ConfigErrorCode::missing_epoch_ledger);
  if (!ledger) return std::unexpected(ledger.error());
  config.epoch_ledger_path = std::move(*ledger);
  auto risk =
      required("HL_RISK_CONFIG_FILE", ConfigErrorCode::missing_risk_config);
  if (!risk) return std::unexpected(risk.error());
  config.risk_config_path = std::move(*risk);
  if (std::getenv("HL_AGENT_KEY") != nullptr) {
    return std::unexpected(failure(ConfigErrorCode::forbidden_inline_secret,
                                   "HL_AGENT_KEY is forbidden"));
  }

  if (const char* value = std::getenv("HL_NETWORK"); value != nullptr) {
    if (std::string_view{value} == "mainnet") {
      config.network = Network::mainnet;
    } else if (std::string_view{value} == "testnet") {
      config.network = Network::testnet;
    } else {
      return std::unexpected(failure(ConfigErrorCode::invalid_network,
                                     "HL_NETWORK is invalid"));
    }
  }
  config.endpoints = endpoints_for(config.network);
  config.endpoint_host = config.network == Network::mainnet
                             ? "api.hyperliquid.xyz"
                             : "api.hyperliquid-testnet.xyz";
  config.tls_server_name = config.endpoint_host;

  const auto copy_env = [](const char* name, std::string& destination) {
    if (const char* value = std::getenv(name); value != nullptr) {
      destination = value;
    }
  };
  copy_env("HL_INFO_URL", config.endpoints.info);
  copy_env("HL_EXCHANGE_URL", config.endpoints.exchange);
  copy_env("HL_WEBSOCKET_URL", config.endpoints.websocket);
  copy_env("HL_ENDPOINT_HOST", config.endpoint_host);
  copy_env("HL_ENDPOINT_PORT", config.endpoint_port);
  copy_env("HL_ENDPOINT_TARGET", config.endpoint_target);
  copy_env("HL_TLS_SERVER_NAME", config.tls_server_name);
  copy_env("HL_TLS_CA_FILE", config.tls_ca_file);
  copy_env("HL_CLIENT_LISTEN", config.client_listen);
  copy_env("HL_SECRET_PROVIDER_ENDPOINT", config.secret_provider_endpoint);
  copy_env("HL_WORKLOAD_IDENTITY_AUDIENCE",
           config.workload_identity_audience);
  copy_env("HL_CLIENT_CREDENTIAL_REGISTRY",
           config.client_credential_registry_path);
  if (const char* value = std::getenv("HL_HTTPS_PROXY"); value != nullptr) {
    config.https_proxy = value;
  }
  if (const char* value = std::getenv("HL_CLIENT_AUTH_MODE");
      value != nullptr) {
    if (std::string_view{value} == "proxy_mtls") {
      config.client_auth_mode = ClientAuthMode::proxy_mtls;
    } else if (std::string_view{value} == "bearer") {
      config.client_auth_mode = ClientAuthMode::bearer;
    } else {
      return std::unexpected(failure(ConfigErrorCode::invalid_client_identity,
                                     "HL_CLIENT_AUTH_MODE is invalid"));
    }
  }
  std::uint64_t unsigned_value{};
  if (auto error = read_unsigned_env("HL_TRUSTED_PROXY_UID",
                                     ConfigErrorCode::invalid_client_identity,
                                     unsigned_value)) {
    return std::unexpected(*error);
  } else if (std::getenv("HL_TRUSTED_PROXY_UID") != nullptr) {
    if (unsigned_value > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(failure(ConfigErrorCode::invalid_client_identity,
                                     "HL_TRUSTED_PROXY_UID is invalid"));
    }
    config.trusted_proxy_uid = static_cast<std::uint32_t>(unsigned_value);
  }
  if (auto error = read_unsigned_env("HL_HEALTH_PORT",
                                     ConfigErrorCode::invalid_endpoint,
                                     unsigned_value)) {
    return std::unexpected(*error);
  } else if (std::getenv("HL_HEALTH_PORT") != nullptr) {
    if (unsigned_value == 0U ||
        unsigned_value > std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(failure(ConfigErrorCode::invalid_endpoint,
                                     "HL_HEALTH_PORT is invalid"));
    }
    config.health_port = static_cast<std::uint16_t>(unsigned_value);
  }
  if (const char* value = std::getenv("HL_ALLOWED_ORIGINS");
      value != nullptr && *value != '\0') {
    std::string_view remaining{value};
    while (!remaining.empty()) {
      const auto comma = remaining.find(',');
      config.allowed_origins.emplace_back(remaining.substr(0, comma));
      if (comma == std::string_view::npos) break;
      remaining.remove_prefix(comma + 1U);
    }
  }

  config.live_orders_enabled =
      std::getenv("HL_ENABLE_LIVE_ORDERS") != nullptr &&
      parse_live_orders_enabled(std::getenv("HL_ENABLE_LIVE_ORDERS"));
  config.mainnet_live_orders_confirmed =
      std::getenv("HL_CONFIRM_MAINNET_LIVE_ORDERS") != nullptr &&
      parse_live_orders_enabled(std::getenv("HL_CONFIRM_MAINNET_LIVE_ORDERS"));
  config.private_egress_enabled =
      std::getenv("HL_PRIVATE_EGRESS_ENABLED") != nullptr &&
      parse_live_orders_enabled(std::getenv("HL_PRIVATE_EGRESS_ENABLED"));
  config.push_order_events_enabled =
      std::getenv("HL_PUSH_ORDER_EVENTS") != nullptr &&
      parse_live_orders_enabled(std::getenv("HL_PUSH_ORDER_EVENTS"));

  const auto assign_size = [&](const char* name, ConfigErrorCode code,
                               std::size_t& output) -> std::optional<ConfigError> {
    if (auto error = read_unsigned_env(name, code, unsigned_value)) return error;
    if (std::getenv(name) != nullptr) {
      if (unsigned_value > std::numeric_limits<std::size_t>::max())
        return failure(code, std::string{name} + " is invalid");
      output = static_cast<std::size_t>(unsigned_value);
    }
    return std::nullopt;
  };
  for (const auto [name, code, output] :
       {std::tuple{"HL_MAX_RECONNECT_ATTEMPTS", ConfigErrorCode::invalid_reconnect,
                   &config.max_reconnect_attempts},
        std::tuple{"HL_MAX_QUEUE_DEPTH", ConfigErrorCode::invalid_queue,
                   &config.max_queue_depth},
        std::tuple{"HL_MAX_REQUEST_BYTES", ConfigErrorCode::invalid_queue,
                   &config.max_request_bytes},
        std::tuple{"HL_MAX_RESPONSE_BYTES", ConfigErrorCode::invalid_queue,
                   &config.max_response_bytes},
        std::tuple{"HL_RECOVERY_PAGE_LIMIT", ConfigErrorCode::invalid_recovery,
                   &config.recovery_page_limit},
        std::tuple{"HL_RECOVERY_MAX_PAGES", ConfigErrorCode::invalid_recovery,
                   &config.recovery_maximum_pages},
        std::tuple{"HL_DURABILITY_RETRY_LIMIT", ConfigErrorCode::invalid_recovery,
                   &config.durability_retry_limit}}) {
    if (auto error = assign_size(name, code, *output))
      return std::unexpected(*error);
  }
  if (auto error = read_unsigned_env("HL_RECOVERY_MAX_ATTEMPTS",
                                     ConfigErrorCode::invalid_recovery,
                                     unsigned_value)) {
    return std::unexpected(*error);
  } else if (std::getenv("HL_RECOVERY_MAX_ATTEMPTS") != nullptr) {
    if (unsigned_value > std::numeric_limits<std::uint32_t>::max())
      return std::unexpected(failure(ConfigErrorCode::invalid_recovery,
                                     "HL_RECOVERY_MAX_ATTEMPTS is invalid"));
    config.recovery_maximum_attempts =
        static_cast<std::uint32_t>(unsigned_value);
  }

  for (const auto [name, code, output] :
       {std::tuple{"HL_RECONNECT_INITIAL_BACKOFF_MS", ConfigErrorCode::invalid_reconnect,
                   &config.reconnect_initial_backoff},
        std::tuple{"HL_RECONNECT_MAX_BACKOFF_MS", ConfigErrorCode::invalid_reconnect,
                   &config.reconnect_max_backoff},
        std::tuple{"HL_REQUEST_TIMEOUT_MS", ConfigErrorCode::invalid_timeout,
                   &config.request_timeout},
        std::tuple{"HL_HANDSHAKE_TIMEOUT_MS", ConfigErrorCode::invalid_timeout,
                   &config.handshake_timeout},
        std::tuple{"HL_IDLE_TIMEOUT_MS", ConfigErrorCode::invalid_timeout,
                   &config.idle_timeout},
        std::tuple{"HL_PONG_TIMEOUT_MS", ConfigErrorCode::invalid_timeout,
                   &config.pong_timeout},
        std::tuple{"HL_MAX_SESSION_MS", ConfigErrorCode::invalid_timeout,
                   &config.max_session},
        std::tuple{"HL_RECOVERY_CLAIM_MS", ConfigErrorCode::invalid_recovery,
                   &config.recovery_claim_duration},
        std::tuple{"HL_DRAIN_GRACE_MS", ConfigErrorCode::invalid_timeout,
                   &config.drain_grace},
        std::tuple{"HL_SECRET_PROVIDER_TIMEOUT_MS",
                   ConfigErrorCode::invalid_timeout,
                   &config.secret_provider_timeout}}) {
    if (auto error = read_milliseconds_env(name, code, *output))
      return std::unexpected(*error);
  }
  const auto read_rate = [&config](const char* name, double& output,
                                   bool& from_env)
      -> std::optional<ConfigError> {
    const char* value = std::getenv(name);
    if (value == nullptr) return std::nullopt;
    if (!parse_real(value, output))
      return failure(ConfigErrorCode::invalid_rate_limit,
                     std::string{name} + " is invalid");
    from_env = true;
    return std::nullopt;
  };
  if (auto error =
          read_rate("HL_RATE_LIMIT", config.rate_limit, config.rate_limit_from_env))
    return std::unexpected(*error);
  if (auto error =
          read_rate("HL_BURST", config.rate_burst, config.rate_burst_from_env))
    return std::unexpected(*error);

  if (!config.rate_limit_from_env || !config.rate_burst_from_env) {
    std::ifstream input{config.risk_config_path};
    if (!input) {
      return std::unexpected(failure(ConfigErrorCode::missing_risk_config,
                                     "HL_RISK_CONFIG_FILE is unreadable"));
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    auto peeked = risk::peek_admission_rate_limits(buffer.str());
    if (!peeked) {
      return std::unexpected(failure(ConfigErrorCode::invalid_rate_limit,
                                     "policy rate.limit/burst is invalid"));
    }
    if (peeked->has_value()) {
      if (!config.rate_limit_from_env) config.rate_limit = (*peeked)->limit;
      if (!config.rate_burst_from_env) config.rate_burst = (*peeked)->burst;
    }
  }

  return validate_config(config);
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
