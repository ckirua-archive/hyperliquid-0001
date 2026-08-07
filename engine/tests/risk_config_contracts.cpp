#include "risk_config.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using hyperliquid::risk::PolicyNetwork;
using hyperliquid::risk::PolicyValidationContext;
using hyperliquid::risk::RiskConfigErrorCode;
using hyperliquid::risk::RiskPolicyResult;

constexpr std::string_view kAccount =
    "0x1111111111111111111111111111111111111111";

std::string valid_policy() {
  return R"json({
    "schema_version": 1,
    "policy_id": "prod-mainnet-2026-08",
    "account": "0x1111111111111111111111111111111111111111",
    "network": "mainnet",
    "mode": "full",
    "startup_kill_switch": true,
    "max_batch_orders": 20,
    "max_account_state_age_ms": 2000,
    "max_market_age_ms": 1000,
    "reference_source": "oracle",
    "limits": {
      "global": {
        "max_open_orders": 500,
        "max_reserved_reference_notional": "5000000.000000000000000001",
        "max_gross_reference_exposure": "5000000"
      },
      "account": {
        "max_open_orders": 250,
        "max_reserved_reference_notional": "2500000",
        "max_gross_reference_exposure": "2500000"
      },
      "principal_default": {
        "max_open_orders": 25,
        "max_reserved_reference_notional": "100000.000000000000000001",
        "max_gross_reference_exposure": "100000"
      },
      "principal_overrides": {
        "strategy-a": {
          "max_open_orders": 50,
          "max_reserved_reference_notional": "250000",
          "max_gross_reference_exposure": "250000"
        }
      }
    },
    "assets": {
      "0": {
        "max_order_size": "1.000000000000000001",
        "max_order_notional": "100000.000000000000000001",
        "max_abs_position": "5",
        "max_abs_exposure": "500000.000000000000000001",
        "max_buy_deviation_bps": 100,
        "max_sell_deviation_bps": 101
      }
    }
  })json";
}

PolicyValidationContext production_context(
    std::span<const std::int64_t> assets = {}) {
  return PolicyValidationContext{kAccount, PolicyNetwork::mainnet, true, assets};
}

std::string replace_once(std::string input, std::string_view old_text,
                         std::string_view new_text) {
  const std::size_t position = input.find(old_text);
  assert(position != std::string::npos);
  input.replace(position, old_text.size(), new_text);
  return input;
}

void assert_error(const RiskPolicyResult& result, RiskConfigErrorCode code,
                  std::string_view path) {
  assert(!result.has_value());
  assert(result.error().code == code);
  assert(result.error().path == path);
}

void test_complete_exact_policy_round_trips() {
  using namespace hyperliquid::risk;
  const std::int64_t known_assets[] = {0, 7};
  const auto policy = parse_and_validate_risk_policy(
      valid_policy(), production_context(known_assets), 41U);
  assert(policy.has_value());
  assert((*policy)->epoch() == 41U);
  assert((*policy)->schema_version() == 1U);
  assert((*policy)->policy_id() == "prod-mainnet-2026-08");
  assert((*policy)->account() == kAccount);
  assert((*policy)->network() == PolicyNetwork::mainnet);
  assert((*policy)->mode() == PolicyMode::full);
  assert((*policy)->startup_kill_switch());
  assert((*policy)->max_batch_orders() == 20U);
  assert((*policy)->max_account_state_age() == std::chrono::milliseconds(2000));
  assert((*policy)->max_market_age() == std::chrono::milliseconds(1000));
  assert((*policy)->reference_source() == ReferenceSource::oracle);

  const AssetLimits* asset = (*policy)->asset_limits(0);
  assert(asset != nullptr);
  assert(asset->max_order_size ==
         *parse_positive_decimal18("1.000000000000000001"));
  assert(asset->max_order_notional ==
         *parse_positive_decimal18("100000.000000000000000001"));
  assert(asset->max_abs_position == *parse_positive_decimal18("5"));
  assert(asset->max_abs_exposure ==
         *parse_positive_decimal18("500000.000000000000000001"));
  assert(asset->max_buy_deviation_bps == 100U);
  assert(asset->max_sell_deviation_bps == 101U);
  assert((*policy)->asset_limits(1) == nullptr);  // Default deny.

  const auto override_principal = central::PrincipalId::parse("strategy-a");
  const auto default_principal = central::PrincipalId::parse("strategy-b");
  assert(override_principal.has_value());
  assert(default_principal.has_value());
  assert((*policy)->limits_for(*override_principal).max_open_orders == 50U);
  assert((*policy)->limits_for(*default_principal).max_open_orders == 25U);
  assert((*policy)->global_limits().max_reserved_reference_notional ==
         *parse_positive_decimal18("5000000.000000000000000001"));
}

void test_missing_partial_and_duplicate_policy_fail() {
  using namespace hyperliquid::risk;
  auto missing_default = replace_once(
      valid_policy(),
      R"json("principal_default": {
        "max_open_orders": 25,
        "max_reserved_reference_notional": "100000.000000000000000001",
        "max_gross_reference_exposure": "100000"
      },)json",
      "");
  assert_error(parse_and_validate_risk_policy(missing_default,
                                               production_context(), 1U),
               RiskConfigErrorCode::missing_field,
               "$.limits.principal_default");

  auto duplicate_asset = replace_once(
      valid_policy(), R"json("assets": {
      "0": {)json",
      R"json("assets": {
      "0": {
        "max_order_size": "1", "max_order_notional": "1",
        "max_abs_position": "1", "max_abs_exposure": "1",
        "max_buy_deviation_bps": 1, "max_sell_deviation_bps": 1
      },
      "0": {)json");
  const auto duplicate_asset_result = parse_and_validate_risk_policy(
      duplicate_asset, production_context(), 1U);
  assert(!duplicate_asset_result.has_value());
  assert(duplicate_asset_result.error().code ==
         RiskConfigErrorCode::duplicate_asset);
  assert(duplicate_asset_result.error().path == "$.assets.*");

  auto duplicate_principal = replace_once(
      valid_policy(), R"json("principal_overrides": {
        "strategy-a": {)json",
      R"json("principal_overrides": {
        "strategy-a": {
          "max_open_orders": 1,
          "max_reserved_reference_notional": "1",
          "max_gross_reference_exposure": "1"
        },
        "strategy-a": {)json");
  const auto duplicate_principal_result = parse_and_validate_risk_policy(
      duplicate_principal, production_context(), 1U);
  assert(!duplicate_principal_result.has_value());
  assert(duplicate_principal_result.error().code ==
         RiskConfigErrorCode::duplicate_principal);
  assert(duplicate_principal_result.error().path ==
         "$.limits.principal_overrides.*");
}

void test_production_binding_and_startup_safety() {
  using namespace hyperliquid::risk;
  const auto static_only = replace_once(valid_policy(), R"("mode": "full")",
                                        R"("mode": "static_only")");
  assert_error(parse_and_validate_risk_policy(static_only,
                                               production_context(), 1U),
               RiskConfigErrorCode::production_requires_full, "$.mode");

  const auto un_killed = replace_once(
      valid_policy(), R"("startup_kill_switch": true)",
      R"("startup_kill_switch": false)");
  assert_error(parse_and_validate_risk_policy(un_killed,
                                               production_context(), 1U),
               RiskConfigErrorCode::production_requires_startup_kill,
               "$.startup_kill_switch");

  const PolicyValidationContext wrong_account{
      "0x2222222222222222222222222222222222222222",
      PolicyNetwork::mainnet, true, {}};
  assert_error(parse_and_validate_risk_policy(valid_policy(), wrong_account, 1U),
               RiskConfigErrorCode::account_mismatch, "$.account");
  const PolicyValidationContext wrong_network{kAccount, PolicyNetwork::testnet,
                                               true, {}};
  assert_error(parse_and_validate_risk_policy(valid_policy(), wrong_network, 1U),
               RiskConfigErrorCode::network_mismatch, "$.network");
}

void test_cross_limits_and_metadata_fail_closed() {
  using namespace hyperliquid::risk;
  const auto excessive_order = replace_once(
      valid_policy(),
      R"("max_order_notional": "100000.000000000000000001")",
      R"("max_order_notional": "100000.000000000000000002")");
  assert_error(parse_and_validate_risk_policy(excessive_order,
                                               production_context(), 1U),
               RiskConfigErrorCode::cross_limit_invalid,
               "$.assets.*.max_order_notional");

  const std::int64_t known_assets[] = {8, 9};
  assert_error(parse_and_validate_risk_policy(
                   valid_policy(), production_context(known_assets), 1U),
               RiskConfigErrorCode::asset_unknown, "$.assets.*");
}

void test_publication_is_atomic_and_invalid_reload_preserves_epoch() {
  using namespace hyperliquid::risk;
  RiskPolicyPublisher publisher;
  assert(!publisher.snapshot());
  auto first = publisher.publish_json(valid_policy(), production_context());
  assert(first.has_value());
  assert((*first)->epoch() == 1U);
  const auto first_snapshot = publisher.snapshot();
  assert(first_snapshot == *first);

  const auto partial = replace_once(valid_policy(),
                                    R"("max_batch_orders": 20,)", "");
  auto rejected = publisher.publish_json(partial, production_context());
  assert(!rejected.has_value());
  assert(publisher.snapshot() == first_snapshot);
  assert(publisher.snapshot()->epoch() == 1U);

  auto second_document = replace_once(
      valid_policy(), "prod-mainnet-2026-08", "prod-mainnet-2026-09");
  auto second = publisher.publish_json(second_document, production_context());
  assert(second.has_value());
  assert((*second)->epoch() == 2U);
  assert((*second)->policy_id() == "prod-mainnet-2026-09");
}

void test_errors_are_stable_and_redacted() {
  using namespace hyperliquid::risk;
  constexpr std::string_view sentinel = "SECRET_POLICY_VALUE_SENTINEL";
  auto unknown = replace_once(valid_policy(), R"("schema_version": 1,)",
                              R"("schema_version": 1,
    "SECRET_POLICY_VALUE_SENTINEL": "must-not-leak",)");
  const auto result =
      parse_and_validate_risk_policy(unknown, production_context(), 1U);
  assert_error(result, RiskConfigErrorCode::unknown_field, "$.*");
  assert(result.error().path.find(sentinel) == std::string::npos);
  assert(risk_config_error_code(result.error().code) ==
         "risk_config_unknown_field");
}

void test_admission_rate_optional_and_fail_closed() {
  using namespace hyperliquid::risk;
  auto with_rate = replace_once(
      valid_policy(), R"("assets": {)",
      R"("rate": {"limit": 20.0, "burst": 5.0},
    "assets": {)");
  const auto ok =
      parse_and_validate_risk_policy(with_rate, production_context(), 1U);
  assert(ok.has_value());
  assert((*ok)->admission_rate().has_value());
  assert((*ok)->admission_rate()->limit == 20.0);
  assert((*ok)->admission_rate()->burst == 5.0);

  auto peeked = peek_admission_rate_limits(with_rate);
  assert(peeked.has_value() && peeked->has_value());
  assert((*peeked)->limit == 20.0);

  auto bad = replace_once(
      valid_policy(), R"("assets": {)",
      R"("rate": {"limit": 0.0, "burst": 5.0},
    "assets": {)");
  assert_error(parse_and_validate_risk_policy(bad, production_context(), 1U),
               RiskConfigErrorCode::invalid_value, "$.rate.limit");
}

void test_policy_file_permissions_are_enforced() {
  using namespace hyperliquid::risk;
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("risk-config-contract-" + std::to_string(::getpid()) + ".json");
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    assert(output.good());
    output << valid_policy();
    assert(output.good());
  }
  assert(::chmod(path.c_str(), 0666) == 0);
  const auto insecure =
      load_and_validate_risk_policy(path, production_context(), 1U);
  if (::geteuid() == 0) {
    assert_error(insecure, RiskConfigErrorCode::file_permissions_invalid,
                 "$file");
    assert(::chmod(path.c_str(), 0600) == 0);
    const auto secure =
        load_and_validate_risk_policy(path, production_context(), 1U);
    assert(secure.has_value());
  } else {
    assert_error(insecure, RiskConfigErrorCode::file_owner_invalid, "$file");
  }
  std::filesystem::remove(path);
}

}  // namespace

int main() {
  test_complete_exact_policy_round_trips();
  test_missing_partial_and_duplicate_policy_fail();
  test_production_binding_and_startup_safety();
  test_cross_limits_and_metadata_fail_closed();
  test_publication_is_atomic_and_invalid_reload_preserves_epoch();
  test_errors_are_stable_and_redacted();
  test_admission_rate_optional_and_fail_closed();
  test_policy_file_permissions_are_enforced();
  return 0;
}
