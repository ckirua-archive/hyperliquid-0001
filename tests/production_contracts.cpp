#include "account_state.hpp"
#include "hyperliquid.hpp"
#include "hyperliquid_http.hpp"
#include "hyperliquid_ws.hpp"
#include "metrics.hpp"
#include "runtime.hpp"

#include <boost/asio/io_context.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

class Environment {
 public:
  explicit Environment(std::string_view name) : name_(name) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) {
      old_ = std::string(value);
    }
  }
  ~Environment() {
    if (old_.has_value()) {
      setenv(name_.c_str(), old_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void set(std::string_view value) { setenv(name_.c_str(), std::string(value).c_str(), 1); }
  void unset() { unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> old_;
};

void test_runtime_nonce_and_config() {
  using namespace hyperliquid::runtime;
  Environment user("HL_USER");
  Environment address("HL_AGENT_ADDRESS");
  Environment network("HL_NETWORK");
  Environment secret("HL_SIGNER_SECRET_REF");
  Environment database("HL_DURABLE_DB_PATH");
  Environment ledger("HL_EPOCH_LEDGER_PATH");
  Environment risk("HL_RISK_CONFIG_FILE");
  Environment proxy_uid("HL_TRUSTED_PROXY_UID");
  Environment inline_key("HL_AGENT_KEY");

  user.set("0x1111111111111111111111111111111111111111");
  address.set("0x2222222222222222222222222222222222222222");
  network.unset();
  secret.unset();
  database.set("/tmp/hyperliquid-production-contract/orders.sqlite");
  ledger.set("/tmp/hyperliquid-production-contract/epoch.ledger");
  risk.set("/tmp/hyperliquid-production-contract/risk.json");
  proxy_uid.set("1000");
  inline_key.unset();
  const ConfigResult missing_secret = load_config();
  assert(!missing_secret.has_value());
  assert(missing_secret.error().code ==
         ConfigErrorCode::missing_signer_secret);
  assert(missing_secret.error().message.find("HL_SIGNER_SECRET_REF") !=
         std::string::npos);
  assert(missing_secret.error().message.find("0x") == std::string::npos);

  secret.set("secret://workload-vault/trading/agent-key@contract-test");
  const ConfigResult config = load_config();
  assert(config.has_value());
  assert(config->network == Network::testnet);
  assert(config->agent_key.empty());
  assert(config->endpoints.info ==
         "https://api.hyperliquid-testnet.xyz/info");
  assert(config->endpoints.exchange ==
         "https://api.hyperliquid-testnet.xyz/exchange");
  assert(config->endpoints.websocket ==
         "wss://api.hyperliquid-testnet.xyz/ws");

  inline_key.set("forbidden-inline-secret");
  const ConfigResult inline_secret = load_config();
  assert(!inline_secret.has_value());
  assert(inline_secret.error().code ==
         ConfigErrorCode::forbidden_inline_secret);
  assert(inline_secret.error().message.find("forbidden-inline-secret") ==
         std::string::npos);
  inline_key.unset();

  network.set("bogus");
  const ConfigResult invalid_network = load_config();
  assert(!invalid_network.has_value());
  assert(invalid_network.error().code == ConfigErrorCode::invalid_network);
  assert(invalid_network.error().message.find("bogus") == std::string::npos);
  network.set("mainnet");
  const ConfigResult mainnet = load_config();
  assert(mainnet.has_value());
  assert(mainnet->network == Network::mainnet);
  assert(mainnet->endpoints.info == "https://api.hyperliquid.xyz/info");
  assert(mainnet->endpoints.exchange ==
         "https://api.hyperliquid.xyz/exchange");
  assert(mainnet->endpoints.websocket == "wss://api.hyperliquid.xyz/ws");
  NonceAllocator allocator(1'000'000'000'000ULL);
  const std::uint64_t before = unix_time_milliseconds();
  const std::uint64_t first = allocator.next();
  const std::uint64_t second = allocator.next();
  assert(first >= before);
  assert(second > first);

  assert(std::string(network_name(Network::mainnet)) == "mainnet");
  assert(std::string(network_name(Network::testnet)) == "testnet");
}

void test_http_and_websocket_envelopes() {
  using namespace hyperliquid;
  assert(mainnet_base_url == "https://api.hyperliquid.xyz");
  assert(testnet_base_url == "https://api.hyperliquid-testnet.xyz");

  HttpTransport transport(HttpConfig{Network::testnet, "http://invalid.example", std::chrono::seconds(1)});
  assert(transport.config().network == Network::testnet);
  assert(transport.config().base_url == "http://invalid.example");
  assert(transport.config().timeout == std::chrono::seconds(1));
  bool callback_called = false;
  HttpResult callback_result;
  transport.info("{}", [&](HttpResult result) {
    callback_called = true;
    callback_result = std::move(result);
  });
  assert(callback_called);
  assert(!callback_result.ok());
  assert(callback_result.error_code == HttpErrorCode::invalid_url);
  assert(callback_result.status == 0);

  callback_called = false;
  transport.exchange(R"({"signature":{}})", [&](HttpResult result) {
    callback_called = true;
    callback_result = std::move(result);
  });
  assert(callback_called);
  assert(callback_result.error_code == HttpErrorCode::invalid_url);

  const WebSocketEndpoint mainnet = websocket_endpoint(HyperliquidNetwork::mainnet);
  assert(mainnet.host == "api.hyperliquid.xyz");
  assert(mainnet.port == "443");
  assert(mainnet.target == "/ws");
  const WebSocketEndpoint testnet = websocket_endpoint(HyperliquidNetwork::testnet);
  assert(testnet.host == "api.hyperliquid-testnet.xyz");
  assert(testnet.target == "/ws");

  const std::string envelope = make_post_envelope(
      42, R"({"action":"cancel","cancels":[]})", "sig\"\\");
  assert(envelope ==
         R"({"method":"post","id":42,"request":{"type":"action","payload":{"action":"cancel","cancels":[]},"signature":"sig\"\\"}})");
}


void test_account_snapshot_and_bounded_callbacks() {
  using namespace hyperliquid;
  const std::string web_data = R"json({
    "clearinghouseState": {"marginSummary": {"accountValue": "123.45"}, "withdrawable": "100.25"},
    "spotState": {"balances": [{"coin": "USDC", "total": "50.5", "hold": "2.5"}]}
  })json";
  const AccountStateResult snapshot = AccountStateService::parse_web_data2(web_data);
  assert(snapshot.has_value());
  assert(snapshot->perp_account_value == 123.45L);
  assert(snapshot->perp_withdrawable == 100.25L);
  assert(snapshot->spot_usdc.total == 50.5L);
  assert(snapshot->spot_usdc.hold == 2.5L);
  assert(snapshot->spot_usdc.available == 48.0L);

  const AccountStateResult malformed = AccountStateService::parse_web_data2("{}");
  assert(!malformed.has_value());
  assert(malformed.error().code == AccountStateErrorCode::missing_field);

  bool info_called = false;
  AccountStateService service([&](std::string request) {
    info_called = true;
    assert(request == R"({"type":"webData2","user":"0xuser"})");
    throw std::runtime_error("injected failure");
    return std::string{};
  });
  const AccountStateResult failed = service.query("0xuser");
  assert(info_called);
  assert(!failed.has_value());
  assert(failed.error().code == AccountStateErrorCode::callback_failure);
  assert(failed.error().endpoint == "webData2");

  const AccountStateResult invalid_user = service.query("");
  assert(!invalid_user.has_value());
  assert(invalid_user.error().code == AccountStateErrorCode::invalid_user);
}

void test_metrics_snapshot() {
  central::Metrics metrics;
  metrics.record_ingress_message(3);
  metrics.record_auth_failure();
  metrics.record_rate_limit(2);
  metrics.record_upstream_request(std::chrono::nanoseconds(40));
  metrics.record_upstream_latency(std::chrono::nanoseconds(10));
  metrics.record_upstream_error(4);
  metrics.client_connected(2);
  metrics.client_disconnected();
  metrics.record_queue_overflow(5);

  const central::MetricsSnapshot snapshot = metrics.snapshot();
  assert(snapshot.ingress_messages == 3);
  assert(snapshot.auth_failures == 1);
  assert(snapshot.rate_limits == 2);
  assert(snapshot.upstream_requests == 1);
  assert(snapshot.upstream_errors == 4);
  assert(snapshot.active_clients == 1);
  assert(snapshot.queue_overflows == 5);
  assert(snapshot.upstream_latency.samples == 2);
  assert(snapshot.upstream_latency.total_nanoseconds == 50);
  assert(snapshot.upstream_latency.minimum_nanoseconds == 10);
  assert(snapshot.upstream_latency.maximum_nanoseconds == 40);
  assert(snapshot.upstream_latency.average_nanoseconds() == 25);

  const central::MetricsSnapshot drained = metrics.snapshot_and_reset();
  assert(drained.ingress_messages == snapshot.ingress_messages);
  assert(metrics.snapshot().ingress_messages == 0);
  assert(metrics.snapshot().upstream_latency.empty());
}


}  // namespace

int main() {
  test_runtime_nonce_and_config();
  test_http_and_websocket_envelopes();
  test_account_snapshot_and_bounded_callbacks();
  test_metrics_snapshot();
}
