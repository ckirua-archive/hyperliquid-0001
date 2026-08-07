#include "engine.hpp"
#include "runtime.hpp"

#include <cassert>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Send = std::function<void(central::ClientId, std::string_view)>;
using TestEngine = central::Engine<Send>;

template <class EngineType>
concept HasNumericAttach =
    requires(EngineType& engine, central::ClientId id, Send send) {
      engine.attach(id, std::move(send));
    };

template <class ConfigType>
concept HasSharedToken = requires(ConfigType config) { config.shared_token; };

template <class ConfigType>
concept HasNumericPrivateHandler =
    requires(ConfigType config) { config.private_handler; };

static_assert(!HasNumericAttach<TestEngine>);
static_assert(!HasSharedToken<central::EngineConfig>);
static_assert(!HasNumericPrivateHandler<central::EngineConfig>);

void test_config_defaults_to_fail_closed() {
  const hyperliquid::runtime::Config config{};
  assert(!config.live_orders_enabled);
}

void test_explicit_enable_values_are_opt_in() {
  using hyperliquid::runtime::parse_live_orders_enabled;

  assert(parse_live_orders_enabled("1"));
  assert(parse_live_orders_enabled("true"));
  assert(parse_live_orders_enabled("TRUE"));
  assert(parse_live_orders_enabled("TrUe"));
  assert(parse_live_orders_enabled("yes"));
  assert(parse_live_orders_enabled("YES"));
}

void test_non_explicit_values_remain_disabled() {
  using hyperliquid::runtime::parse_live_orders_enabled;

  assert(!parse_live_orders_enabled(""));
  assert(!parse_live_orders_enabled("0"));
  assert(!parse_live_orders_enabled("false"));
  assert(!parse_live_orders_enabled("no"));
  assert(!parse_live_orders_enabled("10"));
  assert(!parse_live_orders_enabled(" 1"));
  assert(!parse_live_orders_enabled("1 "));
  assert(!parse_live_orders_enabled("true\n"));
  assert(!parse_live_orders_enabled("enabled"));
}

void test_legacy_read_only_identity_cannot_reach_live_handler() {
  std::size_t handler_calls = 0U;
  central::EngineConfig config;
  config.private_async_handler =
      [&handler_calls](const central::AuthenticatedConnection&,
                       std::string_view,
                       central::EngineConfig::PrivateCompletion) {
        ++handler_calls;
      };
  TestEngine engine(std::move(config));

  const auto principal = central::PrincipalId::parse("legacy-client");
  assert(principal.has_value());
  const auto now = std::chrono::system_clock::now();
  central::AuthenticatedConnection legacy{
      41U, *principal, central::AuthMethod::legacy_read_only,
      "legacy-credential", now, now + std::chrono::minutes{5}, false};
  std::vector<std::string> responses;
  engine.attach(
      std::move(legacy),
      [&responses](central::ClientId, std::string_view response) {
        responses.emplace_back(response);
      });

  engine.receive(41U, R"({"op":"private","request":{"op":"place_order"}})");
  assert(handler_calls == 0U);
  assert((responses == std::vector<std::string>{R"({"error":"forbidden"})"}));
}

void test_principal_without_submit_capability_cannot_write() {
  // Once principal credentials are configured, identities without
  // can_submit_orders (including shared-token migration sessions) cannot
  // reach the private write handler.
  std::size_t handler_calls = 0U;
  central::EngineConfig config;
  config.private_async_handler =
      [&handler_calls](const central::AuthenticatedConnection&,
                       std::string_view,
                       central::EngineConfig::PrivateCompletion) {
        ++handler_calls;
      };
  TestEngine engine(std::move(config));

  const auto principal = central::PrincipalId::parse("mm-core");
  assert(principal.has_value());
  const auto now = std::chrono::system_clock::now();
  central::AuthenticatedConnection read_only{
      42U, *principal, central::AuthMethod::bearer, "principal-ro", now,
      now + std::chrono::minutes{5}, false, false};
  std::vector<std::string> responses;
  engine.attach(
      std::move(read_only),
      [&responses](central::ClientId, std::string_view response) {
        responses.emplace_back(response);
      });

  engine.receive(42U, R"({"op":"private","command":{"op":"place_order"}})");
  assert(handler_calls == 0U);
  assert((responses == std::vector<std::string>{R"({"error":"forbidden"})"}));
}

}  // namespace

int main() {
  test_config_defaults_to_fail_closed();
  test_explicit_enable_values_are_opt_in();
  test_non_explicit_values_remain_disabled();
  test_legacy_read_only_identity_cannot_reach_live_handler();
  test_principal_without_submit_capability_cannot_write();
}
