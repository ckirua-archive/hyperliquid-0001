#include "runtime.hpp"

#include <cassert>
#include <initializer_list>
#include <cstdlib>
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

  void set(std::string_view value) {
    setenv(name_.c_str(), std::string(value).c_str(), 1);
  }

  void unset() { unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> old_;
};

constexpr std::string_view kUserAddress =
    "0123456789abcdef0123456789abcdef01234567";
constexpr std::string_view kAgentAddress =
    "ABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCD";
constexpr std::string_view kAgentKey = "agent-key-test-sentinel";

struct EnvironmentGuard {
  Environment user{"HL_USER"};
  Environment agent_address{"HL_AGENT_ADDRESS"};
  Environment network{"HL_NETWORK"};
  Environment agent_key{"HL_AGENT_KEY"};
  Environment live_orders{"HL_ENABLE_LIVE_ORDERS"};
  Environment mainnet_confirmation{"HL_CONFIRM_MAINNET_LIVE_ORDERS"};
};

void set_valid_credentials(EnvironmentGuard& environment) {
  environment.user.set(kUserAddress);
  environment.agent_address.set(kAgentAddress);
  environment.agent_key.set(kAgentKey);
  environment.network.set("testnet");
  environment.live_orders.unset();
  environment.mainnet_confirmation.unset();
}

void assert_error_without_values(const hyperliquid::runtime::ConfigResult& result,
                                 hyperliquid::runtime::ConfigErrorCode code,
                                 std::initializer_list<std::string_view> values) {
  assert(!result.has_value());
  assert(result.error().code == code);
  for (const std::string_view value : values) {
    assert(result.error().message.find(value) == std::string::npos);
  }
}

void test_valid_ethereum_address_forms() {
  using namespace hyperliquid::runtime;
  EnvironmentGuard environment;
  set_valid_credentials(environment);

  const std::pair<std::string_view, std::string_view> forms[] = {
      {"0x0123456789abcdef0123456789abcdef01234567",
       "0XABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCD"},
      {"0123456789abcdef0123456789abcdef01234567",
       "abcdefabcdefabcdefabcdefabcdefabcdefabcd"},
  };

  for (const auto& [user, agent_address] : forms) {
    environment.user.set(user);
    environment.agent_address.set(agent_address);
    const ConfigResult result = load_config();
    assert(result.has_value());
    assert(result->user == user);
    assert(result->agent_address == agent_address);
    assert(result->network == Network::testnet);
  }
}

void test_invalid_addresses_and_whitespace_fail_closed() {
  using namespace hyperliquid::runtime;
  EnvironmentGuard environment;
  set_valid_credentials(environment);

  constexpr std::string_view invalid_user =
      "0xUSER_ADDRESS_SECRET_SENTINEL_012345678901234567890";
  environment.user.set(invalid_user);
  assert_error_without_values(load_config(), ConfigErrorCode::invalid_user,
                              {invalid_user, "USER_ADDRESS_SECRET_SENTINEL"});

  environment.user.set("0x0123456789abcdef0123456789abcdef0123456");
  assert_error_without_values(load_config(), ConfigErrorCode::invalid_user,
                              {"0x0123456789abcdef0123456789abcdef0123456"});

  environment.user.set("0x0123456789abcdef0123456789abcdef012345678");
  assert_error_without_values(load_config(), ConfigErrorCode::invalid_user,
                              {"0x0123456789abcdef0123456789abcdef012345678"});

  environment.user.set("0x0123456789abcdef0123456789abcdef0123456g");
  assert_error_without_values(load_config(), ConfigErrorCode::invalid_user,
                              {"0x0123456789abcdef0123456789abcdef0123456g"});

  environment.user.set(" 0x0123456789abcdef0123456789abcdef01234567");
  assert_error_without_values(
      load_config(), ConfigErrorCode::invalid_user,
      {" 0x0123456789abcdef0123456789abcdef01234567"});

  environment.user.set("0x0123456789abcdef0123456789abcdef01234567\n");
  assert_error_without_values(
      load_config(), ConfigErrorCode::invalid_user,
      {"0x0123456789abcdef0123456789abcdef01234567\n"});

  environment.user.set("0x0123456789abcdef0123456789abcdef 01234567");
  assert_error_without_values(
      load_config(), ConfigErrorCode::invalid_user,
      {"0x0123456789abcdef0123456789abcdef 01234567"});

  environment.user.set(" \t\n");
  assert_error_without_values(load_config(), ConfigErrorCode::missing_user,
                              {" \t\n"});

  environment.user.set(kUserAddress);
  constexpr std::string_view invalid_agent =
      "0xAGENT_ADDRESS_SECRET_SENTINEL_012345678901234567890";
  environment.agent_address.set(invalid_agent);
  assert_error_without_values(
      load_config(), ConfigErrorCode::invalid_agent_address,
      {invalid_agent, "AGENT_ADDRESS_SECRET_SENTINEL"});

  environment.agent_address.set("\t0XABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCD");
  assert_error_without_values(
      load_config(), ConfigErrorCode::invalid_agent_address,
      {"\t0XABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCD"});
}

void test_live_orders_require_explicit_mainnet_confirmation() {
  using namespace hyperliquid::runtime;
  EnvironmentGuard environment;
  set_valid_credentials(environment);

  environment.network.set("testnet");
  environment.live_orders.set("YES");
  const ConfigResult testnet = load_config();
  assert(testnet.has_value());
  assert(testnet->network == Network::testnet);
  assert(testnet->live_orders_enabled);

  environment.network.set("mainnet");
  environment.mainnet_confirmation.unset();
  const ConfigResult mainnet_without_confirmation = load_config();
  assert(mainnet_without_confirmation.has_value());
  assert(mainnet_without_confirmation->network == Network::mainnet);
  assert(!mainnet_without_confirmation->live_orders_enabled);

  environment.mainnet_confirmation.set(" yes\n");
  const ConfigResult malformed_confirmation = load_config();
  assert(malformed_confirmation.has_value());
  assert(!malformed_confirmation->live_orders_enabled);

  environment.mainnet_confirmation.set("YES");
  const ConfigResult confirmed_mainnet = load_config();
  assert(confirmed_mainnet.has_value());
  assert(confirmed_mainnet->network == Network::mainnet);
  assert(confirmed_mainnet->live_orders_enabled);

  environment.live_orders.unset();
  const ConfigResult confirmed_but_not_enabled = load_config();
  assert(confirmed_but_not_enabled.has_value());
  assert(!confirmed_but_not_enabled->live_orders_enabled);
}

void test_live_order_parser_rejects_whitespace() {
  using hyperliquid::runtime::parse_live_orders_enabled;

  assert(parse_live_orders_enabled("1"));
  assert(parse_live_orders_enabled("true"));
  assert(parse_live_orders_enabled("YeS"));
  assert(!parse_live_orders_enabled(" 1"));
  assert(!parse_live_orders_enabled("1 "));
  assert(!parse_live_orders_enabled("true\n"));
  assert(!parse_live_orders_enabled("yes\t"));
}

}  // namespace

int main() {
  test_valid_ethereum_address_forms();
  test_invalid_addresses_and_whitespace_fail_closed();
  test_live_orders_require_explicit_mainnet_confirmation();
  test_live_order_parser_rejects_whitespace();
}
