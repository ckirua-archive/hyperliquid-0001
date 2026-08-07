#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <optional>
#include <vector>
#include <string_view>

namespace hyperliquid::runtime {

enum class Network {
  mainnet,
  testnet,
};

enum class ClientAuthMode : std::uint8_t {
  proxy_mtls,
  bearer,
};

struct Endpoints {
  std::string info;
  std::string exchange;
  std::string websocket;
};

// Immutable production configuration. Secret material is never accepted here:
// signer_secret_ref is a pinned SecretRef URI resolved by SecretProvider after
// validation. agent_key remains only as a poison field for source compatibility
// with configuration inspectors and is rejected whenever non-empty.
struct Config {
  std::string user;
  std::string agent_address;
  Network network{Network::testnet};
  std::string signer_secret_ref;
  std::string agent_key;
  // Non-secret workload identity configuration for the local secret-manager
  // agent. No inline key, token, or arbitrary credential file is accepted.
  std::string secret_provider_endpoint{
      "unix:/run/central-engine/secret-provider.sock"};
  std::string workload_identity_audience{"central-engine"};
  std::chrono::milliseconds secret_provider_timeout{
      std::chrono::seconds{5}};
  std::string durable_database_path;
  std::string epoch_ledger_path;
  std::string risk_config_path;
  Endpoints endpoints;

  bool live_orders_enabled{false};
  bool mainnet_live_orders_confirmed{false};
  bool private_egress_enabled{false};
  // When true, engine may emit unsolicited order/fill push frames after
  // durable projection commit. Default off; scaffold only until DV push lands.
  bool push_order_events_enabled{false};

  std::string endpoint_host{"api.hyperliquid-testnet.xyz"};
  std::string endpoint_port{"443"};
  std::string endpoint_target{"/ws"};
  std::string tls_server_name{"api.hyperliquid-testnet.xyz"};
  std::string tls_ca_file;
  std::optional<std::string> https_proxy;

  std::string client_listen{"unix:/run/central-engine/client.sock"};
  ClientAuthMode client_auth_mode{ClientAuthMode::proxy_mtls};
  std::optional<std::uint32_t> trusted_proxy_uid;
  std::vector<std::string> allowed_origins;
  std::string client_credential_registry_path;
  std::uint16_t health_port{8081};

  std::size_t max_reconnect_attempts{3};
  std::chrono::milliseconds reconnect_initial_backoff{100};
  std::chrono::milliseconds reconnect_max_backoff{5000};
  double rate_limit{100.0};
  double rate_burst{20.0};
  // True when the corresponding HL_RATE_* env var was explicitly set. Policy
  // rate.limit/burst from HL_RISK_CONFIG_FILE fills unset fields only.
  bool rate_limit_from_env{false};
  bool rate_burst_from_env{false};
  std::size_t max_queue_depth{128};
  std::size_t max_request_bytes{64U * 1024U};
  std::size_t max_response_bytes{4096U};
  std::chrono::milliseconds request_timeout{std::chrono::seconds{30}};
  std::chrono::milliseconds handshake_timeout{std::chrono::seconds{5}};
  std::chrono::milliseconds idle_timeout{std::chrono::minutes{1}};
  std::chrono::milliseconds pong_timeout{std::chrono::seconds{10}};
  std::chrono::milliseconds max_session{std::chrono::hours{24}};

  std::size_t recovery_page_limit{64U};
  std::size_t recovery_maximum_pages{16U};
  std::uint32_t recovery_maximum_attempts{8U};
  std::chrono::milliseconds recovery_claim_duration{std::chrono::seconds{30}};
  std::size_t durability_retry_limit{8U};
  std::chrono::milliseconds drain_grace{std::chrono::seconds{25}};
};

enum class ConfigErrorCode {
  missing_user,
  missing_agent_address,
  missing_signer_secret,
  missing_durable_database,
  missing_epoch_ledger,
  missing_risk_config,
  forbidden_inline_secret,
  invalid_network,
  invalid_user,
  invalid_agent_address,
  invalid_secret_reference,
  invalid_durable_path,
  invalid_endpoint,
  invalid_tls_identity,
  invalid_proxy,
  invalid_client_identity,
  invalid_reconnect,
  invalid_rate_limit,
  invalid_queue,
  invalid_timeout,
  invalid_recovery,
  invalid_live_gate,
};

struct ConfigError {
  ConfigErrorCode code;
  std::string message;
};

using ConfigResult = std::expected<Config, ConfigError>;

// Diagnostics emitted by both functions contain setting names and fixed
// categories only. Environment values, account identities, paths, secret
// references, proxy URLs, and endpoint values are never interpolated.
[[nodiscard]] ConfigResult validate_config(const Config& config);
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
