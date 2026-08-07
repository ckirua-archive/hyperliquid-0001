#include "runtime.hpp"
#include "runtime_wiring.hpp"

#include <cassert>
#include <chrono>
#include <expected>
#include <string>
#include <vector>

namespace {
using namespace hyperliquid;
using namespace hyperliquid::runtime_wiring;

runtime::Config valid_config() {
  runtime::Config config;
  config.user = "0123456789abcdef0123456789abcdef01234567";
  config.agent_address = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
  config.signer_secret_ref = "secret://vault/trading/signer@version-7";
  config.durable_database_path = "/var/lib/central-engine/orders.db";
  config.epoch_ledger_path = "/var/lib/central-engine-epoch/epoch.ledger";
  config.risk_config_path = "/etc/central-engine/risk.json";
  config.endpoints = runtime::endpoints_for(config.network);
  config.trusted_proxy_uid = 991U;
  assert(runtime::validate_config(config));
  return config;
}

AccountBinding binding() {
  Sha256Digest::Bytes bytes{};
  return {*NetworkId::parse("testnet"), Sha256Digest{bytes}};
}

CanonicalPrivateOrderOperations unused_private_operations() {
  return CanonicalPrivateOrderOperations{
      .account = binding(),
      .reserve = {},
      .evaluate_risk = {},
      .record_risk = {},
      .acquire_submission_authority = {},
      .sign = {},
      .record_pre_submit_failure = {},
      .arm_submission = {},
      .simulate = {},
      .commit_outcome = {},
      .apply_projection = {},
      .close_readiness = {},
      .retry_durability = {},
      .trace = {}};
}

void test_runtime_transport_bounds_are_retained() {
  auto config = valid_config();
  config.endpoint_host = "private.example.test";
  config.endpoint_port = "9443";
  config.max_queue_depth = 7U;
  config.max_reconnect_attempts = 9U;
  config.reconnect_initial_backoff = std::chrono::milliseconds{25};
  config.reconnect_max_backoff = std::chrono::milliseconds{250};
  config.request_timeout = std::chrono::milliseconds{750};

  const auto backpressure = make_backpressure_config(config);
  assert(backpressure.max_pending == 7U);
  const auto http = make_http_config(config);
  assert(http.base_url == "https://api.hyperliquid-testnet.xyz");
  assert(http.timeout == config.request_timeout);
  const auto websocket = make_websocket_config(config);
  assert(websocket.endpoint.host == config.endpoint_host);
  assert(websocket.endpoint.port == config.endpoint_port);
  assert(websocket.max_pending_requests == config.max_queue_depth);
}

void test_startup_and_shutdown_order() {
  std::vector<std::string> trace;
  const auto ok = [&trace](std::string name) -> StartupStep {
    return [&trace, name = std::move(name)]
               -> std::expected<void, RuntimeStartError> {
      trace.push_back(name);
      return {};
    };
  };
  CanonicalRuntimeDependencies dependencies{
      .validate_secret_and_signer = ok("secret"),
      .validate_account_binding = ok("binding"),
      .open_store_install_epoch = ok("store_epoch"),
      .acquire_writer_lease = ok("lease"),
      .connect_required_feeds = ok("feeds"),
      .run_full_startup_recovery = ok("recovery"),
      .publish_readiness = ok("ready"),
      .open_private_admission = ok("admission"),
      .close_private_admission = [&] { trace.push_back("close_admission"); },
      .drain_and_classify = [&] { trace.push_back("classify"); return true; },
      .close_upstream = [&] { trace.push_back("close_upstream"); },
      .flush_durable_store = [&] { trace.push_back("flush"); return true; },
      .release_writer_lease = [&] { trace.push_back("release_lease"); return true; },
      .publish_stopped = [&] { trace.push_back("stopped"); },
      .private_orders = unused_private_operations(),
      .trace = {}};
  auto built = build_production_runtime(valid_config(), std::move(dependencies));
  assert(built && (*built)->start());
  assert((trace == std::vector<std::string>{"secret", "binding", "store_epoch",
      "lease", "feeds", "recovery", "ready", "admission"}));
  (*built)->begin_shutdown();
  assert((*built)->finish_shutdown());
  assert((*built)->shutdown_snapshot().clean());
  assert((trace == std::vector<std::string>{"secret", "binding", "store_epoch",
      "lease", "feeds", "recovery", "ready", "admission",
      "close_admission", "classify", "close_upstream", "flush",
      "release_lease", "stopped"}));
}

void test_missing_recovery_never_opens_admission() {
  std::size_t ready{};
  std::size_t admission{};
  const auto ok = [] { return std::expected<void, RuntimeStartError>{}; };
  CanonicalRuntimeDependencies dependencies{
      .validate_secret_and_signer = ok,
      .validate_account_binding = ok,
      .open_store_install_epoch = ok,
      .acquire_writer_lease = ok,
      .connect_required_feeds = ok,
      .run_full_startup_recovery = [] {
        return std::expected<void, RuntimeStartError>{
            std::unexpected(RuntimeStartError::recovery_incomplete)};
      },
      .publish_readiness = [&] { ++ready; return std::expected<void, RuntimeStartError>{}; },
      .open_private_admission = [&] { ++admission; return std::expected<void, RuntimeStartError>{}; },
      .close_private_admission = [] {},
      .drain_and_classify = [] { return true; },
      .close_upstream = [] {},
      .flush_durable_store = [] { return true; },
      .release_writer_lease = [] { return true; },
      .publish_stopped = [] {},
      .private_orders = unused_private_operations(),
      .trace = {}};
  auto built = build_production_runtime(valid_config(), std::move(dependencies));
  assert(built);
  const auto started = (*built)->start();
  assert(!started && started.error() == RuntimeStartError::recovery_incomplete);
  assert(ready == 0U && admission == 0U && !(*built)->serving());
}
}  // namespace

int main() {
  test_runtime_transport_bounds_are_retained();
  test_startup_and_shutdown_order();
  test_missing_recovery_never_opens_admission();
}
