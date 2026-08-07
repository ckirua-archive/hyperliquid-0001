#include "runtime.hpp"

#include <cassert>
#include <initializer_list>
#include <string_view>

namespace {

using hyperliquid::runtime::Config;
using hyperliquid::runtime::ConfigErrorCode;

Config valid_config() {
  Config config;
  config.user = "0123456789abcdef0123456789abcdef01234567";
  config.agent_address = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
  config.signer_secret_ref = "secret://vault/trading/signer@version-7";
  config.durable_database_path = "/var/lib/central-engine/orders.db";
  config.epoch_ledger_path = "/var/lib/central-engine-epoch/epoch.ledger";
  config.risk_config_path = "/etc/central-engine/risk.json";
  config.endpoints = hyperliquid::runtime::endpoints_for(config.network);
  config.trusted_proxy_uid = 991U;
  assert(hyperliquid::runtime::validate_config(config));
  return config;
}

void assert_redacted(const hyperliquid::runtime::ConfigResult& result,
                     ConfigErrorCode code,
                     std::initializer_list<std::string_view> values) {
  assert(!result);
  assert(result.error().code == code);
  for (const auto value : values)
    assert(result.error().message.find(value) == std::string::npos);
}

void test_secret_and_path_policy() {
  auto config = valid_config();
  config.agent_key = "raw-private-key-sentinel";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::forbidden_inline_secret,
                  {config.agent_key});

  config = valid_config();
  config.signer_secret_ref = "secret://vault/path@secret-version?x=1";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_secret_reference,
                  {config.signer_secret_ref, "secret-version"});

  config = valid_config();
  config.epoch_ledger_path = config.durable_database_path;
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_durable_path,
                  {config.durable_database_path});

  config = valid_config();
  config.epoch_ledger_path = "/var/lib/central-engine/../orders.db";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_durable_path,
                  {config.epoch_ledger_path});
}

void test_network_and_proxy_identity() {
  auto config = valid_config();
  config.endpoints.exchange = "http://private-key.example/exchange";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_endpoint,
                  {config.endpoints.exchange, "private-key"});

  config = valid_config();
  config.endpoints.info = "https://user:password@example.test/info";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_endpoint,
                  {config.endpoints.info, "password"});

  config = valid_config();
  config.tls_server_name = "bad host secret-sentinel";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_tls_identity,
                  {config.tls_server_name, "secret-sentinel"});

  config = valid_config();
  config.https_proxy = "https://user:proxy-secret@example.test:443";
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_proxy,
                  {*config.https_proxy, "proxy-secret"});
}

void test_identity_live_and_resource_bounds() {
  auto config = valid_config();
  config.trusted_proxy_uid.reset();
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_client_identity,
                  {config.client_listen});

  config = valid_config();
  config.live_orders_enabled = true;
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_live_gate,
                  {config.agent_address});

  config = valid_config();
  config.max_response_bytes = 4097U;
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_queue,
                  {config.signer_secret_ref});

  config = valid_config();
  config.recovery_page_limit = 257U;
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_recovery,
                  {config.durable_database_path});

  config = valid_config();
  config.pong_timeout = config.idle_timeout;
  assert_redacted(hyperliquid::runtime::validate_config(config),
                  ConfigErrorCode::invalid_timeout,
                  {config.signer_secret_ref});
}

void test_live_parser_rejects_whitespace() {
  using hyperliquid::runtime::parse_live_orders_enabled;
  assert(parse_live_orders_enabled("1"));
  assert(parse_live_orders_enabled("TRUE"));
  assert(parse_live_orders_enabled("YeS"));
  assert(!parse_live_orders_enabled(" yes"));
  assert(!parse_live_orders_enabled("yes\n"));
}

}  // namespace

int main() {
  test_secret_and_path_policy();
  test_network_and_proxy_identity();
  test_identity_live_and_resource_bounds();
  test_live_parser_rejects_whitespace();
}
