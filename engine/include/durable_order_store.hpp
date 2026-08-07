#pragma once

#include "authenticated_connection.hpp"
#include "fence_token.hpp"
#include "hyperliquid.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyperliquid {

inline constexpr std::size_t durable_identifier_max_size = 128;
inline constexpr std::size_t sha256_digest_size = 32;

enum class DurableIdentifierError : std::uint8_t {
  empty,
  too_long,
  invalid_utf8,
  control_character,
};

namespace detail {

[[nodiscard]] constexpr bool valid_durable_identifier(
    std::string_view value) noexcept {
  if (value.empty() || value.size() > durable_identifier_max_size) return false;
  for (std::size_t offset = 0; offset < value.size();) {
    const auto first = static_cast<unsigned char>(value[offset]);
    std::uint32_t code_point{};
    std::size_t width{};
    if (first <= 0x7fU) {
      code_point = first;
      width = 1;
    } else if (first >= 0xc2U && first <= 0xdfU) {
      code_point = first & 0x1fU;
      width = 2;
    } else if (first >= 0xe0U && first <= 0xefU) {
      code_point = first & 0x0fU;
      width = 3;
    } else if (first >= 0xf0U && first <= 0xf4U) {
      code_point = first & 0x07U;
      width = 4;
    } else {
      return false;
    }
    if (offset + width > value.size()) return false;
    for (std::size_t continuation = 1; continuation < width; ++continuation) {
      const auto byte = static_cast<unsigned char>(value[offset + continuation]);
      if ((byte & 0xc0U) != 0x80U) return false;
      code_point = (code_point << 6U) | (byte & 0x3fU);
    }
    if ((width == 2 && code_point < 0x80U) ||
        (width == 3 && code_point < 0x800U) ||
        (width == 4 && code_point < 0x10000U) || code_point > 0x10ffffU ||
        (code_point >= 0xd800U && code_point <= 0xdfffU)) {
      return false;
    }
    if (code_point <= 0x1fU || (code_point >= 0x7fU && code_point <= 0x9fU)) {
      return false;
    }
    offset += width;
  }
  return true;
}

template <typename Tag>
class DurableIdentifier final {
 public:
  static constexpr std::size_t max_size = durable_identifier_max_size;

  [[nodiscard]] static std::expected<DurableIdentifier, DurableIdentifierError>
  parse(std::string_view value) {
    if (value.empty()) return std::unexpected(DurableIdentifierError::empty);
    if (value.size() > max_size)
      return std::unexpected(DurableIdentifierError::too_long);
    if (!valid_durable_identifier(value)) {
      bool has_control = false;
      for (const char raw : value) {
        const auto byte = static_cast<unsigned char>(raw);
        if (byte <= 0x1fU || byte == 0x7fU) {
          has_control = true;
          break;
        }
      }
      return std::unexpected(has_control
                                 ? DurableIdentifierError::control_character
                                 : DurableIdentifierError::invalid_utf8);
    }
    return DurableIdentifier{std::string{value}};
  }

  [[nodiscard]] std::string_view value() const noexcept { return value_; }
  [[nodiscard]] std::size_t size() const noexcept { return value_.size(); }

  friend bool operator==(const DurableIdentifier&,
                         const DurableIdentifier&) = default;
  friend auto operator<=>(const DurableIdentifier&,
                          const DurableIdentifier&) = default;

 private:
  explicit DurableIdentifier(std::string value) : value_(std::move(value)) {}
  std::string value_;
};

struct RequestIdTag;
struct ClientOrderIdTag;
struct NetworkIdTag;
struct RiskReservationIdTag;
struct ExchangeOrderIdTag;

}  // namespace detail

using RequestId = detail::DurableIdentifier<detail::RequestIdTag>;
using ClientOrderId = detail::DurableIdentifier<detail::ClientOrderIdTag>;
using NetworkId = detail::DurableIdentifier<detail::NetworkIdTag>;
using RiskReservationId =
    detail::DurableIdentifier<detail::RiskReservationIdTag>;
using ExchangeOrderId = detail::DurableIdentifier<detail::ExchangeOrderIdTag>;

class Sha256Digest final {
 public:
  using Bytes = std::array<std::byte, sha256_digest_size>;
  explicit constexpr Sha256Digest(Bytes bytes) noexcept : bytes_(bytes) {}
  [[nodiscard]] constexpr std::span<const std::byte, sha256_digest_size> bytes()
      const noexcept {
    return bytes_;
  }
  friend bool operator==(const Sha256Digest&, const Sha256Digest&) = default;
  friend auto operator<=>(const Sha256Digest&, const Sha256Digest&) = default;

 private:
  Bytes bytes_;
};

struct AccountBinding {
  NetworkId network;
  Sha256Digest signer_account_fingerprint;
  friend bool operator==(const AccountBinding&, const AccountBinding&) = default;
};

struct RequestKey {
  central::PrincipalId principal_id;
  RequestId request_id;
  friend bool operator==(const RequestKey&, const RequestKey&) = default;
  friend auto operator<=>(const RequestKey&, const RequestKey&) = default;
};

struct ClientOrderKey {
  central::PrincipalId principal_id;
  ClientOrderId client_order_id;
  friend bool operator==(const ClientOrderKey&, const ClientOrderKey&) = default;
  friend auto operator<=>(const ClientOrderKey&, const ClientOrderKey&) = default;
};

enum class Operation : std::uint8_t { place_order, cancel_order };

enum class DurableRequestStatus : std::uint8_t {
  reserved,
  risk_approved,
  retryable_pre_submit,
  submit_armed,
  uncertain,
  accepted,
  upstream_rejected,
  risk_rejected,
  invalid_rejected,
};

enum class DurableClientOrderStatus : std::uint8_t {
  reserved,
  risk_approved,
  submit_armed,
  uncertain,
  open,
  rejected,
  canceled,
  filled,
};

enum class RiskDisposition : std::uint8_t {
  reserved,
  submission_unknown,
  open,
  released,
};

enum class RiskDecision : std::uint8_t { approved, rejected };

struct RiskReservationRecord {
  RiskReservationId reservation_id;
  std::uint64_t policy_epoch;
  std::uint64_t snapshot_version;
  RiskDisposition disposition;
  friend bool operator==(const RiskReservationRecord&,
                         const RiskReservationRecord&) = default;
};

// Approval requires reservation and no rejection; rejection requires the
// canonical replayable local outcome and no reservation. T2 validates the sum.
struct RiskDecisionRecord {
  RiskDecision decision;
  std::optional<RiskReservationRecord> reservation;
  std::optional<NormalizedOrderOutcome> rejection;
  friend bool operator==(const RiskDecisionRecord&,
                         const RiskDecisionRecord&) = default;
};

struct RequestRecord {
  RequestKey key;
  ClientOrderKey client_order;
  Operation operation;
  Sha256Digest request_fingerprint;
  DurableRequestStatus status;
  central::FenceToken fence;
  std::optional<RiskReservationRecord> risk;
  std::optional<Sha256Digest> action_hash;
  std::optional<std::uint64_t> nonce;
  std::optional<std::uint32_t> attempt_no;
  std::optional<std::int64_t> submit_armed_at_ms;
  std::optional<PersistedOrderOutcome> outcome;
  friend bool operator==(const RequestRecord&, const RequestRecord&) = default;
};

struct ClientOrderRecord {
  ClientOrderKey key;
  RequestKey first_request;
  RequestKey last_request;
  Sha256Digest first_request_fingerprint;
  DurableClientOrderStatus status;
  std::optional<ExchangeOrderId> exchange_order_id;
  friend bool operator==(const ClientOrderRecord&,
                         const ClientOrderRecord&) = default;
};

enum class StoreErrorCode : std::uint8_t {
  busy,
  io,
  full,
  corrupt,
  account_mismatch,
  stale_fence,
  invalid_transition,
  invalid_record,
  divergent_outcome,
  unavailable,
};

enum class TransactionBoundary : std::uint8_t {
  reserve,
  risk,
  arm,
  terminal_commit,
  recovery_claim,
  recovery_commit,
  epoch_install,
};

struct StoreError {
  StoreErrorCode code;
  TransactionBoundary boundary;
  friend bool operator==(const StoreError&, const StoreError&) = default;
};

template <typename T>
using StoreResult = std::expected<T, StoreError>;

enum class ReserveCode : std::uint8_t {
  reserved,
  replay,
  in_progress,
  uncertain,
  idempotency_conflict,
  client_order_exists,
  ownership_conflict,
  cancel_target_missing,
  invalid_identifier,
  store_unavailable,
};

enum class OwnershipCode : std::uint8_t {
  created,
  owned_by_request_principal,
  target_missing,
  ownership_conflict,
};
// These are the only terminal outcomes T1 may select when ownership checks
// reject a previously unseen request. The store validates each canonical
// outcome's request/client-order/principal correlation before opening the
// transaction; it never synthesizes response-state outcomes.
struct ReserveRejectionOutcomes {
  NormalizedOrderOutcome client_order_exists;
  NormalizedOrderOutcome ownership_conflict;
  NormalizedOrderOutcome cancel_target_missing;
};


struct ReserveCommand {
  RequestKey request;
  ClientOrderKey client_order;
  Operation operation;
  Sha256Digest request_fingerprint;
  ReserveRejectionOutcomes rejection_outcomes;
};

struct ReserveResult {
  ReserveCode code;
  OwnershipCode ownership;
  std::optional<RequestRecord> request;
  std::optional<ClientOrderRecord> client_order;
  std::optional<PersistedOrderOutcome> replay;
};

enum class LookupCode : std::uint8_t {
  absent,
  replay,
  in_progress,
  uncertain,
  idempotency_conflict,
};

struct LookupResult {
  LookupCode code;
  std::optional<RequestRecord> request;
  std::optional<PersistedOrderOutcome> replay;
};

enum class MutationCode : std::uint8_t { committed, idempotent_replay };
struct MutationResult {
  MutationCode code;
  RequestRecord current;
  std::optional<PersistedOrderOutcome> replay;
};

class DurableOrderStore;

class SubmissionToken final {
 public:
  SubmissionToken(const SubmissionToken&) = delete;
  SubmissionToken& operator=(const SubmissionToken&) = delete;
  SubmissionToken(SubmissionToken&& other) noexcept
      : account_(std::move(other.account_)),
        request_(std::move(other.request_)),
        attempt_no_(other.attempt_no_),
        fence_(other.fence_),
        unconsumed_(std::exchange(other.unconsumed_, false)) {}
  SubmissionToken& operator=(SubmissionToken&& other) noexcept {
    if (this == &other) return *this;
    account_ = std::move(other.account_);
    request_ = std::move(other.request_);
    attempt_no_ = other.attempt_no_;
    fence_ = other.fence_;
    unconsumed_ = std::exchange(other.unconsumed_, false);
    return *this;
  }
  [[nodiscard]] const AccountBinding& account() const noexcept {
    return account_;
  }
  [[nodiscard]] const RequestKey& request() const noexcept { return request_; }
  [[nodiscard]] std::uint32_t attempt_no() const noexcept { return attempt_no_; }
  [[nodiscard]] const central::FenceToken& fence() const noexcept {
    return fence_;
  }
  [[nodiscard]] bool unconsumed() const noexcept { return unconsumed_; }
  [[nodiscard]] bool consume() noexcept {
    return std::exchange(unconsumed_, false);
  }

 private:
  friend class DurableOrderStore;
  SubmissionToken(AccountBinding account, RequestKey request,
                  std::uint32_t attempt_no, central::FenceToken fence) noexcept
      : account_(std::move(account)),
        request_(std::move(request)),
        attempt_no_(attempt_no),
        fence_(fence) {}
  AccountBinding account_;
  RequestKey request_;
  std::uint32_t attempt_no_;
  central::FenceToken fence_;
  bool unconsumed_{true};
};

enum class ArmCode : std::uint8_t { armed, already_armed, terminal };
struct ArmResult {
  ArmCode code;
  RequestRecord current;
  std::optional<SubmissionToken> token;
};

enum class EvidenceSource : std::uint8_t {
  startup_open_orders,
  startup_order_history,
  runtime_query,
  operator_resolution,
};

struct ReconciliationEvidence {
  EvidenceSource source;
  std::int64_t observed_at_ms;
  Sha256Digest evidence_hash;
  friend bool operator==(const ReconciliationEvidence&,
                         const ReconciliationEvidence&) = default;
};

struct RecoveryRecord {
  RequestKey request;
  ClientOrderKey client_order;
  DurableRequestStatus status;
  Operation operation;
  Sha256Digest request_fingerprint;
  central::FenceToken fence;
  std::optional<Sha256Digest> action_hash;
  std::optional<std::uint32_t> attempt_no;
  std::optional<std::int64_t> submitted_at_ms;
  std::optional<std::int64_t> next_reconcile_at_ms;
  std::uint32_t reconcile_attempts;
  std::optional<PersistedOrderOutcome> outcome;
};

struct RecoveryPosition {
  DurableRequestStatus status;
  std::optional<std::int64_t> next_reconcile_at_ms;
  RequestKey request;
  friend bool operator==(const RecoveryPosition&, const RecoveryPosition&) =
      default;
};
struct RecoveryCursor { std::optional<RecoveryPosition> after; };
struct RecoveryPage {
  std::vector<RecoveryRecord> records;
  std::optional<RecoveryCursor> next;
};

enum class ClaimCode : std::uint8_t { claimed, not_due, already_claimed };
struct ClaimResult {
  ClaimCode code;
  RecoveryRecord current;
};

enum class OutcomeCommitCode : std::uint8_t {
  committed,
  idempotent_replay,
};
struct OutcomeCommitResult {
  OutcomeCommitCode code;
  PersistedOrderOutcome outcome;
};

struct StoreHealth {
  bool writer_lock_held;
  bool account_binding_valid;
  bool epoch_ledger_valid;
  bool schema_valid;
  bool writable;
  std::optional<central::FenceToken> current_fence;
  std::size_t unresolved_recovery_records;
  std::optional<StoreErrorCode> failure;
};

// Separate account-bound durable artifact, excluded from all application DB
// backups. advance_epoch fsyncs it and its parent and returns an epoch strictly
// greater than both its old value and observed_database_epoch.
class DurableEpochLedger {
 public:
  virtual ~DurableEpochLedger() = default;
  [[nodiscard]] virtual StoreResult<std::uint64_t> advance_epoch(
      const AccountBinding& account,
      std::optional<std::uint64_t> observed_database_epoch) = 0;
};

class DurableOutcomeSink {
 public:
  using Completion = std::function<void(StoreResult<OutcomeCommitResult>)>;
  virtual ~DurableOutcomeSink() = default;
  // T4 atomically commits request/order/risk effects, per-account sequence and
  // canonical response. Same-value duplicates replay; divergent values fail.
  virtual void commit(const AccountBinding& account,
                      const central::FenceToken& fence,
                      NormalizedOrderOutcome outcome,
                      Completion completion) = 0;
};

class DurableOrderStore : public DurableOutcomeSink {
 public:
  ~DurableOrderStore() override = default;
  [[nodiscard]] virtual const AccountBinding& account_binding() const noexcept =
      0;
  [[nodiscard]] virtual StoreResult<central::FenceToken> install_epoch(
      const AccountBinding& account, std::uint64_t new_epoch) = 0;
  // T1 inserts request and placement ownership together, then allocates fence.
  // An ownership/cancel-target rejection persists the matching caller-supplied
  // canonical rejection atomically with the request tombstone.
  [[nodiscard]] virtual StoreResult<ReserveResult> reserve(
      const AccountBinding& account, const ReserveCommand& command) = 0;
  // T2 commits decision, risk ledger/audit, request and order together.
  [[nodiscard]] virtual StoreResult<MutationResult> record_risk_decision(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const RiskDecisionRecord& decision) = 0;
  [[nodiscard]] virtual StoreResult<MutationResult>
  record_pre_submit_failure(const AccountBinding& account,
                            const RequestKey& request,
                            const central::FenceToken& expected_fence,
                            const NormalizedOrderOutcome& rejection) = 0;
  // T3 is the sole minting path and placement attempt_no is exactly one.
  [[nodiscard]] virtual StoreResult<ArmResult> arm_submission(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, Sha256Digest action_hash,
      std::uint64_t nonce) = 0;
  [[nodiscard]] virtual StoreResult<LookupResult> lookup(
      const AccountBinding& account, const RequestKey& request,
      const Sha256Digest& request_fingerprint) const = 0;
  [[nodiscard]] virtual StoreResult<RecoveryPage> list_recovery_work(
      const AccountBinding& account, const RecoveryCursor& cursor,
      std::size_t limit) const = 0;
  // Claim persists a newly allocated full token; stale ownership changes none.
  [[nodiscard]] virtual StoreResult<ClaimResult> claim_reconciliation(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, std::int64_t now_ms,
      std::int64_t claim_until_ms) = 0;
  [[nodiscard]] virtual StoreResult<OutcomeCommitResult>
  record_reconciled_outcome(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& outcome,
      const ReconciliationEvidence& evidence) = 0;
  [[nodiscard]] virtual StoreHealth health() const = 0;

 protected:
  [[nodiscard]] static SubmissionToken mint_submission_token(
      AccountBinding account, RequestKey request, std::uint32_t attempt_no,
      central::FenceToken fence) noexcept {
    return SubmissionToken{std::move(account), std::move(request), attempt_no,
                           fence};
  }
};

}  // namespace hyperliquid
