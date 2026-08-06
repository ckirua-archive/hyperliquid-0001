#pragma once

#include "account_lease.hpp"
#include "account_state.hpp"
#include "durable_order_store.hpp"
#include "risk.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <utility>
#include <vector>
namespace hyperliquid::runtime {

enum class AuditEventType : std::uint8_t {
  authentication_decision,
  durable_reservation,
  deduplication_hit,
  risk_decision,
  risk_reservation_transition,
  lease_acquired,
  lease_renewal_lost,
  lease_released,
  fenced_write_rejected,
  signing_decision,
  submission_emitted,
  canonical_outcome_committed,
  response_made_durable,
  reconciliation_correction,
  reconciliation_ambiguity,
  configuration_validation,
  signer_loaded,
  signer_rotation,
  backup_completed,
  restore_completed,
  readiness_transition,
  recovery_transition,
  operator_break_glass,
};

enum class AuditAction : std::uint8_t { place, cancel, modify, query, admin };

enum class AuditDecision : std::uint8_t {
  accepted,
  risk_rejected,
  duplicate,
  fenced,
  failed,
  completed,
};

enum class AuditDetailKey : std::uint8_t {
  backup_id,
  configuration_component,
  correlation_hash,
  operator_reason,
  readiness_reason,
  reconciliation_result,
  recovery_source,
  restore_id,
  signer_address,
};

struct AuditId final {
  std::array<std::byte, 16> bytes{};
  friend bool operator==(const AuditId&, const AuditId&) = default;
};

struct AuditEvent final {
  AuditId audit_id;
  AuditEventType event_type;
  AccountBinding account;
  std::optional<central::PrincipalId> principal_id;
  std::optional<RequestId> request_id;
  std::optional<ClientOrderId> client_order_id;
  std::optional<RiskReservationId> reservation_id;
  std::optional<central::FenceToken> fence;
  std::optional<LeaseHolderId> lease_holder;
  std::optional<HostBootId> host_boot;
  std::optional<LeaseReleaseReason> lease_release_reason;
  std::optional<AuditAction> action;
  AuditDecision decision;
  std::optional<risk::RiskCode> risk_code;
  std::optional<risk::PolicyEpoch> policy_generation;
  std::optional<std::uint64_t> lifecycle_generation;
  std::optional<std::uint64_t> lease_generation;
  std::optional<std::uint64_t> transport_generation;
  std::optional<std::uint64_t> snapshot_generation;
  std::optional<DurableRequestStatus> request_state_before;
  std::optional<DurableRequestStatus> request_state_after;
  std::optional<DurableClientOrderStatus> client_order_state_before;
  std::optional<DurableClientOrderStatus> client_order_state_after;

  std::optional<RiskDisposition> risk_state_before;
  std::optional<RiskDisposition> risk_state_after;
  std::optional<NormalizedOrderOutcome> canonical_outcome;
  Sha256Digest service_version;
  std::string deployment_id;
  std::map<AuditDetailKey, std::string> details;
  friend bool operator==(const AuditEvent&, const AuditEvent&) = default;
};

struct AuditChainHead final {
  std::uint64_t sequence{};
  Sha256Digest record_hash;
  friend bool operator==(const AuditChainHead&, const AuditChainHead&) = default;
};

struct AuditRecord final {
  std::uint64_t audit_sequence{};
  std::int64_t occurred_at_unix_ms{};
  AuditEvent event;
  Sha256Digest previous_record_hash;
  Sha256Digest record_hash;
  friend bool operator==(const AuditRecord&, const AuditRecord&) = default;
};

struct AuditDurableReceipt final {
  std::uint64_t audit_sequence{};
  std::int64_t occurred_at_unix_ms{};
  Sha256Digest previous_record_hash;
  Sha256Digest record_hash;
  friend bool operator==(const AuditDurableReceipt&,
                         const AuditDurableReceipt&) = default;
};

struct RecoveryOutcomeWrite final {
  RequestKey request;
  central::FenceToken expected_fence;
  NormalizedOrderOutcome outcome;
  ReconciliationEvidence evidence;
};

struct RecoveryAmbiguityWrite final {
  RequestKey request;
  central::FenceToken expected_fence;
  std::optional<ReconciliationEvidence> evidence;
  std::int64_t next_reconcile_at_ms{};
};

struct RecoveryCheckpointWrite final {
  AccountBinding account;
  central::FenceToken full_fence;
  std::uint64_t lifecycle_generation{};
  std::uint64_t transport_generation{};
  std::uint64_t snapshot_generation{};
  std::optional<std::uint64_t> exchange_watermark;
  std::chrono::steady_clock::time_point fetched_at;
  AccountStateSnapshot account_state;
  bool reconciliation_complete{};
  std::vector<RecoveryRecord> baseline;
  std::vector<RecoveryOutcomeWrite> outcomes;
  std::vector<RecoveryAmbiguityWrite> ambiguities;
};

struct RecoveryBatchReceipt final {
  std::vector<PersistedOrderOutcome> outcomes;
  std::vector<AuditDurableReceipt> audit_receipts;
};

struct PendingRecoveryProjection final {
  central::FenceToken checkpoint_fence;
  std::uint64_t snapshot_generation{};
  std::vector<PersistedOrderOutcome> outcomes;
};

enum class AuditSinkError : std::uint8_t { unavailable, rejected };

class AuditTransactionContext {
 public:
  virtual ~AuditTransactionContext() = default;

  // State changes that must be paired with an audit record are performed only
  // through these sink-owned interfaces. A context that does not back a
  // durable state store returns nullptr and the mutation must fail closed.
  [[nodiscard]] virtual DurableOrderStore* durable_order_store() noexcept {
    return nullptr;
  }
  [[nodiscard]] virtual AccountLeaseDurability* lease_durability() noexcept {
    return nullptr;
  }

 protected:
  AuditTransactionContext() = default;
};

class AuditStateMutation {
 public:
  virtual ~AuditStateMutation() = default;

  // The implementation must mutate state only through the sink-owned
  // transaction context. A failure aborts both the state and audit writes.
  [[nodiscard]] virtual std::expected<void, AuditSinkError> apply(
      AuditTransactionContext& transaction) = 0;
};

class DurableAuditSink {
 public:
  virtual ~DurableAuditSink() = default;

  // This is the sole commit boundary. The sink opens one durable transaction,
  // allocates the next sequence and authoritative transaction timestamp,
  // invokes mutation, hashes and inserts the audit row, then commits
  // together-or-neither. No receipt may be returned before durable commit.
  [[nodiscard]] virtual std::expected<AuditDurableReceipt, AuditSinkError>
  transact(const AuditEvent& event, AuditStateMutation& mutation) = 0;

  // Recovery has a wider atomicity boundary than an individual audited state
  // transition: the baseline, every definitive/ambiguous row, its audit
  // records, projection outbox, and checkpoint are one fenced commit.
  [[nodiscard]] virtual std::expected<RecoveryBatchReceipt, AuditSinkError>
  transact_recovery(const RecoveryCheckpointWrite&,
                    std::span<const AuditEvent>) {
    return std::unexpected(AuditSinkError::rejected);
  }
  [[nodiscard]] virtual std::expected<PendingRecoveryProjection, AuditSinkError>
  pending_recovery_projection(const AccountBinding&) {
    return std::unexpected(AuditSinkError::rejected);
  }
  [[nodiscard]] virtual std::expected<void, AuditSinkError>
  acknowledge_recovery_projection(const AccountBinding&,
                                  const central::FenceToken&, std::uint64_t,
                                  std::uint64_t) {
    return std::unexpected(AuditSinkError::rejected);
  }
};

enum class AuditFailureSemantics : std::uint8_t {
  fail_closed_before_signing,
  remove_readiness_until_recovered,
};

enum class AuditFailureCode : std::uint8_t {
  invalid_event_type,
  invalid_decision,
  missing_required_field,
  invalid_field,
  field_too_long,
  invalid_utf8,
  forbidden_content,
  too_many_details,
  invalid_outcome,
  sink_unavailable,
  sink_rejected,
  receipt_mismatch,
};

struct AuditFailure final {
  AuditFailureCode code;
  AuditFailureSemantics semantics;
  friend bool operator==(const AuditFailure&, const AuditFailure&) = default;
};

inline constexpr std::size_t audit_detail_max_size = 256;
inline constexpr std::size_t audit_detail_max_count = 16;
inline constexpr std::size_t audit_deployment_id_max_size = 128;

[[nodiscard]] std::expected<void, AuditFailureCode> validate_audit_event(
    const AuditEvent& event);
[[nodiscard]] std::expected<std::string, AuditFailureCode> encode_audit_event(
    const AuditEvent& event, std::int64_t occurred_at_unix_ms);
[[nodiscard]] std::expected<std::string, AuditFailureCode> encode_audit_record(
    const AuditRecord& record);

[[nodiscard]] std::expected<Sha256Digest, AuditFailureCode>
compute_audit_record_hash(std::uint64_t sequence,
                          std::int64_t occurred_at_unix_ms,
                          const Sha256Digest& previous_record_hash,
                          const AuditEvent& event);

[[nodiscard]] bool verify_audit_chain(
    std::span<const AuditRecord> records,
    const AuditChainHead& expected_terminal,
    const AuditChainHead& preceding = AuditChainHead{
        0, Sha256Digest{Sha256Digest::Bytes{}}});

class AuditAppender final {
 public:
  explicit AuditAppender(
      DurableAuditSink& sink,
      AuditChainHead initial = AuditChainHead{
          0, Sha256Digest{Sha256Digest::Bytes{}}}) noexcept;

  [[nodiscard]] std::expected<AuditDurableReceipt, AuditFailure> append(
      const AuditEvent& event, AuditStateMutation& mutation,
      AuditFailureSemantics semantics);
  [[nodiscard]] std::expected<RecoveryBatchReceipt, AuditFailure>
  append_recovery(const RecoveryCheckpointWrite& recovery,
                  std::span<const AuditEvent> events,
                  AuditFailureSemantics semantics) {
    std::lock_guard lock{mutex_};
    for (const auto& event : events) {
      if (auto valid = validate_audit_event(event); !valid)
        return std::unexpected(AuditFailure{valid.error(), semantics});
    }
    auto committed = sink_.transact_recovery(recovery, events);
    if (!committed)
      return std::unexpected(AuditFailure{
          committed.error() == AuditSinkError::unavailable
              ? AuditFailureCode::sink_unavailable
              : AuditFailureCode::sink_rejected,
          semantics});
    if (committed->audit_receipts.size() != events.size()) {
      return std::unexpected(
          AuditFailure{AuditFailureCode::receipt_mismatch, semantics});
    }
    AuditChainHead next = head_;
    for (const auto& receipt : committed->audit_receipts) {
      if (receipt.audit_sequence != next.sequence + 1U ||
          receipt.previous_record_hash != next.record_hash) {
        return std::unexpected(
            AuditFailure{AuditFailureCode::receipt_mismatch, semantics});
      }
      next = {receipt.audit_sequence, receipt.record_hash};
    }
    head_ = next;
    return std::move(*committed);
  }

  [[nodiscard]] std::expected<PendingRecoveryProjection, AuditFailure>
  pending_recovery_projection(const AccountBinding& account,
                              AuditFailureSemantics semantics) {
    std::lock_guard lock{mutex_};
    auto pending = sink_.pending_recovery_projection(account);
    if (!pending)
      return std::unexpected(AuditFailure{
          pending.error() == AuditSinkError::unavailable
              ? AuditFailureCode::sink_unavailable
              : AuditFailureCode::sink_rejected,
          semantics});
    return std::move(*pending);
  }

  [[nodiscard]] std::expected<void, AuditFailure>
  acknowledge_recovery_projection(
      const AccountBinding& account, const central::FenceToken& fence,
      std::uint64_t snapshot_generation, std::uint64_t durable_sequence,
      AuditFailureSemantics semantics) {
    std::lock_guard lock{mutex_};
    auto acknowledged = sink_.acknowledge_recovery_projection(
        account, fence, snapshot_generation, durable_sequence);
    if (!acknowledged)
      return std::unexpected(AuditFailure{
          acknowledged.error() == AuditSinkError::unavailable
              ? AuditFailureCode::sink_unavailable
              : AuditFailureCode::sink_rejected,
          semantics});
    return {};
  }
  [[nodiscard]] AuditChainHead chain_head() const noexcept;

 private:
  DurableAuditSink& sink_;
  mutable std::mutex mutex_;
  AuditChainHead head_;
};

}  // namespace hyperliquid::runtime
