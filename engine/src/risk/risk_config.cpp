#include "risk_config.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>
#include <unistd.h>

namespace hyperliquid::risk {
namespace {

using Json = nlohmann::json;
constexpr std::uint32_t kSchemaVersion = 1U;
constexpr std::size_t kMaxPolicyBytes = 1024U * 1024U;
constexpr std::size_t kMaxPolicyIdBytes = 128U;
constexpr std::size_t kMaxAccountBytes = 128U;
constexpr std::uint64_t kMaxCount = 1'000'000U;
constexpr std::uint64_t kMinAgeMs = 100U;
constexpr std::uint64_t kMaxAgeMs = 10'000U;

[[nodiscard]] RiskConfigError error(RiskConfigErrorCode code,
                                    std::string_view path) {
  return RiskConfigError{code, std::string(path)};
}

[[nodiscard]] std::string child_path(std::string_view parent,
                                     std::string_view field) {
  std::string result;
  result.reserve(parent.size() + field.size() + 1U);
  result.append(parent);
  result.push_back('.');
  result.append(field);
  return result;
}

[[nodiscard]] std::string diagnostic_child_path(std::string_view parent,
                                                std::string_view field) {
  static constexpr std::string_view fixed_fields[] = {
      "schema_version",
      "policy_id",
      "account",
      "network",
      "mode",
      "startup_kill_switch",
      "max_batch_orders",
      "max_account_state_age_ms",
      "max_market_age_ms",
      "reference_source",
      "limits",
      "assets",
      "global",
      "principal_default",
      "principal_overrides",
      "max_open_orders",
      "max_reserved_reference_notional",
      "max_gross_reference_exposure",
      "max_order_size",
      "max_order_notional",
      "max_abs_position",
      "max_abs_exposure",
      "max_buy_deviation_bps",
      "max_sell_deviation_bps",
  };
  const bool fixed =
      std::find(std::begin(fixed_fields), std::end(fixed_fields), field) !=
      std::end(fixed_fields);
  return child_path(parent, fixed ? field : "*");
}

class UniqueObjectSax final : public nlohmann::json_sax<Json> {
 public:
  bool null() override { return add(Json(nullptr)); }
  bool boolean(bool value) override { return add(Json(value)); }
  bool number_integer(number_integer_t value) override {
    return add(Json(value));
  }
  bool number_unsigned(number_unsigned_t value) override {
    return add(Json(value));
  }
  bool number_float(number_float_t value,
                    const string_t& /*unused*/) override {
    return add(Json(value));
  }
  bool string(string_t& value) override { return add(Json(value)); }
  bool binary(binary_t& value) override { return add(Json(value)); }

  bool start_object(std::size_t /*elements*/) override {
    std::string path = "$";
    if (!stack_.empty()) {
      if (!stack_.back().has_key) {
        set_error(RiskConfigErrorCode::invalid_json, "$" );
        return false;
      }
      path = diagnostic_child_path(stack_.back().path, stack_.back().key);
    } else if (root_.has_value()) {
      set_error(RiskConfigErrorCode::invalid_json, "$" );
      return false;
    }
    stack_.push_back(Frame{Json::object(), {}, {}, false, std::move(path)});
    return true;
  }

  bool key(string_t& value) override {
    if (stack_.empty() || stack_.back().has_key) {
      set_error(RiskConfigErrorCode::invalid_json, "$" );
      return false;
    }
    Frame& frame = stack_.back();
    if (!frame.keys.insert(value).second) {
      RiskConfigErrorCode code = RiskConfigErrorCode::duplicate_field;
      if (frame.path == "$.assets") {
        code = RiskConfigErrorCode::duplicate_asset;
      } else if (frame.path == "$.limits.principal_overrides") {
        code = RiskConfigErrorCode::duplicate_principal;
      }
      set_error(code, child_path(frame.path, "*"));
      return false;
    }
    frame.key = value;
    frame.has_key = true;
    return true;
  }

  bool end_object() override {
    if (stack_.empty() || stack_.back().has_key) {
      set_error(RiskConfigErrorCode::invalid_json, "$" );
      return false;
    }
    Json completed = std::move(stack_.back().object);
    stack_.pop_back();
    return add(std::move(completed));
  }

  bool start_array(std::size_t /*elements*/) override {
    set_error(RiskConfigErrorCode::invalid_type, pending_path());
    return false;
  }
  bool end_array() override { return false; }

  bool parse_error(std::size_t /*position*/, const std::string& /*token*/,
                   const nlohmann::detail::exception& /*exception*/) override {
    if (!error_.has_value()) {
      set_error(RiskConfigErrorCode::invalid_json, "$" );
    }
    return false;
  }

  [[nodiscard]] const std::optional<Json>& root() const noexcept {
    return root_;
  }
  [[nodiscard]] const std::optional<RiskConfigError>& failure() const noexcept {
    return error_;
  }

 private:
  struct Frame {
    Json object;
    std::unordered_set<std::string> keys;
    std::string key;
    bool has_key;
    std::string path;
  };

  [[nodiscard]] std::string pending_path() const {
    if (stack_.empty() || !stack_.back().has_key) {
      return "$";
    }
    return diagnostic_child_path(stack_.back().path, stack_.back().key);
  }

  void set_error(RiskConfigErrorCode code, std::string path) {
    if (!error_.has_value()) {
      error_ = RiskConfigError{code, std::move(path)};
    }
  }

  bool add(Json value) {
    if (stack_.empty()) {
      if (root_.has_value()) {
        set_error(RiskConfigErrorCode::invalid_json, "$" );
        return false;
      }
      root_ = std::move(value);
      return true;
    }
    Frame& frame = stack_.back();
    if (!frame.has_key) {
      set_error(RiskConfigErrorCode::invalid_json, "$" );
      return false;
    }
    frame.object.emplace(frame.key, std::move(value));
    frame.key.clear();
    frame.has_key = false;
    return true;
  }

  std::vector<Frame> stack_;
  std::optional<Json> root_;
  std::optional<RiskConfigError> error_;
};

template <std::size_t N>
[[nodiscard]] std::optional<RiskConfigError> require_fields(
    const Json& object, const std::string_view (&fields)[N],
    std::string_view path) {
  if (!object.is_object()) {
    return error(RiskConfigErrorCode::invalid_type, path);
  }
  for (auto member = object.begin(); member != object.end(); ++member) {
    const bool known = std::find(std::begin(fields), std::end(fields),
                                 std::string_view(member.key())) !=
                       std::end(fields);
    if (!known) {
      return error(RiskConfigErrorCode::unknown_field,
                   child_path(path, "*"));
    }
  }
  for (const std::string_view field : fields) {
    if (!object.contains(field)) {
      return error(RiskConfigErrorCode::missing_field,
                   child_path(path, field));
    }
  }
  return std::nullopt;
}

template <std::size_t N, std::size_t M>
[[nodiscard]] std::optional<RiskConfigError> require_fields_allowing(
    const Json& object, const std::string_view (&required)[N],
    const std::string_view (&optional)[M], std::string_view path) {
  if (!object.is_object()) {
    return error(RiskConfigErrorCode::invalid_type, path);
  }
  for (auto member = object.begin(); member != object.end(); ++member) {
    const std::string_view key{member.key()};
    const bool known_required =
        std::find(std::begin(required), std::end(required), key) !=
        std::end(required);
    const bool known_optional =
        std::find(std::begin(optional), std::end(optional), key) !=
        std::end(optional);
    if (!known_required && !known_optional) {
      return error(RiskConfigErrorCode::unknown_field,
                   child_path(path, "*"));
    }
  }
  for (const std::string_view field : required) {
    if (!object.contains(field)) {
      return error(RiskConfigErrorCode::missing_field,
                   child_path(path, field));
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<AdmissionRateLimits, RiskConfigError> parse_rate(
    const Json& rate, std::string_view path) {
  static constexpr std::string_view rate_fields[] = {"limit", "burst"};
  if (const auto field_error = require_fields(rate, rate_fields, path)) {
    return std::unexpected(*field_error);
  }
  const auto read_positive = [&](std::string_view field)
      -> std::expected<double, RiskConfigError> {
    if (!rate.at(std::string{field}).is_number()) {
      return std::unexpected(
          error(RiskConfigErrorCode::invalid_type, child_path(path, field)));
    }
    const double value = rate.at(std::string{field}).get<double>();
    if (!std::isfinite(value) || value <= 0.0 || value > 1'000'000.0) {
      return std::unexpected(
          error(RiskConfigErrorCode::invalid_value, child_path(path, field)));
    }
    return value;
  };
  auto limit = read_positive("limit");
  if (!limit) return std::unexpected(limit.error());
  auto burst = read_positive("burst");
  if (!burst) return std::unexpected(burst.error());
  return AdmissionRateLimits{*limit, *burst};
}

[[nodiscard]] bool fixed_printable(std::string_view value,
                                   std::size_t maximum) noexcept {
  if (value.empty() || value.size() > maximum) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](unsigned char character) {
    return character >= 0x21U && character <= 0x7eU;
  });
}

[[nodiscard]] std::expected<std::string, RiskConfigError> string_field(
    const Json& object, std::string_view field, std::string_view path,
    std::size_t maximum) {
  const Json& value = object.at(field);
  const std::string field_path = child_path(path, field);
  if (!value.is_string()) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_type, field_path));
  }
  const std::string result = value.get<std::string>();
  if (!fixed_printable(result, maximum)) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, field_path));
  }
  return result;
}

[[nodiscard]] std::expected<std::uint64_t, RiskConfigError> unsigned_field(
    const Json& object, std::string_view field, std::string_view path,
    std::uint64_t minimum, std::uint64_t maximum) {
  const Json& value = object.at(field);
  const std::string field_path = child_path(path, field);
  if (!value.is_number_unsigned()) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_type, field_path));
  }
  const std::uint64_t result = value.get<std::uint64_t>();
  if (result < minimum || result > maximum) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, field_path));
  }
  return result;
}

[[nodiscard]] std::expected<bool, RiskConfigError> bool_field(
    const Json& object, std::string_view field, std::string_view path) {
  const Json& value = object.at(field);
  const std::string field_path = child_path(path, field);
  if (!value.is_boolean()) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_type, field_path));
  }
  return value.get<bool>();
}

[[nodiscard]] std::expected<Decimal18, RiskConfigError> decimal_field(
    const Json& object, std::string_view field, std::string_view path) {
  const Json& value = object.at(field);
  const std::string field_path = child_path(path, field);
  if (!value.is_string()) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_type, field_path));
  }
  const auto parsed = parse_positive_decimal18(value.get_ref<const std::string&>());
  if (!parsed.has_value()) {
    return std::unexpected(
        error(RiskConfigErrorCode::decimal_invalid, field_path));
  }
  // Force every configured decimal through its scale-36 cap conversion during
  // validation. Consumers never need a floating-point representation.
  (void)as_notional(*parsed);
  return *parsed;
}

[[nodiscard]] std::expected<AggregateLimits, RiskConfigError>
parse_aggregate_limits(const Json& object, std::string_view path) {
  static constexpr std::string_view fields[] = {
      "max_open_orders", "max_reserved_reference_notional",
      "max_gross_reference_exposure"};
  if (const auto field_error = require_fields(object, fields, path)) {
    return std::unexpected(*field_error);
  }
  auto count = unsigned_field(object, "max_open_orders", path, 1U, kMaxCount);
  if (!count) {
    return std::unexpected(count.error());
  }
  auto reserved = decimal_field(object, "max_reserved_reference_notional", path);
  if (!reserved) {
    return std::unexpected(reserved.error());
  }
  auto exposure = decimal_field(object, "max_gross_reference_exposure", path);
  if (!exposure) {
    return std::unexpected(exposure.error());
  }
  return AggregateLimits{static_cast<std::uint32_t>(*count), *reserved,
                         *exposure};
}

[[nodiscard]] bool at_most(Decimal18 value, Decimal18 cap) noexcept {
  return value == cap || value < cap;
}

[[nodiscard]] bool aggregate_at_most(const AggregateLimits& value,
                                     const AggregateLimits& cap) noexcept {
  return value.max_open_orders <= cap.max_open_orders &&
         at_most(value.max_reserved_reference_notional,
                 cap.max_reserved_reference_notional) &&
         at_most(value.max_gross_reference_exposure,
                 cap.max_gross_reference_exposure);
}

[[nodiscard]] std::expected<std::int64_t, RiskConfigError> parse_asset_key(
    std::string_view key) {
  if (key.empty() || (key.size() > 1U && key.front() == '0')) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.assets.*"));
  }
  std::int64_t asset = 0;
  const auto parsed =
      std::from_chars(key.data(), key.data() + key.size(), asset);
  if (parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size() ||
      asset < 0) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.assets.*"));
  }
  return asset;
}

[[nodiscard]] bool known_asset(std::int64_t asset,
                               std::span<const std::int64_t> known) noexcept {
  return known.empty() || std::find(known.begin(), known.end(), asset) != known.end();
}

[[nodiscard]] std::expected<Json, RiskConfigError> parse_unique_json(
    std::string_view document) {
  if (document.size() > kMaxPolicyBytes) {
    return std::unexpected(
        error(RiskConfigErrorCode::document_too_large, "$"));
  }
  UniqueObjectSax sax;
  const bool parsed = Json::sax_parse(document, &sax);
  if (!parsed || !sax.root().has_value()) {
    if (sax.failure().has_value()) {
      return std::unexpected(*sax.failure());
    }
    return std::unexpected(error(RiskConfigErrorCode::invalid_json, "$"));
  }
  return *sax.root();
}

}  // namespace

RiskPolicy::RiskPolicy(
    PolicyEpoch epoch, std::string policy_id, std::string account,
    PolicyNetwork network, PolicyMode mode, bool startup_kill_switch,
    std::uint32_t max_batch_orders,
    std::chrono::milliseconds max_account_state_age,
    std::chrono::milliseconds max_market_age,
    ReferenceSource reference_source, AggregateLimits global_limits,
    AggregateLimits account_limits, AggregateLimits principal_default_limits,
    std::vector<PrincipalLimits> principal_overrides,
    std::vector<AssetLimits> assets,
    std::optional<AdmissionRateLimits> admission_rate)
    : epoch_(epoch),
      policy_id_(std::move(policy_id)),
      account_(std::move(account)),
      network_(network),
      mode_(mode),
      startup_kill_switch_(startup_kill_switch),
      max_batch_orders_(max_batch_orders),
      max_account_state_age_(max_account_state_age),
      max_market_age_(max_market_age),
      reference_source_(reference_source),
      global_limits_(std::move(global_limits)),
      account_limits_(std::move(account_limits)),
      principal_default_limits_(std::move(principal_default_limits)),
      principal_overrides_(std::move(principal_overrides)),
      assets_(std::move(assets)),
      admission_rate_(std::move(admission_rate)) {}

PolicyEpoch RiskPolicy::epoch() const noexcept { return epoch_; }
std::uint32_t RiskPolicy::schema_version() const noexcept {
  return kSchemaVersion;
}
std::string_view RiskPolicy::policy_id() const noexcept { return policy_id_; }
std::string_view RiskPolicy::account() const noexcept { return account_; }
PolicyNetwork RiskPolicy::network() const noexcept { return network_; }
PolicyMode RiskPolicy::mode() const noexcept { return mode_; }
bool RiskPolicy::startup_kill_switch() const noexcept {
  return startup_kill_switch_;
}
std::uint32_t RiskPolicy::max_batch_orders() const noexcept {
  return max_batch_orders_;
}
std::chrono::milliseconds RiskPolicy::max_account_state_age() const noexcept {
  return max_account_state_age_;
}
std::chrono::milliseconds RiskPolicy::max_market_age() const noexcept {
  return max_market_age_;
}
ReferenceSource RiskPolicy::reference_source() const noexcept {
  return reference_source_;
}
const AggregateLimits& RiskPolicy::global_limits() const noexcept {
  return global_limits_;
}
const AggregateLimits& RiskPolicy::account_limits() const noexcept {
  return account_limits_;
}
const AggregateLimits& RiskPolicy::principal_default_limits() const noexcept {
  return principal_default_limits_;
}
std::span<const PrincipalLimits> RiskPolicy::principal_overrides() const noexcept {
  return principal_overrides_;
}
std::span<const AssetLimits> RiskPolicy::assets() const noexcept {
  return assets_;
}

const std::optional<AdmissionRateLimits>& RiskPolicy::admission_rate()
    const noexcept {
  return admission_rate_;
}

const AssetLimits* RiskPolicy::asset_limits(std::int64_t asset) const noexcept {
  const auto found = std::lower_bound(
      assets_.begin(), assets_.end(), asset,
      [](const AssetLimits& limits, std::int64_t candidate) {
        return limits.asset < candidate;
      });
  return found != assets_.end() && found->asset == asset ? &*found : nullptr;
}

const AggregateLimits& RiskPolicy::limits_for(
    const central::PrincipalId& principal_id) const noexcept {
  const auto found = std::lower_bound(
      principal_overrides_.begin(), principal_overrides_.end(), principal_id,
      [](const PrincipalLimits& limits, const central::PrincipalId& candidate) {
        return limits.principal_id < candidate;
      });
  if (found != principal_overrides_.end() &&
      found->principal_id == principal_id) {
    return found->limits;
  }
  return principal_default_limits_;
}

std::string_view risk_config_error_code(RiskConfigErrorCode code) noexcept {
  switch (code) {
    case RiskConfigErrorCode::invalid_json: return "risk_config_invalid_json";
    case RiskConfigErrorCode::document_too_large: return "risk_config_document_too_large";
    case RiskConfigErrorCode::file_open_failed: return "risk_config_file_open_failed";
    case RiskConfigErrorCode::file_not_regular: return "risk_config_file_not_regular";
    case RiskConfigErrorCode::file_owner_invalid: return "risk_config_file_owner_invalid";
    case RiskConfigErrorCode::file_permissions_invalid: return "risk_config_file_permissions_invalid";
    case RiskConfigErrorCode::file_read_failed: return "risk_config_file_read_failed";
    case RiskConfigErrorCode::unsupported_schema_version: return "risk_config_unsupported_schema_version";
    case RiskConfigErrorCode::missing_field: return "risk_config_missing_field";
    case RiskConfigErrorCode::unknown_field: return "risk_config_unknown_field";
    case RiskConfigErrorCode::duplicate_field: return "risk_config_duplicate_field";
    case RiskConfigErrorCode::invalid_type: return "risk_config_invalid_type";
    case RiskConfigErrorCode::invalid_value: return "risk_config_invalid_value";
    case RiskConfigErrorCode::account_mismatch: return "risk_config_account_mismatch";
    case RiskConfigErrorCode::network_mismatch: return "risk_config_network_mismatch";
    case RiskConfigErrorCode::production_requires_full: return "risk_config_production_requires_full";
    case RiskConfigErrorCode::production_requires_startup_kill: return "risk_config_production_requires_startup_kill";
    case RiskConfigErrorCode::asset_unknown: return "risk_config_asset_unknown";
    case RiskConfigErrorCode::duplicate_asset: return "risk_config_duplicate_asset";
    case RiskConfigErrorCode::duplicate_principal: return "risk_config_duplicate_principal";
    case RiskConfigErrorCode::decimal_invalid: return "risk_config_decimal_invalid";
    case RiskConfigErrorCode::cross_limit_invalid: return "risk_config_cross_limit_invalid";
    case RiskConfigErrorCode::epoch_exhausted: return "risk_config_epoch_exhausted";
  }
  return "risk_config_invalid_value";
}

RiskPolicyResult parse_and_validate_risk_policy(
    std::string_view document, const PolicyValidationContext& context,
    PolicyEpoch epoch) {
  if (epoch == 0U) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.policy_epoch"));
  }
  auto parsed = parse_unique_json(document);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  const Json& root = *parsed;
  static constexpr std::string_view root_fields[] = {
      "schema_version", "policy_id", "account", "network", "mode",
      "startup_kill_switch", "max_batch_orders",
      "max_account_state_age_ms", "max_market_age_ms", "reference_source",
      "limits", "assets"};
  static constexpr std::string_view root_optional[] = {"rate"};
  if (const auto field_error =
          require_fields_allowing(root, root_fields, root_optional, "$")) {
    return std::unexpected(*field_error);
  }

  auto schema = unsigned_field(root, "schema_version", "$", 0U,
                               std::numeric_limits<std::uint32_t>::max());
  if (!schema) {
    return std::unexpected(schema.error());
  }
  if (*schema != kSchemaVersion) {
    return std::unexpected(error(RiskConfigErrorCode::unsupported_schema_version,
                                 "$.schema_version"));
  }
  auto policy_id = string_field(root, "policy_id", "$", kMaxPolicyIdBytes);
  if (!policy_id) {
    return std::unexpected(policy_id.error());
  }
  auto account = string_field(root, "account", "$", kMaxAccountBytes);
  if (!account) {
    return std::unexpected(account.error());
  }
  if (*account != context.expected_account) {
    return std::unexpected(
        error(RiskConfigErrorCode::account_mismatch, "$.account"));
  }

  auto network_text = string_field(root, "network", "$", 16U);
  if (!network_text) {
    return std::unexpected(network_text.error());
  }
  PolicyNetwork network;
  if (*network_text == "mainnet") {
    network = PolicyNetwork::mainnet;
  } else if (*network_text == "testnet") {
    network = PolicyNetwork::testnet;
  } else {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.network"));
  }
  if (network != context.expected_network) {
    return std::unexpected(
        error(RiskConfigErrorCode::network_mismatch, "$.network"));
  }

  auto mode_text = string_field(root, "mode", "$", 16U);
  if (!mode_text) {
    return std::unexpected(mode_text.error());
  }
  PolicyMode mode;
  if (*mode_text == "full") {
    mode = PolicyMode::full;
  } else if (*mode_text == "static_only") {
    mode = PolicyMode::static_only;
  } else {
    return std::unexpected(error(RiskConfigErrorCode::invalid_value, "$.mode"));
  }
  if (context.production && mode != PolicyMode::full) {
    return std::unexpected(error(RiskConfigErrorCode::production_requires_full,
                                 "$.mode"));
  }

  auto startup_kill = bool_field(root, "startup_kill_switch", "$" );
  if (!startup_kill) {
    return std::unexpected(startup_kill.error());
  }
  if (context.production && !*startup_kill) {
    return std::unexpected(error(
        RiskConfigErrorCode::production_requires_startup_kill,
        "$.startup_kill_switch"));
  }
  auto batch = unsigned_field(root, "max_batch_orders", "$", 1U, 50U);
  if (!batch) {
    return std::unexpected(batch.error());
  }
  auto account_age = unsigned_field(root, "max_account_state_age_ms", "$",
                                    kMinAgeMs, kMaxAgeMs);
  if (!account_age) {
    return std::unexpected(account_age.error());
  }
  auto market_age = unsigned_field(root, "max_market_age_ms", "$", kMinAgeMs,
                                   kMaxAgeMs);
  if (!market_age) {
    return std::unexpected(market_age.error());
  }
  auto source_text = string_field(root, "reference_source", "$", 16U);
  if (!source_text) {
    return std::unexpected(source_text.error());
  }
  if (*source_text != "oracle") {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.reference_source"));
  }

  const Json& limits = root.at("limits");
  static constexpr std::string_view limits_fields[] = {
      "global", "account", "principal_default", "principal_overrides"};
  if (const auto field_error = require_fields(limits, limits_fields, "$.limits")) {
    return std::unexpected(*field_error);
  }
  auto global = parse_aggregate_limits(limits.at("global"), "$.limits.global");
  if (!global) {
    return std::unexpected(global.error());
  }
  auto account_limits =
      parse_aggregate_limits(limits.at("account"), "$.limits.account");
  if (!account_limits) {
    return std::unexpected(account_limits.error());
  }
  auto principal_default = parse_aggregate_limits(
      limits.at("principal_default"), "$.limits.principal_default");
  if (!principal_default) {
    return std::unexpected(principal_default.error());
  }
  const Json& overrides = limits.at("principal_overrides");
  if (!overrides.is_object()) {
    return std::unexpected(error(RiskConfigErrorCode::invalid_type,
                                 "$.limits.principal_overrides"));
  }

  std::vector<PrincipalLimits> principal_overrides;
  principal_overrides.reserve(overrides.size());
  for (auto member = overrides.begin(); member != overrides.end(); ++member) {
    auto principal = central::PrincipalId::parse(member.key());
    if (!principal) {
      return std::unexpected(error(RiskConfigErrorCode::invalid_value,
                                   "$.limits.principal_overrides.*"));
    }
    auto override_limits = parse_aggregate_limits(
        member.value(), "$.limits.principal_overrides.*");
    if (!override_limits) {
      return std::unexpected(override_limits.error());
    }
    if (!aggregate_at_most(*override_limits, *account_limits) ||
        !aggregate_at_most(*override_limits, *global)) {
      return std::unexpected(error(RiskConfigErrorCode::cross_limit_invalid,
                                   "$.limits.principal_overrides.*"));
    }
    principal_overrides.push_back(
        PrincipalLimits{std::move(*principal), *override_limits});
  }
  std::sort(principal_overrides.begin(), principal_overrides.end(),
            [](const PrincipalLimits& left, const PrincipalLimits& right) {
              return left.principal_id < right.principal_id;
            });
  if (std::adjacent_find(
          principal_overrides.begin(), principal_overrides.end(),
          [](const PrincipalLimits& left, const PrincipalLimits& right) {
            return left.principal_id == right.principal_id;
          }) != principal_overrides.end()) {
    return std::unexpected(error(RiskConfigErrorCode::duplicate_principal,
                                 "$.limits.principal_overrides.*"));
  }

  const Json& assets_json = root.at("assets");
  if (!assets_json.is_object()) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_type, "$.assets"));
  }
  if (assets_json.empty()) {
    return std::unexpected(
        error(RiskConfigErrorCode::missing_field, "$.assets.*"));
  }
  static constexpr std::string_view asset_fields[] = {
      "max_order_size", "max_order_notional", "max_abs_position",
      "max_abs_exposure", "max_buy_deviation_bps",
      "max_sell_deviation_bps"};
  std::vector<AssetLimits> assets;
  assets.reserve(assets_json.size());
  for (auto member = assets_json.begin(); member != assets_json.end(); ++member) {
    auto asset = parse_asset_key(member.key());
    if (!asset) {
      return std::unexpected(asset.error());
    }
    if (!known_asset(*asset, context.known_assets)) {
      return std::unexpected(
          error(RiskConfigErrorCode::asset_unknown, "$.assets.*"));
    }
    const Json& asset_json = member.value();
    if (const auto field_error =
            require_fields(asset_json, asset_fields, "$.assets.*")) {
      return std::unexpected(*field_error);
    }
    auto max_size = decimal_field(asset_json, "max_order_size", "$.assets.*");
    auto max_notional =
        decimal_field(asset_json, "max_order_notional", "$.assets.*");
    auto max_position =
        decimal_field(asset_json, "max_abs_position", "$.assets.*");
    auto max_exposure =
        decimal_field(asset_json, "max_abs_exposure", "$.assets.*");
    if (!max_size) return std::unexpected(max_size.error());
    if (!max_notional) return std::unexpected(max_notional.error());
    if (!max_position) return std::unexpected(max_position.error());
    if (!max_exposure) return std::unexpected(max_exposure.error());
    auto buy_bps = unsigned_field(asset_json, "max_buy_deviation_bps",
                                  "$.assets.*", 1U, 2000U);
    auto sell_bps = unsigned_field(asset_json, "max_sell_deviation_bps",
                                   "$.assets.*", 1U, 2000U);
    if (!buy_bps) return std::unexpected(buy_bps.error());
    if (!sell_bps) return std::unexpected(sell_bps.error());

    if (!at_most(*max_notional,
                 principal_default->max_reserved_reference_notional) ||
        !at_most(*max_notional,
                 account_limits->max_reserved_reference_notional) ||
        !at_most(*max_notional, global->max_reserved_reference_notional)) {
      return std::unexpected(error(RiskConfigErrorCode::cross_limit_invalid,
                                   "$.assets.*.max_order_notional"));
    }
    if (!at_most(*max_exposure,
                 account_limits->max_gross_reference_exposure) ||
        !at_most(*max_exposure, global->max_gross_reference_exposure)) {
      return std::unexpected(error(RiskConfigErrorCode::cross_limit_invalid,
                                   "$.assets.*.max_abs_exposure"));
    }
    assets.push_back(AssetLimits{
        *asset, *max_size, *max_notional, *max_position, *max_exposure,
        static_cast<std::uint16_t>(*buy_bps),
        static_cast<std::uint16_t>(*sell_bps)});
  }
  std::sort(assets.begin(), assets.end(),
            [](const AssetLimits& left, const AssetLimits& right) {
              return left.asset < right.asset;
            });
  if (std::adjacent_find(assets.begin(), assets.end(),
                         [](const AssetLimits& left, const AssetLimits& right) {
                           return left.asset == right.asset;
                         }) != assets.end()) {
    return std::unexpected(
        error(RiskConfigErrorCode::duplicate_asset, "$.assets.*"));
  }

  std::optional<AdmissionRateLimits> admission_rate;
  if (root.contains("rate")) {
    auto parsed_rate = parse_rate(root.at("rate"), "$.rate");
    if (!parsed_rate) return std::unexpected(parsed_rate.error());
    admission_rate = *parsed_rate;
  }

  return std::shared_ptr<const RiskPolicy>(new RiskPolicy(
      epoch, std::move(*policy_id), std::move(*account), network, mode,
      *startup_kill, static_cast<std::uint32_t>(*batch),
      std::chrono::milliseconds(*account_age),
      std::chrono::milliseconds(*market_age), ReferenceSource::oracle, *global,
      *account_limits, *principal_default, std::move(principal_overrides),
      std::move(assets), std::move(admission_rate)));
}

std::expected<std::optional<AdmissionRateLimits>, RiskConfigError>
peek_admission_rate_limits(std::string_view document) {
  auto parsed = parse_unique_json(document);
  if (!parsed) return std::unexpected(parsed.error());
  const Json& root = *parsed;
  if (!root.is_object()) {
    return std::unexpected(error(RiskConfigErrorCode::invalid_type, "$"));
  }
  if (!root.contains("rate")) {
    return std::optional<AdmissionRateLimits>{};
  }
  auto rate = parse_rate(root.at("rate"), "$.rate");
  if (!rate) return std::unexpected(rate.error());
  return std::optional<AdmissionRateLimits>{*rate};
}

RiskPolicyResult load_and_validate_risk_policy(
    const std::filesystem::path& path,
    const PolicyValidationContext& context, PolicyEpoch epoch) {
  const int descriptor =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_open_failed, "$file"));
  }
  struct DescriptorCloser {
    int descriptor;
    ~DescriptorCloser() { ::close(descriptor); }
  } closer{descriptor};

  struct stat status {};
  if (::fstat(descriptor, &status) != 0) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_read_failed, "$file"));
  }
  if (!S_ISREG(status.st_mode)) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_not_regular, "$file"));
  }
  if (status.st_uid != 0U) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_owner_invalid, "$file"));
  }
  if ((status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_permissions_invalid, "$file"));
  }
  if (status.st_size < 0 ||
      static_cast<std::uintmax_t>(status.st_size) > kMaxPolicyBytes) {
    return std::unexpected(
        error(RiskConfigErrorCode::document_too_large, "$file"));
  }

  std::string document;
  document.resize(static_cast<std::size_t>(status.st_size));
  std::size_t offset = 0;
  while (offset < document.size()) {
    const ssize_t count =
        ::read(descriptor, document.data() + offset, document.size() - offset);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return std::unexpected(
          error(RiskConfigErrorCode::file_read_failed, "$file"));
    }
    offset += static_cast<std::size_t>(count);
  }
  char extra = '\0';
  const ssize_t extra_count = ::read(descriptor, &extra, 1U);
  if (extra_count != 0) {
    return std::unexpected(
        error(RiskConfigErrorCode::file_read_failed, "$file"));
  }
  return parse_and_validate_risk_policy(document, context, epoch);
}

std::shared_ptr<const RiskPolicy> RiskPolicyPublisher::snapshot() const noexcept {
  return current_.load(std::memory_order_acquire);
}

std::expected<PolicyEpoch, RiskConfigError>
RiskPolicyPublisher::next_epoch_locked() const {
  const auto current = current_.load(std::memory_order_relaxed);
  if (current && current->epoch() == std::numeric_limits<PolicyEpoch>::max()) {
    return std::unexpected(
        error(RiskConfigErrorCode::epoch_exhausted, "$.policy_epoch"));
  }
  return current ? current->epoch() + 1U : 1U;
}

RiskPolicyResult RiskPolicyPublisher::publish_json(
    std::string_view document, const PolicyValidationContext& context) {
  std::lock_guard lock(publication_mutex_);
  if (production_binding_.has_value() &&
      *production_binding_ != context.production) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.deployment"));
  }
  auto epoch = next_epoch_locked();
  if (!epoch) {
    return std::unexpected(epoch.error());
  }
  auto candidate = parse_and_validate_risk_policy(document, context, *epoch);
  if (!candidate) {
    return std::unexpected(candidate.error());
  }
  const auto active = current_.load(std::memory_order_relaxed);
  if (active && active->account() != (*candidate)->account()) {
    return std::unexpected(
        error(RiskConfigErrorCode::account_mismatch, "$.account"));
  }
  if (active && active->network() != (*candidate)->network()) {
    return std::unexpected(
        error(RiskConfigErrorCode::network_mismatch, "$.network"));
  }
  if (!production_binding_.has_value()) {
    production_binding_ = context.production;
  }
  current_.store(*candidate, std::memory_order_release);
  return *candidate;
}

RiskPolicyResult RiskPolicyPublisher::publish_file(
    const std::filesystem::path& path,
    const PolicyValidationContext& context) {
  std::lock_guard lock(publication_mutex_);
  if (production_binding_.has_value() &&
      *production_binding_ != context.production) {
    return std::unexpected(
        error(RiskConfigErrorCode::invalid_value, "$.deployment"));
  }
  auto epoch = next_epoch_locked();
  if (!epoch) {
    return std::unexpected(epoch.error());
  }
  auto candidate = load_and_validate_risk_policy(path, context, *epoch);
  if (!candidate) {
    return std::unexpected(candidate.error());
  }
  const auto active = current_.load(std::memory_order_relaxed);
  if (active && active->account() != (*candidate)->account()) {
    return std::unexpected(
        error(RiskConfigErrorCode::account_mismatch, "$.account"));
  }
  if (active && active->network() != (*candidate)->network()) {
    return std::unexpected(
        error(RiskConfigErrorCode::network_mismatch, "$.network"));
  }
  if (!production_binding_.has_value()) {
    production_binding_ = context.production;
  }
  current_.store(*candidate, std::memory_order_release);
  return *candidate;
}

}  // namespace hyperliquid::risk
