#pragma once

#include "authenticated_connection.hpp"
#include "risk_decimal.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hyperliquid::risk {

using PolicyEpoch = std::uint64_t;

enum class PolicyMode {
  static_only,
  full,
};

enum class PolicyNetwork {
  mainnet,
  testnet,
};

enum class ReferenceSource {
  oracle,
};

struct AggregateLimits {
  std::uint32_t max_open_orders;
  Decimal18 max_reserved_reference_notional;
  Decimal18 max_gross_reference_exposure;

  friend bool operator==(const AggregateLimits&, const AggregateLimits&) =
      default;
};

struct PrincipalLimits {
  central::PrincipalId principal_id;
  AggregateLimits limits;

  friend bool operator==(const PrincipalLimits&, const PrincipalLimits&) =
      default;
};

struct AssetLimits {
  std::int64_t asset;
  Decimal18 max_order_size;
  Decimal18 max_order_notional;
  Decimal18 max_abs_position;
  Decimal18 max_abs_exposure;
  std::uint16_t max_buy_deviation_bps;
  std::uint16_t max_sell_deviation_bps;

  friend bool operator==(const AssetLimits&, const AssetLimits&) = default;
};

// Optional admission rate embedded in the risk document. When present, the
// runtime applies these values unless HL_RATE_LIMIT / HL_BURST override them.
struct AdmissionRateLimits {
  double limit{100.0};
  double burst{20.0};

  friend bool operator==(const AdmissionRateLimits&,
                         const AdmissionRateLimits&) = default;
};

enum class RiskConfigErrorCode {
  invalid_json,
  document_too_large,
  file_open_failed,
  file_not_regular,
  file_owner_invalid,
  file_permissions_invalid,
  file_read_failed,
  unsupported_schema_version,
  missing_field,
  unknown_field,
  duplicate_field,
  invalid_type,
  invalid_value,
  account_mismatch,
  network_mismatch,
  production_requires_full,
  production_requires_startup_kill,
  asset_unknown,
  duplicate_asset,
  duplicate_principal,
  decimal_invalid,
  cross_limit_invalid,
  epoch_exhausted,
};

// path is a schema path made only from fixed field names. Dynamic asset,
// principal, and unknown keys are represented by '*'; raw JSON values and
// attacker-controlled keys never enter validation diagnostics.
struct RiskConfigError {
  RiskConfigErrorCode code;
  std::string path;

  friend bool operator==(const RiskConfigError&, const RiskConfigError&) =
      default;
};

[[nodiscard]] std::string_view risk_config_error_code(
    RiskConfigErrorCode code) noexcept;
// A RiskPolicy can only be constructed by the all-or-nothing validator. Its
// value is thereafter exposed through const accessors and published as
// shared_ptr<const RiskPolicy>, so readers cannot observe a partial reload.
class RiskPolicy final {
 public:
  [[nodiscard]] PolicyEpoch epoch() const noexcept;
  [[nodiscard]] std::uint32_t schema_version() const noexcept;
  [[nodiscard]] std::string_view policy_id() const noexcept;
  [[nodiscard]] std::string_view account() const noexcept;
  [[nodiscard]] PolicyNetwork network() const noexcept;
  [[nodiscard]] PolicyMode mode() const noexcept;
  [[nodiscard]] bool startup_kill_switch() const noexcept;
  [[nodiscard]] std::uint32_t max_batch_orders() const noexcept;
  [[nodiscard]] std::chrono::milliseconds max_account_state_age() const
      noexcept;
  [[nodiscard]] std::chrono::milliseconds max_market_age() const noexcept;
  [[nodiscard]] ReferenceSource reference_source() const noexcept;
  [[nodiscard]] const AggregateLimits& global_limits() const noexcept;
  [[nodiscard]] const AggregateLimits& account_limits() const noexcept;
  [[nodiscard]] const AggregateLimits& principal_default_limits() const
      noexcept;
  [[nodiscard]] std::span<const PrincipalLimits> principal_overrides() const
      noexcept;
  [[nodiscard]] std::span<const AssetLimits> assets() const noexcept;
  [[nodiscard]] const std::optional<AdmissionRateLimits>& admission_rate()
      const noexcept;

  // Missing assets are denied: there is deliberately no permissive default.
  [[nodiscard]] const AssetLimits* asset_limits(
      std::int64_t asset) const noexcept;
  [[nodiscard]] const AggregateLimits& limits_for(
      const central::PrincipalId& principal_id) const noexcept;

 private:
  friend std::expected<std::shared_ptr<const RiskPolicy>, struct RiskConfigError>
  parse_and_validate_risk_policy(std::string_view,
                                 const struct PolicyValidationContext&,
                                 PolicyEpoch);

  RiskPolicy(PolicyEpoch epoch, std::string policy_id, std::string account,
             PolicyNetwork network, PolicyMode mode, bool startup_kill_switch,
             std::uint32_t max_batch_orders,
             std::chrono::milliseconds max_account_state_age,
             std::chrono::milliseconds max_market_age,
             ReferenceSource reference_source, AggregateLimits global_limits,
             AggregateLimits account_limits,
             AggregateLimits principal_default_limits,
             std::vector<PrincipalLimits> principal_overrides,
             std::vector<AssetLimits> assets,
             std::optional<AdmissionRateLimits> admission_rate);

  PolicyEpoch epoch_;
  std::string policy_id_;
  std::string account_;
  PolicyNetwork network_;
  PolicyMode mode_;
  bool startup_kill_switch_;
  std::uint32_t max_batch_orders_;
  std::chrono::milliseconds max_account_state_age_;
  std::chrono::milliseconds max_market_age_;
  ReferenceSource reference_source_;
  AggregateLimits global_limits_;
  AggregateLimits account_limits_;
  AggregateLimits principal_default_limits_;
  std::vector<PrincipalLimits> principal_overrides_;
  std::vector<AssetLimits> assets_;
  std::optional<AdmissionRateLimits> admission_rate_;
};


struct PolicyValidationContext {
  std::string_view expected_account;
  PolicyNetwork expected_network;
  bool production{false};
  // When non-empty, every configured numeric asset must occur in this static
  // exchange-metadata set. An empty span is useful before metadata is injected
  // and does not turn missing policy assets into allowed assets.
  std::span<const std::int64_t> known_assets;
};

using RiskPolicyResult =
    std::expected<std::shared_ptr<const RiskPolicy>, RiskConfigError>;

[[nodiscard]] RiskPolicyResult parse_and_validate_risk_policy(
    std::string_view document, const PolicyValidationContext& context,
    PolicyEpoch epoch);

// Opens without following symlinks and requires a regular root-owned file that
// is not group- or world-writable. The checked descriptor is the descriptor
// read, preventing a permission-check/read race.
[[nodiscard]] RiskPolicyResult load_and_validate_risk_policy(
    const std::filesystem::path& path,
    const PolicyValidationContext& context, PolicyEpoch epoch);

// Reads only the optional root ``rate`` object. Missing rate is success with
// nullopt; malformed/invalid rate fails closed. Used by runtime Config load so
// HL_RATE_* can override policy values before admission controllers start.
[[nodiscard]] std::expected<std::optional<AdmissionRateLimits>, RiskConfigError>
peek_admission_rate_limits(std::string_view document);

class RiskPolicyPublisher final {
 public:
  RiskPolicyPublisher() = default;
  RiskPolicyPublisher(const RiskPolicyPublisher&) = delete;
  RiskPolicyPublisher& operator=(const RiskPolicyPublisher&) = delete;

  [[nodiscard]] std::shared_ptr<const RiskPolicy> snapshot() const noexcept;
  [[nodiscard]] RiskPolicyResult publish_json(
      std::string_view document, const PolicyValidationContext& context);
  [[nodiscard]] RiskPolicyResult publish_file(
      const std::filesystem::path& path,
      const PolicyValidationContext& context);

 private:
  [[nodiscard]] std::expected<PolicyEpoch, RiskConfigError> next_epoch_locked()
      const;

  mutable std::mutex publication_mutex_;
  std::atomic<std::shared_ptr<const RiskPolicy>> current_;
  std::optional<bool> production_binding_;
};

}  // namespace hyperliquid::risk
