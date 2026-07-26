#include "runtime.hpp"

#include <cassert>

namespace {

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

}  // namespace

int main() {
  test_config_defaults_to_fail_closed();
  test_explicit_enable_values_are_opt_in();
  test_non_explicit_values_remain_disabled();
}
