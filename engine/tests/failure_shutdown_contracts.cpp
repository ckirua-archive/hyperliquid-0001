#include "runtime_wiring.hpp"

#include <algorithm>
#include <cassert>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <thread>
#include <vector>

namespace {

namespace rw = hyperliquid::runtime_wiring;

hyperliquid::runtime::Config valid_config() {
  hyperliquid::runtime::Config config;
  config.user = "0x1111111111111111111111111111111111111111";
  config.agent_address = "0x2222222222222222222222222222222222222222";
  config.signer_secret_ref =
      "secret://workload-vault/trading/agent-key@contract-test";
  config.durable_database_path = "/tmp/hyperliquid-contract/orders.sqlite";
  config.epoch_ledger_path = "/tmp/hyperliquid-contract/epoch.ledger";
  config.risk_config_path = "/tmp/hyperliquid-contract/risk.json";
  config.network = hyperliquid::runtime::Network::testnet;
  config.endpoints =
      hyperliquid::runtime::endpoints_for(config.network);
  config.endpoint_host = "api.hyperliquid-testnet.xyz";
  config.endpoint_port = "443";
  config.trusted_proxy_uid = 1000U;
  config.endpoint_target = "/ws";
  return config;
}

hyperliquid::AccountBinding account_binding() {
  auto network = hyperliquid::NetworkId::parse("testnet");
  assert(network.has_value());
  hyperliquid::Sha256Digest::Bytes fingerprint{};
  fingerprint.fill(std::byte{0x42});
  return {std::move(*network),
          hyperliquid::Sha256Digest{std::move(fingerprint)}};
}

struct LifecycleHarness {
  std::vector<std::string> calls;
  std::optional<rw::RuntimeStartError> fail_at;
  bool drain_succeeds{true};
  bool flush_succeeds{true};
  bool release_succeeds{true};
  rw::ProductionRuntime* runtime{};
  std::size_t reentrant_snapshots{};

  void observe_runtime() {
    if (runtime == nullptr) return;
    (void)runtime->shutdown_snapshot();
    ++reentrant_snapshots;
  }

  rw::StartupStep step(std::string name, rw::RuntimeStartError code) {
    return [this, name = std::move(name), code] {
      calls.push_back(name);
      if (fail_at == code) {
        return std::expected<void, rw::RuntimeStartError>{
            std::unexpected(code)};
      }
      return std::expected<void, rw::RuntimeStartError>{};
    };
  }

  rw::CanonicalRuntimeDependencies dependencies() {
    rw::CanonicalPrivateOrderOperations private_orders{
        .account = account_binding()};
    return {
        .validate_secret_and_signer =
            step("secret_signer", rw::RuntimeStartError::secret_unavailable),
        .validate_account_binding =
            step("account_binding",
                 rw::RuntimeStartError::signer_or_account_mismatch),
        .open_store_install_epoch =
            step("store_epoch",
                 rw::RuntimeStartError::durable_store_unavailable),
        .acquire_writer_lease =
            step("writer_lease",
                 rw::RuntimeStartError::epoch_or_lease_unavailable),
        .connect_required_feeds =
            step("feeds", rw::RuntimeStartError::upstream_unavailable),
        .run_full_startup_recovery =
            step("recovery", rw::RuntimeStartError::recovery_incomplete),
        .publish_readiness =
            step("readiness",
                 rw::RuntimeStartError::readiness_publish_failed),
        .open_private_admission =
            step("admission", rw::RuntimeStartError::admission_open_failed),
        .bind_private_submit = {},
        .close_private_admission =
            [this] {
              observe_runtime();
              calls.emplace_back("close_admission");
            },
        .drain_and_classify =
            [this] {
              observe_runtime();
              calls.emplace_back("drain_classify");
              return drain_succeeds;
            },
        .close_upstream =
            [this] {
              observe_runtime();
              calls.emplace_back("close_upstream");
            },
        .flush_durable_store =
            [this] {
              observe_runtime();
              calls.emplace_back("flush_store");
              return flush_succeeds;
            },
        .release_writer_lease =
            [this] {
              observe_runtime();
              calls.emplace_back("release_lease");
              return release_succeeds;
            },
        .publish_stopped =
            [this] {
              observe_runtime();
              calls.emplace_back("stopped");
            },
        .private_orders = std::move(private_orders),
        .trace = {},
    };
  }
};

std::unique_ptr<rw::ProductionRuntime> build(
    LifecycleHarness& harness,
    hyperliquid::runtime::Config config = valid_config()) {
  auto runtime = rw::build_production_runtime(
      std::move(config), harness.dependencies());
  assert(runtime.has_value());
  harness.runtime = runtime->get();
  return std::move(*runtime);
}

void test_recovery_failure_never_publishes_readiness_or_admission() {
  LifecycleHarness harness;
  harness.fail_at = rw::RuntimeStartError::recovery_incomplete;
  auto runtime = build(harness);

  const auto started = runtime->start();
  assert(!started.has_value());
  assert(started.error() == rw::RuntimeStartError::recovery_incomplete);
  assert(!runtime->serving());
  assert((harness.calls ==
          std::vector<std::string>{"secret_signer", "account_binding",
                                   "store_epoch", "writer_lease", "feeds",
                                   "recovery"}));
}

void test_every_startup_failure_stops_the_remaining_sequence() {
  const std::vector<std::pair<rw::RuntimeStartError, std::size_t>> failures{
      {rw::RuntimeStartError::secret_unavailable, 1U},
      {rw::RuntimeStartError::signer_or_account_mismatch, 2U},
      {rw::RuntimeStartError::durable_store_unavailable, 3U},
      {rw::RuntimeStartError::epoch_or_lease_unavailable, 4U},
      {rw::RuntimeStartError::upstream_unavailable, 5U},
      {rw::RuntimeStartError::recovery_incomplete, 6U},
      {rw::RuntimeStartError::readiness_publish_failed, 7U},
      {rw::RuntimeStartError::admission_open_failed, 8U},
  };
  for (const auto [failure, expected_calls] : failures) {
    LifecycleHarness harness;
    harness.fail_at = failure;
    auto runtime = build(harness);
    const auto started = runtime->start();
    assert(!started.has_value());
    assert(started.error() == failure);
    assert(!runtime->serving());
    assert(harness.calls.size() == expected_calls);
    assert(std::ranges::find(harness.calls,
                             std::string{"close_admission"}) ==
           harness.calls.end());
  }
}

void test_shutdown_closes_admission_before_classification_and_release() {
  LifecycleHarness harness;
  auto runtime = build(harness);
  assert(runtime->start().has_value());
  assert(runtime->serving());
  assert((harness.calls ==
          std::vector<std::string>{"secret_signer", "account_binding",
                                   "store_epoch", "writer_lease", "feeds",
                                   "recovery", "readiness", "admission"}));

  runtime->begin_shutdown();
  assert(!runtime->serving());
  assert(harness.calls.back() == "close_admission");
  assert(runtime->finish_shutdown());
  assert((harness.calls ==
          std::vector<std::string>{
              "secret_signer", "account_binding", "store_epoch",
              "writer_lease", "feeds", "recovery", "readiness", "admission",
              "close_admission", "drain_classify", "close_upstream",
              "flush_store", "release_lease", "stopped"}));
  assert(runtime->shutdown_snapshot().clean());
  assert(harness.reentrant_snapshots == 6U);

  runtime->begin_shutdown();
  assert(runtime->finish_shutdown());
  assert(harness.calls.back() == "stopped");
  assert(std::ranges::count(harness.calls,
                            std::string{"close_admission"}) == 1);
  assert(std::ranges::count(harness.calls,
                            std::string{"drain_classify"}) == 1);
}

void test_shutdown_forces_upstream_closed_at_unclassified_deadline() {
  LifecycleHarness harness;
  harness.drain_succeeds = false;
  auto config = valid_config();
  config.drain_grace = std::chrono::milliseconds{1};
  auto runtime = build(harness, std::move(config));
  assert(runtime->start().has_value());
  runtime->begin_shutdown();
  assert(!runtime->finish_shutdown());
  auto snapshot = runtime->shutdown_snapshot();
  assert(snapshot.admission_closed);
  assert(!snapshot.all_accepted_classified);
  assert(!snapshot.upstream_closed);

  std::this_thread::sleep_for(std::chrono::milliseconds{2});
  assert(!runtime->finish_shutdown());
  snapshot = runtime->shutdown_snapshot();
  assert(snapshot.admission_closed);
  assert(!snapshot.all_accepted_classified);
  assert(snapshot.upstream_closed);
  assert(!snapshot.store_flushed);
  assert(!snapshot.writer_lease_released);
  assert(!snapshot.stopped);
  assert(!snapshot.clean());
  assert(std::ranges::count(harness.calls,
                            std::string{"close_upstream"}) == 1);
  assert(harness.reentrant_snapshots >= 4U);
}

}  // namespace

int main() {
  test_recovery_failure_never_publishes_readiness_or_admission();
  test_every_startup_failure_stops_the_remaining_sequence();
  test_shutdown_closes_admission_before_classification_and_release();
  test_shutdown_forces_upstream_closed_at_unclassified_deadline();
}
