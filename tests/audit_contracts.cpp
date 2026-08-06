#include "audit.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using hyperliquid::AccountBinding;
using hyperliquid::CanonicalOrderOutcome;
using hyperliquid::ClientOrderId;
using hyperliquid::DurableClientOrderStatus;
using hyperliquid::DurableRequestStatus;
using hyperliquid::NetworkId;
using hyperliquid::NormalizedOrderOutcome;
using hyperliquid::OutcomeCorrelation;
using hyperliquid::OutcomeFailureCategory;
using hyperliquid::OutcomeQuantities;
using hyperliquid::OutcomeReason;
using hyperliquid::OutcomeSource;
using hyperliquid::RequestId;
using hyperliquid::RiskDisposition;
using hyperliquid::RiskReservationId;
using hyperliquid::Sha256Digest;
using hyperliquid::SubmissionPhase;
using hyperliquid::runtime::AuditAction;
using hyperliquid::runtime::AuditAppender;
using hyperliquid::runtime::AuditChainHead;
using hyperliquid::runtime::AuditDecision;
using hyperliquid::runtime::AuditDetailKey;
using hyperliquid::runtime::AuditDurableReceipt;
using hyperliquid::runtime::AuditEvent;
using hyperliquid::runtime::AuditEventType;
using hyperliquid::runtime::AuditFailureCode;
using hyperliquid::runtime::AuditFailureSemantics;
using hyperliquid::runtime::AuditRecord;
using hyperliquid::runtime::AuditSinkError;
using hyperliquid::runtime::AuditStateMutation;
using hyperliquid::runtime::AuditTransactionContext;

template <typename T>
concept CallerCanSetAuditTimestamp =
    requires(T value) { value.occurred_at_unix_ms; };

static_assert(!CallerCanSetAuditTimestamp<AuditEvent>);
using hyperliquid::runtime::DurableAuditSink;

static_assert(std::is_same_v<decltype(AuditEvent::principal_id),
                             std::optional<central::PrincipalId>>);
static_assert(std::is_same_v<decltype(AuditEvent::risk_code),
                             std::optional<hyperliquid::risk::RiskCode>>);
static_assert(std::is_same_v<decltype(AuditEvent::canonical_outcome),
                             std::optional<NormalizedOrderOutcome>>);
static_assert(std::is_same_v<decltype(AuditEvent::account), AccountBinding>);
static_assert(std::is_same_v<decltype(AuditEvent::fence),
                             std::optional<central::FenceToken>>);

Sha256Digest digest(std::byte marker) {
  Sha256Digest::Bytes bytes{};
  bytes.fill(marker);
  return Sha256Digest{bytes};
}

AccountBinding account() {
  auto network = NetworkId::parse("testnet");
  assert(network.has_value());
  return AccountBinding{.network = std::move(*network),
                        .signer_account_fingerprint = digest(std::byte{0x31})};
}

central::PrincipalId principal() {
  auto value = central::PrincipalId::parse("operator-a");
  assert(value.has_value());
  return std::move(*value);
}

RequestId request_id(std::string_view suffix) {
  auto value = RequestId::parse(std::string{"request-"} + std::string{suffix});
  assert(value.has_value());
  return std::move(*value);
}

ClientOrderId client_order_id(std::string_view suffix) {
  auto value =
      ClientOrderId::parse(std::string{"client-order-"} + std::string{suffix});
  assert(value.has_value());
  return std::move(*value);
}

RiskReservationId reservation_id(std::string_view suffix) {
  auto value = RiskReservationId::parse(
      std::string{"reservation-"} + std::string{suffix});
  assert(value.has_value());
  return std::move(*value);
}

AuditEvent event(AuditEventType type, AuditDecision decision,
                 std::uint8_t marker) {
  hyperliquid::runtime::AuditId id;
  id.bytes.fill(static_cast<std::byte>(marker));
  return AuditEvent{.audit_id = id,
                    .event_type = type,
                    .account = account(),
                    .decision = decision,
                    .service_version = digest(std::byte{0x55}),
                    .deployment_id = "deployment-a"};
}

void add_request_identity(AuditEvent& value, std::string_view suffix) {
  value.principal_id = principal();
  value.request_id = request_id(suffix);
  value.client_order_id = client_order_id(suffix);
}

NormalizedOrderOutcome outcome_for(const AuditEvent& value,
                                   CanonicalOrderOutcome outcome,
                                   OutcomeSource source =
                                       OutcomeSource::exchange_response) {
  assert(value.principal_id && value.request_id && value.client_order_id);
  return NormalizedOrderOutcome{
      .outcome = outcome,
      .source = source,
      .failure_category = outcome == CanonicalOrderOutcome::indeterminate
                              ? OutcomeFailureCategory::reconciliation
                              : OutcomeFailureCategory::none,
      .reason = outcome == CanonicalOrderOutcome::indeterminate
                    ? OutcomeReason::reconciliation_unresolved
                    : OutcomeReason::acknowledged,
      .correlation = OutcomeCorrelation{
          .principal_id = *value.principal_id,
          .request_id = std::string{value.request_id->value()},
          .client_order_id = std::string{value.client_order_id->value()},
          .exchange_order_id = std::string{"exchange-17"},
          .transport_id = value.transport_generation.value_or(17)},
      .quantities = OutcomeQuantities{},
      .exchange_sequence = 41,
      .submission_phase = SubmissionPhase::awaiting_reply,
      .retryable = false,
      .reconciliation_required =
          outcome == CanonicalOrderOutcome::indeterminate ||
          (outcome == CanonicalOrderOutcome::accepted &&
           source != OutcomeSource::simulation),
      .simulated = source == OutcomeSource::simulation};
}

class FakeTransactionContext final : public AuditTransactionContext {
 public:
  explicit FakeTransactionContext(int staged_state) : state(staged_state) {}
  int state;
};

class SetStateMutation final : public AuditStateMutation {
 public:
  explicit SetStateMutation(int value) : value_(value) {}

  std::expected<void, AuditSinkError> apply(
      AuditTransactionContext& transaction) override {
    called = true;
    auto* fake = dynamic_cast<FakeTransactionContext*>(&transaction);
    assert(fake != nullptr);
    fake->state = value_;
    if (failure) return std::unexpected(*failure);
    return {};
  }

  bool called{};
  std::optional<AuditSinkError> failure;

 private:
  int value_;
};

class FakeDurableSink final : public DurableAuditSink {
 public:
  std::expected<AuditDurableReceipt, AuditSinkError> transact(
      const AuditEvent& event, AuditStateMutation& mutation) override {
    FakeTransactionContext transaction{state};
    auto mutation_result = mutation.apply(transaction);
    if (!mutation_result) return std::unexpected(mutation_result.error());
    if (failure) return std::unexpected(*failure);

    const AuditChainHead head = records.empty()
                                    ? initial
                                    : AuditChainHead{records.back().audit_sequence,
                                                     records.back().record_hash};
    if (head.sequence == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(AuditSinkError::rejected);
    }
    const std::uint64_t sequence = head.sequence + 1;
    const std::int64_t occurred_at = next_timestamp++;
    auto hash = hyperliquid::runtime::compute_audit_record_hash(
        sequence, occurred_at, head.record_hash, event);
    if (!hash) return std::unexpected(AuditSinkError::rejected);

    AuditRecord record{sequence, occurred_at, event, head.record_hash, *hash};
    records.push_back(record);
    state = transaction.state;
    AuditDurableReceipt receipt{sequence, occurred_at, head.record_hash, *hash};
    if (mismatched_receipt) ++receipt.audit_sequence;
    return receipt;
  }

  AuditChainHead initial{0, Sha256Digest{Sha256Digest::Bytes{}}};
  std::optional<AuditSinkError> failure;
  bool mismatched_receipt{};
  int state{};
  std::int64_t next_timestamp{1'900'000'000'000LL};
  std::vector<AuditRecord> records;
};

AuditEvent valid_authentication(std::uint8_t marker) {
  AuditEvent value = event(AuditEventType::authentication_decision,
                           AuditDecision::accepted, marker);
  value.principal_id = principal();
  return value;
}

void deterministic_encoding_and_bounds_contract() {
  AuditEvent value = valid_authentication(1);
  value.details.emplace(AuditDetailKey::signer_address,
                        "0x1111111111111111111111111111111111111111");
  value.details.emplace(AuditDetailKey::configuration_component, "auth");

  auto first = hyperliquid::runtime::encode_audit_event(
      value, 1'900'000'000'000LL);
  auto second = hyperliquid::runtime::encode_audit_event(
      value, 1'900'000'000'000LL);
  assert(first.has_value() && second.has_value() && *first == *second);
  assert(first->find("\"configuration_component\":\"auth\"") <
         first->find("\"signer_address\":"));
  assert(first->find("raw_request") == std::string::npos);
  assert(first->find("signature") == std::string::npos);
  assert(first->find("private_key") == std::string::npos);
  assert(first->find("authorization") == std::string::npos);

  value.details[AuditDetailKey::operator_reason] =
      std::string(hyperliquid::runtime::audit_detail_max_size + 1, 'x');
  auto too_long = hyperliquid::runtime::validate_audit_event(value);
  assert(!too_long.has_value());
  assert(too_long.error() == AuditFailureCode::field_too_long);

  value.details[AuditDetailKey::operator_reason] = std::string("\xc3\x28", 2);
  auto invalid_utf8 = hyperliquid::runtime::validate_audit_event(value);
  assert(!invalid_utf8.has_value());
  assert(invalid_utf8.error() == AuditFailureCode::invalid_utf8);
}

void required_fields_and_redaction_before_append_contract() {
  FakeDurableSink sink;
  AuditAppender appender{sink};

  SetStateMutation invalid_mutation{1};
  AuditEvent missing = event(AuditEventType::submission_emitted,
                             AuditDecision::accepted, 2);
  auto invalid = appender.append(
      missing, invalid_mutation,
      AuditFailureSemantics::fail_closed_before_signing);
  assert(!invalid.has_value());
  assert(invalid.error().code == AuditFailureCode::missing_required_field);
  assert(invalid.error().semantics ==
         AuditFailureSemantics::fail_closed_before_signing);
  assert(!invalid_mutation.called);
  assert(sink.records.empty());

  AuditEvent credential = valid_authentication(3);
  credential.details.emplace(AuditDetailKey::operator_reason,
                             "Authorization: Bearer abc123");
  SetStateMutation forbidden_mutation{2};
  auto forbidden = appender.append(
      credential, forbidden_mutation,
      AuditFailureSemantics::fail_closed_before_signing);
  assert(!forbidden.has_value());
  assert(forbidden.error().code == AuditFailureCode::forbidden_content);
  assert(!forbidden_mutation.called);
  assert(sink.records.empty());
  assert(!hyperliquid::runtime::encode_audit_event(
              credential, 1'900'000'000'000LL)
              .has_value());

  AuditEvent signed_payload = valid_authentication(4);
  signed_payload.details.emplace(AuditDetailKey::operator_reason,
                                 "signed_action={...}");
  assert(!hyperliquid::runtime::validate_audit_event(signed_payload).has_value());

  AuditEvent raw_body = valid_authentication(5);
  raw_body.details.emplace(AuditDetailKey::operator_reason,
                           "websocket body: raw bytes");
  assert(!hyperliquid::runtime::validate_audit_event(raw_body).has_value());

  AuditEvent auth_material = valid_authentication(6);
  auth_material.details.emplace(AuditDetailKey::operator_reason,
                                "session token value");
  assert(!hyperliquid::runtime::validate_audit_event(auth_material).has_value());
}

void monotonic_chain_and_tamper_evidence_contract() {
  FakeDurableSink sink;
  AuditAppender appender{sink};
  SetStateMutation first_mutation{1};
  SetStateMutation second_mutation{2};
  auto first = appender.append(
      valid_authentication(7), first_mutation,
      AuditFailureSemantics::fail_closed_before_signing);
  auto second = appender.append(
      valid_authentication(8), second_mutation,
      AuditFailureSemantics::fail_closed_before_signing);
  assert(first.has_value() && second.has_value());
  assert(first->audit_sequence == 1 && second->audit_sequence == 2);
  assert(first->occurred_at_unix_ms == 1'900'000'000'000LL);
  assert(second->occurred_at_unix_ms == 1'900'000'000'001LL);
  assert(sink.state == 2);
  assert(sink.records[1].previous_record_hash == sink.records[0].record_hash);

  const AuditChainHead expected{sink.records.back().audit_sequence,
                                sink.records.back().record_hash};
  assert(hyperliquid::runtime::verify_audit_chain(sink.records, expected));

  auto encoded = hyperliquid::runtime::encode_audit_record(sink.records[0]);
  assert(encoded.has_value());
  assert(encoded->find("\"audit_sequence\":1") != std::string::npos);
  assert(encoded->find("\"occurred_at_unix_ms\":1900000000000") !=
         std::string::npos);

  auto modified = sink.records;
  modified[0].event.deployment_id = "deployment-b";
  assert(!hyperliquid::runtime::verify_audit_chain(modified, expected));

  std::vector<AuditRecord> reordered{sink.records[1], sink.records[0]};
  assert(!hyperliquid::runtime::verify_audit_chain(reordered, expected));

  std::span<const AuditRecord> deleted_first{sink.records.data() + 1, 1};
  assert(!hyperliquid::runtime::verify_audit_chain(deleted_first, expected));

  std::span<const AuditRecord> deleted_tail{sink.records.data(), 1};
  assert(!hyperliquid::runtime::verify_audit_chain(deleted_tail, expected));

  std::span<const AuditRecord> deleted_all{};
  assert(!hyperliquid::runtime::verify_audit_chain(deleted_all, expected));
}

void transactional_sink_failure_and_timestamp_authority_contract() {
  FakeDurableSink audit_failure;
  audit_failure.failure = AuditSinkError::unavailable;
  AuditAppender before_signing{audit_failure};
  SetStateMutation attempted_state{41};
  auto before = before_signing.append(
      valid_authentication(9), attempted_state,
      AuditFailureSemantics::fail_closed_before_signing);
  assert(!before.has_value());
  assert(before.error().code == AuditFailureCode::sink_unavailable);
  assert(before.error().semantics ==
         AuditFailureSemantics::fail_closed_before_signing);
  assert(attempted_state.called);
  assert(audit_failure.state == 0);
  assert(audit_failure.records.empty());
  assert(before_signing.chain_head().sequence == 0);

  FakeDurableSink mutation_failure_sink;
  AuditAppender mutation_failure_appender{mutation_failure_sink};
  SetStateMutation failed_mutation{42};
  failed_mutation.failure = AuditSinkError::rejected;
  auto mutation_failure = mutation_failure_appender.append(
      valid_authentication(10), failed_mutation,
      AuditFailureSemantics::remove_readiness_until_recovered);
  assert(!mutation_failure.has_value());
  assert(mutation_failure.error().code == AuditFailureCode::sink_rejected);
  assert(mutation_failure_sink.state == 0);
  assert(mutation_failure_sink.records.empty());

  FakeDurableSink successful_sink;
  successful_sink.next_timestamp = 2'000'000'000'123LL;
  AuditAppender successful_appender{successful_sink};
  SetStateMutation committed_mutation{43};
  auto committed = successful_appender.append(
      valid_authentication(11), committed_mutation,
      AuditFailureSemantics::remove_readiness_until_recovered);
  assert(committed.has_value());
  assert(committed->occurred_at_unix_ms == 2'000'000'000'123LL);
  assert(successful_sink.records.front().occurred_at_unix_ms ==
         committed->occurred_at_unix_ms);
  assert(successful_sink.state == 43);
  assert(successful_sink.records.size() == 1);

  FakeDurableSink bad_receipt;
  bad_receipt.mismatched_receipt = true;
  AuditAppender receipt_checked{bad_receipt};
  SetStateMutation mismatch_mutation{44};
  auto mismatch = receipt_checked.append(
      valid_authentication(12), mismatch_mutation,
      AuditFailureSemantics::remove_readiness_until_recovered);
  assert(!mismatch.has_value());
  assert(mismatch.error().code == AuditFailureCode::receipt_mismatch);
  assert(receipt_checked.chain_head().sequence == 0);
  assert(bad_receipt.state == 44);
  assert(bad_receipt.records.size() == 1);
}

void impossible_canonical_outcomes_reject_before_append_contract() {
  AuditEvent value = event(AuditEventType::canonical_outcome_committed,
                           AuditDecision::completed, 13);
  add_request_identity(value, "invalid-outcome");
  value.fence = central::FenceToken{7, 3};
  value.action = AuditAction::place;
  value.transport_generation = 17;
  value.request_state_after = DurableRequestStatus::accepted;
  const auto valid =
      outcome_for(value, CanonicalOrderOutcome::accepted);

  const auto rejects = [&](NormalizedOrderOutcome impossible) {
    value.canonical_outcome = std::move(impossible);
    auto result = hyperliquid::runtime::validate_audit_event(value);
    assert(!result.has_value());
    assert(result.error() == AuditFailureCode::invalid_outcome);
  };

  auto accepted_failure = valid;
  accepted_failure.failure_category = OutcomeFailureCategory::internal;
  rejects(accepted_failure);

  auto indeterminate_retry = valid;
  indeterminate_retry.outcome = CanonicalOrderOutcome::indeterminate;
  indeterminate_retry.failure_category = OutcomeFailureCategory::reconciliation;
  indeterminate_retry.reason = OutcomeReason::reconciliation_unresolved;
  indeterminate_retry.retryable = true;
  indeterminate_retry.reconciliation_required = true;
  rejects(indeterminate_retry);

  auto indeterminate_without_reconciliation = indeterminate_retry;
  indeterminate_without_reconciliation.retryable = false;
  indeterminate_without_reconciliation.reconciliation_required = false;
  rejects(indeterminate_without_reconciliation);

  auto rejected_without_failure = valid;
  rejected_without_failure.outcome = CanonicalOrderOutcome::rejected;
  rejected_without_failure.reconciliation_required = false;
  rejects(rejected_without_failure);

  auto source_failure_mismatch = valid;
  source_failure_mismatch.outcome = CanonicalOrderOutcome::rejected;
  source_failure_mismatch.source = OutcomeSource::timeout;
  source_failure_mismatch.failure_category =
      OutcomeFailureCategory::exchange_rejection;
  source_failure_mismatch.reason = OutcomeReason::exchange_rejected;
  source_failure_mismatch.reconciliation_required = false;
  rejects(source_failure_mismatch);

  auto simulation_mismatch = valid;
  simulation_mismatch.source = OutcomeSource::simulation;
  simulation_mismatch.simulated = false;
  simulation_mismatch.reconciliation_required = false;
  rejects(simulation_mismatch);

  FakeDurableSink sink;
  AuditAppender appender{sink};
  SetStateMutation mutation{99};
  value.canonical_outcome = accepted_failure;
  auto result = appender.append(
      value, mutation, AuditFailureSemantics::remove_readiness_until_recovered);
  assert(!result.has_value());
  assert(result.error().code == AuditFailureCode::invalid_outcome);
  assert(!mutation.called);
  assert(sink.state == 0);
  assert(sink.records.empty());
}
void risk_lease_recovery_and_submission_representation_contract() {
  FakeDurableSink sink;
  AuditAppender appender{sink};
  std::uint8_t marker = 20;
  const auto append = [&](AuditEvent value) {
    SetStateMutation mutation{sink.state + 1};
    auto receipt = appender.append(
        value, mutation,
        AuditFailureSemantics::remove_readiness_until_recovered);
    assert(receipt.has_value());
  };

  AuditEvent risk_allowed =
      event(AuditEventType::risk_decision, AuditDecision::accepted, marker++);
  add_request_identity(risk_allowed, "risk-allow");
  risk_allowed.action = AuditAction::place;
  risk_allowed.policy_generation = 4;
  risk_allowed.snapshot_generation = 9;
  risk_allowed.reservation_id = reservation_id("risk-allow");
  append(std::move(risk_allowed));

  AuditEvent risk_rejected = event(AuditEventType::risk_decision,
                                   AuditDecision::risk_rejected, marker++);
  add_request_identity(risk_rejected, "risk-reject");
  risk_rejected.action = AuditAction::place;
  risk_rejected.policy_generation = 4;
  risk_rejected.snapshot_generation = 10;
  risk_rejected.risk_code =
      hyperliquid::risk::RiskCode::account_notional_limit;
  append(std::move(risk_rejected));

  AuditEvent risk_transition = event(AuditEventType::risk_reservation_transition,
                                     AuditDecision::completed, marker++);
  risk_transition.principal_id = principal();
  risk_transition.client_order_id = client_order_id("risk-transition");
  risk_transition.reservation_id = reservation_id("risk-transition");
  risk_transition.fence = central::FenceToken{7, 3};
  risk_transition.policy_generation = 4;
  risk_transition.risk_state_before = RiskDisposition::reserved;
  risk_transition.risk_state_after = RiskDisposition::submission_unknown;
  append(std::move(risk_transition));

  hyperliquid::runtime::LeaseHolderId lease_holder;
  lease_holder.bytes.fill(std::byte{0x41});
  hyperliquid::runtime::HostBootId host_boot;
  host_boot.bytes.fill(std::byte{0x42});

  AuditEvent lease_acquired = event(AuditEventType::lease_acquired,
                                    AuditDecision::accepted, marker++);
  lease_acquired.fence = central::FenceToken{7, 3};
  lease_acquired.lease_holder = lease_holder;
  lease_acquired.host_boot = host_boot;
  lease_acquired.lease_generation = 2;
  append(std::move(lease_acquired));

  AuditEvent renewal_lost = event(AuditEventType::lease_renewal_lost,
                                  AuditDecision::failed, marker++);
  renewal_lost.fence = central::FenceToken{7, 3};
  renewal_lost.lease_generation = 2;
  renewal_lost.lease_holder = lease_holder;
  renewal_lost.lifecycle_generation = 12;
  append(std::move(renewal_lost));

  AuditEvent lease_released = event(AuditEventType::lease_released,
                                    AuditDecision::completed, marker++);
  lease_released.fence = central::FenceToken{7, 3};
  lease_released.lease_generation = 2;
  lease_released.lease_holder = lease_holder;
  lease_released.lease_release_reason =
      hyperliquid::runtime::LeaseReleaseReason::graceful_shutdown;
  append(std::move(lease_released));

  AuditEvent fenced = event(AuditEventType::fenced_write_rejected,
                            AuditDecision::fenced, marker++);
  fenced.fence = central::FenceToken{6, 99};
  append(std::move(fenced));

  AuditEvent signing = event(AuditEventType::signing_decision,
                             AuditDecision::accepted, marker++);
  add_request_identity(signing, "signing");
  signing.reservation_id = reservation_id("signing");
  signing.fence = central::FenceToken{7, 3};
  signing.action = AuditAction::place;
  signing.lifecycle_generation = 12;
  append(std::move(signing));

  AuditEvent emitted = event(AuditEventType::submission_emitted,
                             AuditDecision::accepted, marker++);
  add_request_identity(emitted, "emitted");
  emitted.reservation_id = reservation_id("emitted");
  emitted.fence = central::FenceToken{7, 3};
  emitted.action = AuditAction::place;
  emitted.lifecycle_generation = 12;
  emitted.transport_generation = 17;
  emitted.request_state_before = DurableRequestStatus::risk_approved;
  emitted.request_state_after = DurableRequestStatus::submit_armed;
  emitted.client_order_state_before = DurableClientOrderStatus::risk_approved;
  emitted.client_order_state_after = DurableClientOrderStatus::submit_armed;
  append(std::move(emitted));

  AuditEvent committed = event(AuditEventType::canonical_outcome_committed,
                               AuditDecision::completed, marker++);
  add_request_identity(committed, "committed");
  committed.fence = central::FenceToken{7, 3};
  committed.action = AuditAction::place;
  committed.transport_generation = 17;
  committed.request_state_before = DurableRequestStatus::submit_armed;
  committed.request_state_after = DurableRequestStatus::accepted;
  committed.canonical_outcome =
      outcome_for(committed, CanonicalOrderOutcome::accepted);
  append(std::move(committed));

  AuditEvent recovery = event(AuditEventType::recovery_transition,
                              AuditDecision::completed, marker++);
  add_request_identity(recovery, "recovery");
  recovery.fence = central::FenceToken{7, 3};
  recovery.request_state_before = DurableRequestStatus::uncertain;
  recovery.request_state_after = DurableRequestStatus::accepted;
  recovery.transport_generation = 19;
  recovery.canonical_outcome = outcome_for(
      recovery, CanonicalOrderOutcome::accepted, OutcomeSource::reconciliation);
  append(std::move(recovery));

  AuditEvent ambiguity = event(AuditEventType::reconciliation_ambiguity,
                               AuditDecision::failed, marker++);
  add_request_identity(ambiguity, "ambiguity");
  ambiguity.fence = central::FenceToken{7, 3};
  ambiguity.transport_generation = 21;
  ambiguity.canonical_outcome = outcome_for(
      ambiguity, CanonicalOrderOutcome::indeterminate,
      OutcomeSource::reconciliation);
  append(std::move(ambiguity));

  assert(sink.records.size() == 12);
  const AuditChainHead expected{sink.records.back().audit_sequence,
                                sink.records.back().record_hash};
  assert(hyperliquid::runtime::verify_audit_chain(sink.records, expected));
}

}  // namespace

int main() {
  deterministic_encoding_and_bounds_contract();
  required_fields_and_redaction_before_append_contract();
  monotonic_chain_and_tamper_evidence_contract();
  transactional_sink_failure_and_timestamp_authority_contract();
  impossible_canonical_outcomes_reject_before_append_contract();
  risk_lease_recovery_and_submission_representation_contract();
}
