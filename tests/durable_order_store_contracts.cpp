#include "account_lease.hpp"
#include "audit.hpp"
#include "durable_order_store.hpp"
#include <sqlite3.h>

#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>

namespace hp = hyperliquid;

namespace hyperliquid::persistence {
enum class SqliteStoreFailpoint : std::uint8_t {
  none, open_after_ledger_fsync, migration_before_commit,
  reserve_before_commit, risk_before_commit, arm_before_commit,
  outcome_before_commit, recovery_claim_before_commit,
  recovery_commit_before_commit, epoch_before_commit,
  audit_before_commit, lease_before_commit,
};
struct SqliteOrderStoreConfig {
  std::string database_path;
  std::string epoch_ledger_path;
  AccountBinding account;
  std::function<std::int64_t()> wall_clock;
};
struct SqlitePersistence {
  std::shared_ptr<DurableOrderStore> order_store;
  std::shared_ptr<DurableEpochLedger> epoch_ledger;
  std::shared_ptr<runtime::AccountLeaseDurability> lease_durability;
  std::shared_ptr<runtime::DurableAuditSink> audit_sink;
};
StoreResult<SqlitePersistence> open_sqlite_order_store(SqliteOrderStoreConfig);
void set_sqlite_order_store_failpoint(SqliteStoreFailpoint point,
                                      StoreErrorCode error) noexcept;
void clear_sqlite_order_store_failpoint() noexcept;
}

namespace {

hp::Sha256Digest digest(unsigned char seed) {
  hp::Sha256Digest::Bytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(seed + static_cast<unsigned char>(i));
  return hp::Sha256Digest{bytes};
}

hp::AccountBinding account() {
  return {*hp::NetworkId::parse("testnet"), digest(11)};
}

hp::RequestKey request(std::string_view principal, std::string_view id) {
  return {*central::PrincipalId::parse(principal), *hp::RequestId::parse(id)};
}

hp::ClientOrderKey order(std::string_view principal, std::string_view id) {
  return {*central::PrincipalId::parse(principal), *hp::ClientOrderId::parse(id)};
}

hp::NormalizedOrderOutcome rejection(const hp::RequestKey& key,
                                      const hp::ClientOrderKey& client,
                                      hp::OutcomeReason reason) {
  return {hp::CanonicalOrderOutcome::rejected,
          hp::OutcomeSource::local_pre_submit,
          reason == hp::OutcomeReason::invalid_request
              ? hp::OutcomeFailureCategory::validation
              : hp::OutcomeFailureCategory::reservation,
          reason,
          {key.principal_id, std::string{key.request_id.value()},
           std::string{client.client_order_id.value()}, std::nullopt, 0},
          {}, std::nullopt, hp::SubmissionPhase::reserved,
          false, false, false};
}

hp::NormalizedOrderOutcome signing_failure(const hp::RequestKey& key,
                                           const hp::ClientOrderKey& client,
                                           bool retryable) {
  return {hp::CanonicalOrderOutcome::rejected,
          hp::OutcomeSource::local_pre_submit,
          hp::OutcomeFailureCategory::signing,
          hp::OutcomeReason::signing_failed,
          {key.principal_id, std::string{key.request_id.value()},
           std::string{client.client_order_id.value()}, std::nullopt, 0},
          {}, std::nullopt, hp::SubmissionPhase::queued,
          retryable, false, false};
}

hp::ReserveCommand reserve_command(const hp::RequestKey& key,
                                   const hp::ClientOrderKey& client,
                                   hp::Sha256Digest fingerprint,
                                   hp::Operation operation = hp::Operation::place_order) {
  return {key, client, operation, fingerprint,
    {rejection(key, client, hp::OutcomeReason::duplicate_request),
     rejection(key, client, hp::OutcomeReason::ownership_conflict),
     rejection(key, client, hp::OutcomeReason::invalid_request)}};
}

hp::NormalizedOrderOutcome accepted(const hp::RequestKey& key,
                                    const hp::ClientOrderKey& client) {
  return {hp::CanonicalOrderOutcome::accepted,
          hp::OutcomeSource::exchange_response,
          hp::OutcomeFailureCategory::none,
          hp::OutcomeReason::acknowledged,
          {key.principal_id, std::string{key.request_id.value()},
           std::string{client.client_order_id.value()}, std::string{"exchange-1"}, 42},
          {}, std::nullopt, hp::SubmissionPhase::awaiting_reply,
          false, false, false};
}

hp::NormalizedOrderOutcome reconciled_fill(
    const hp::RequestKey& key, const hp::ClientOrderKey& client,
    std::string_view exchange_order_id) {
  return {hp::CanonicalOrderOutcome::filled,
          hp::OutcomeSource::reconciliation,
          hp::OutcomeFailureCategory::none,
          hp::OutcomeReason::full_fill,
          {key.principal_id, std::string{key.request_id.value()},
           std::string{client.client_order_id.value()},
           std::string{exchange_order_id}, 43},
          {}, std::nullopt, hp::SubmissionPhase::awaiting_reply,
          false, false, false};
}

hp::runtime::AuditEvent recovery_event(
    const hp::AccountBinding& binding, const hp::RequestKey& key,
    const hp::ClientOrderKey& client, central::FenceToken fence,
    const hp::NormalizedOrderOutcome& outcome, unsigned char marker) {
  hp::runtime::AuditId audit_id;
  audit_id.bytes.fill(static_cast<std::byte>(marker));
  return {.audit_id = audit_id,
          .event_type =
              hp::runtime::AuditEventType::reconciliation_correction,
          .account = binding,
          .principal_id = key.principal_id,
          .request_id = key.request_id,
          .client_order_id = client.client_order_id,
          .fence = fence,
          .action = hp::runtime::AuditAction::place,
          .decision = hp::runtime::AuditDecision::completed,
          .lifecycle_generation = 1U,
          .snapshot_generation = 1U,
          .request_state_before = hp::DurableRequestStatus::submit_armed,
          .request_state_after = hp::DurableRequestStatus::accepted,
          .canonical_outcome = outcome,
          .service_version = digest(90),
          .deployment_id = "sqlite-audit-recovery-contract",
          .details = {
              {hp::runtime::AuditDetailKey::recovery_source, "startup"},
              {hp::runtime::AuditDetailKey::reconciliation_result,
               "definitive"}}};
}

class ReconciledOutcomeMutation final
    : public hp::runtime::AuditStateMutation {
 public:
  ReconciledOutcomeMutation(
      hp::AccountBinding binding, hp::RequestKey request,
      central::FenceToken fence, hp::NormalizedOrderOutcome outcome,
      hp::ReconciliationEvidence evidence)
      : binding_(std::move(binding)), request_(std::move(request)),
        fence_(fence), outcome_(std::move(outcome)),
        evidence_(std::move(evidence)) {}

  std::expected<void, hp::runtime::AuditSinkError> apply(
      hp::runtime::AuditTransactionContext& transaction) override {
    auto* store = transaction.durable_order_store();
    if (store == nullptr || store->account_binding() != binding_)
      return std::unexpected(hp::runtime::AuditSinkError::rejected);
    auto result = store->record_reconciled_outcome(
        binding_, request_, fence_, outcome_, evidence_);
    if (!result)
      return std::unexpected(
          result.error().code == hp::StoreErrorCode::busy ||
                  result.error().code == hp::StoreErrorCode::io ||
                  result.error().code == hp::StoreErrorCode::unavailable
              ? hp::runtime::AuditSinkError::unavailable
              : hp::runtime::AuditSinkError::rejected);
    return {};
  }

 private:
  hp::AccountBinding binding_;
  hp::RequestKey request_;
  central::FenceToken fence_;
  hp::NormalizedOrderOutcome outcome_;
  hp::ReconciliationEvidence evidence_;
};

int scalar(sqlite3* database, const char* sql) {
  sqlite3_stmt* statement{};
  assert(sqlite3_prepare_v2(database, sql, -1, &statement, nullptr) ==
         SQLITE_OK);
  assert(sqlite3_step(statement) == SQLITE_ROW);
  const int result = sqlite3_column_int(statement, 0);
  assert(sqlite3_finalize(statement) == SQLITE_OK);
  return result;
}

std::filesystem::path temporary_directory() {
  std::string pattern = "/tmp/hl-durable-contract-XXXXXX";
  auto* made = ::mkdtemp(pattern.data());
  assert(made != nullptr);
  return made;
}

}  // namespace

int main() {
  const auto root = temporary_directory();
  const auto binding = account();
  std::int64_t now = 1'700'000'000'000;
  auto opened = hp::persistence::open_sqlite_order_store(
      {(root / "orders.db").string(), (root / "epoch.ledger").string(),
       binding, [&] { return now; }});
  assert(opened.has_value());
  auto& store = *opened->order_store;

  const auto first_request = request("principal-a", "request-1");
  const auto first_order = order("principal-a", "client-order-1");
  const auto fingerprint = digest(31);
  auto reserved = store.reserve(
      binding, reserve_command(first_request, first_order, fingerprint));
  assert(reserved.has_value());
  assert(reserved->code == hp::ReserveCode::reserved);
  assert(reserved->request.has_value());
  const auto fence = reserved->request->fence;

  auto duplicate = store.reserve(
      binding, reserve_command(first_request, first_order, fingerprint));
  assert(duplicate.has_value());
  assert(duplicate->code == hp::ReserveCode::in_progress);
  auto divergent = store.lookup(binding, first_request, digest(99));
  assert(divergent.has_value());
  assert(divergent->code == hp::LookupCode::idempotency_conflict);

  const auto second_request = request("principal-a", "request-2");
  auto same_owner = store.reserve(
      binding, reserve_command(second_request, first_order, digest(32)));
  assert(same_owner.has_value());
  assert(same_owner->code == hp::ReserveCode::client_order_exists);
  assert(same_owner->replay.has_value());

  const auto foreign_request = request("principal-b", "request-3");
  const auto foreign_order = order("principal-b", "client-order-1");
  auto foreign = store.reserve(
      binding, reserve_command(foreign_request, foreign_order, digest(33)));
  assert(foreign.has_value());
  assert(foreign->code == hp::ReserveCode::ownership_conflict);

  auto reservation_id = hp::RiskReservationId::parse("risk-1");
  assert(reservation_id.has_value());
  hp::RiskDecisionRecord approval{
      hp::RiskDecision::approved,
      hp::RiskReservationRecord{std::move(*reservation_id), 7, 9,
                                hp::RiskDisposition::reserved},
      std::nullopt};
  auto risk = store.record_risk_decision(binding, first_request, fence, approval);
  assert(risk.has_value());
  assert(risk->current.status == hp::DurableRequestStatus::risk_approved);

  const auto retry_request = request("principal-a", "request-retry");
  const auto retry_order = order("principal-a", "client-order-retry");
  auto retry_reserved = store.reserve(
      binding, reserve_command(retry_request, retry_order, digest(35)));
  assert(retry_reserved.has_value() && retry_reserved->request.has_value());
  const auto retry_fence = retry_reserved->request->fence;
  auto old_reservation_id = hp::RiskReservationId::parse("risk-retry-old");
  assert(old_reservation_id.has_value());
  hp::RiskDecisionRecord old_approval{
      hp::RiskDecision::approved,
      hp::RiskReservationRecord{std::move(*old_reservation_id), 10, 11,
                                hp::RiskDisposition::reserved},
      std::nullopt};

  assert(store.record_risk_decision(binding, retry_request, retry_fence,
                                    old_approval)
             .has_value());
  auto invalid_pair = signing_failure(retry_request, retry_order, false);
  invalid_pair.failure_category = hp::OutcomeFailureCategory::timeout;
  invalid_pair.reason = hp::OutcomeReason::full_fill;
  auto invalid_local_pair = store.record_pre_submit_failure(
      binding, retry_request, retry_fence, invalid_pair);
  assert(!invalid_local_pair.has_value());
  assert(invalid_local_pair.error().code == hp::StoreErrorCode::invalid_record);

  auto post_write = signing_failure(retry_request, retry_order, false);
  post_write.submission_phase = hp::SubmissionPhase::write_started;
  auto invalid_phase = store.record_pre_submit_failure(
      binding, retry_request, retry_fence, post_write);
  assert(!invalid_phase.has_value());
  assert(invalid_phase.error().code == hp::StoreErrorCode::invalid_record);

  auto non_local = signing_failure(retry_request, retry_order, false);
  non_local.source = hp::OutcomeSource::exchange_response;
  non_local.failure_category = hp::OutcomeFailureCategory::exchange_rejection;
  non_local.reason = hp::OutcomeReason::exchange_rejected;
  non_local.submission_phase = hp::SubmissionPhase::awaiting_reply;
  auto invalid_pre_submit = store.record_pre_submit_failure(
      binding, retry_request, retry_fence, non_local);
  assert(!invalid_pre_submit.has_value());
  assert(invalid_pre_submit.error().code == hp::StoreErrorCode::invalid_record);

  auto retryable = store.record_pre_submit_failure(
      binding, retry_request, retry_fence,
      signing_failure(retry_request, retry_order, true));
  assert(retryable.has_value());
  assert(retryable->current.status ==
         hp::DurableRequestStatus::retryable_pre_submit);
  assert(!retryable->current.outcome.has_value());
  assert(!retryable->replay.has_value());

  auto replacement_id = hp::RiskReservationId::parse("risk-retry-new");
  assert(replacement_id.has_value());
  hp::RiskDecisionRecord replacement{
      hp::RiskDecision::approved,
      hp::RiskReservationRecord{std::move(*replacement_id), 12, 13,
                                hp::RiskDisposition::reserved},
      std::nullopt};
  auto rerisked = store.record_risk_decision(
      binding, retry_request, retry_fence, replacement);
  assert(rerisked.has_value());
  assert(rerisked->current.status == hp::DurableRequestStatus::risk_approved);
  assert(rerisked->current.risk == replacement.reservation);
  assert(!rerisked->current.outcome.has_value());

  auto definitive = store.record_pre_submit_failure(
      binding, retry_request, retry_fence,
      signing_failure(retry_request, retry_order, false));
  assert(definitive.has_value());
  assert(definitive->current.status ==
         hp::DurableRequestStatus::invalid_rejected);
  assert(definitive->current.risk.has_value());
  assert(definitive->current.risk->disposition ==
         hp::RiskDisposition::released);
  assert(definitive->replay.has_value());

  auto armed = store.arm_submission(binding, first_request, fence, digest(44), 1234);
  assert(armed.has_value());
  assert(armed->code == hp::ArmCode::armed);
  assert(armed->token.has_value());
  assert(armed->token->attempt_no() == 1);

  hp::StoreResult<hp::OutcomeCommitResult> committed =
      std::unexpected(hp::StoreError{});
  store.commit(binding, fence, accepted(first_request, first_order),
               [&](auto result) { committed = std::move(result); });
  assert(committed.has_value());
  const auto response = committed->outcome.response_json;
  assert(!response.empty() && response.size() <= 4096);

  auto replay = store.lookup(binding, first_request, fingerprint);

  sqlite3* risk_inspection{};
  assert(sqlite3_open_v2((root / "orders.db").c_str(), &risk_inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* released_risk{};
  assert(sqlite3_prepare_v2(
             risk_inspection,
             "SELECT count(*) FROM risk_reservations WHERE "
             "reservation_id='risk-retry-new' AND disposition='released';",
             -1, &released_risk, nullptr) == SQLITE_OK);
  assert(sqlite3_step(released_risk) == SQLITE_ROW);
  assert(sqlite3_column_int(released_risk, 0) == 1);
  assert(sqlite3_finalize(released_risk) == SQLITE_OK);
  assert(sqlite3_close(risk_inspection) == SQLITE_OK);
  assert(replay.has_value());
  assert(replay->code == hp::LookupCode::replay);
  assert(replay->replay->response_json == response);

  const auto prepare_recovery = [&](const hp::RequestKey& request_key,
                                    const hp::ClientOrderKey& client_order,
                                    hp::Sha256Digest fingerprint,
                                    std::string_view risk_id) {
    auto reserved_request = store.reserve(
        binding,
        reserve_command(request_key, client_order, fingerprint));
    assert(reserved_request.has_value() &&
           reserved_request->request.has_value());
    const auto request_fence = reserved_request->request->fence;
    auto parsed_risk_id = hp::RiskReservationId::parse(risk_id);
    assert(parsed_risk_id.has_value());
    hp::RiskDecisionRecord risk_approval{
        hp::RiskDecision::approved,
        hp::RiskReservationRecord{std::move(*parsed_risk_id), 12U, 13U,
                                  hp::RiskDisposition::reserved},
        std::nullopt};
    auto approved = store.record_risk_decision(
        binding, request_key, request_fence, risk_approval);
    assert(approved.has_value());
    auto recovery_armed = store.arm_submission(
        binding, request_key, request_fence, digest(70), 700U);
    assert(recovery_armed.has_value() &&
           recovery_armed->code == hp::ArmCode::armed);
    return request_fence;
  };

  const auto audit_request =
      request("principal-a", "request-audit-recovery");
  const auto audit_order =
      order("principal-a", "client-audit-recovery");
  const auto audit_fingerprint = digest(71);
  const auto audit_fence =
      prepare_recovery(audit_request, audit_order, audit_fingerprint,
                       "risk-audit-recovery");
  const auto audit_outcome =
      reconciled_fill(audit_request, audit_order, "exchange-audit-recovery");
  const hp::ReconciliationEvidence audit_evidence{
      hp::EvidenceSource::startup_order_history, now, digest(72)};
  ReconciledOutcomeMutation audit_mutation{
      binding, audit_request, audit_fence, audit_outcome, audit_evidence};
  auto audit_receipt = opened->audit_sink->transact(
      recovery_event(binding, audit_request, audit_order, audit_fence,
                     audit_outcome, 1U),
      audit_mutation);
  assert(audit_receipt.has_value() && audit_receipt->audit_sequence == 1U);
  auto audited_state =
      store.lookup(binding, audit_request, audit_fingerprint);
  assert(audited_state.has_value() &&
         audited_state->code == hp::LookupCode::replay);
  assert(audited_state->replay.has_value() &&
         audited_state->replay->normalized == audit_outcome);

  auto epoch = opened->epoch_ledger->advance_epoch(binding, fence.fence_epoch);
  assert(epoch.has_value() && *epoch > fence.fence_epoch);
  auto installed = store.install_epoch(binding, *epoch);
  assert(installed.has_value());
  auto stale = store.record_risk_decision(binding, first_request, fence, approval);
  assert(!stale.has_value());
  assert(stale.error().code == hp::StoreErrorCode::stale_fence);
  const auto rollback_request =
      request("principal-a", "request-audit-rollback");
  const auto rollback_order =
      order("principal-a", "client-audit-rollback");
  const auto rollback_fingerprint = digest(73);
  const auto rollback_fence =
      prepare_recovery(rollback_request, rollback_order, rollback_fingerprint,
                       "risk-audit-rollback");
  const auto rollback_outcome = reconciled_fill(
      rollback_request, rollback_order, "exchange-audit-rollback");
  const hp::ReconciliationEvidence rollback_evidence{
      hp::EvidenceSource::startup_order_history, now, digest(74)};
  hp::AccountStateSnapshot rollback_account_state{
      .account = "0xabc",
      .snapshot_generation = 2U,
      .exchange_watermark = 44U,
      .fetched_at = std::chrono::steady_clock::time_point{
          std::chrono::milliseconds{now}},
      .coverage = {true, true, true, true, true, true}};
  hp::runtime::RecoveryCheckpointWrite rollback_batch{
      .account = binding,
      .full_fence = *store.health().current_fence,
      .lifecycle_generation = 2U,
      .transport_generation = 2U,
      .snapshot_generation = 2U,
      .exchange_watermark = 44U,
      .fetched_at = rollback_account_state.fetched_at,
      .account_state = rollback_account_state,
      .reconciliation_complete = true,
      .baseline = {*store.list_recovery_work(
                           binding, hp::RecoveryCursor{}, 16)
                        ->records.rbegin()},
      .outcomes = {{rollback_request, rollback_fence, rollback_outcome,
                    rollback_evidence}},
      .ambiguities = {}};
  const auto rollback_audit =
      recovery_event(binding, rollback_request, rollback_order,
                     rollback_fence, rollback_outcome, 2U);
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::recovery_commit_before_commit,
      hp::StoreErrorCode::io);
  auto rolled_back = opened->audit_sink->transact_recovery(
      rollback_batch,
      std::span<const hp::runtime::AuditEvent>{&rollback_audit, 1U});
  assert(!rolled_back.has_value() &&
         rolled_back.error() == hp::runtime::AuditSinkError::unavailable);
  hp::persistence::clear_sqlite_order_store_failpoint();

  sqlite3* audit_inspection{};
  assert(sqlite3_open_v2((root / "orders.db").c_str(), &audit_inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  assert(scalar(audit_inspection, "SELECT count(*) FROM audit_records;") == 1);
  assert(scalar(
             audit_inspection,
             "SELECT count(*) FROM requests WHERE "
             "principal_id='principal-a' AND "
             "request_id='request-audit-rollback' AND "
             "status='submit_armed' AND outcome_kind IS NULL;") == 1);
  assert(scalar(
             audit_inspection,
             "SELECT count(*) FROM risk_reservations WHERE "
             "reservation_id='risk-audit-rollback' AND "
             "disposition='reserved';") == 1);
  assert(scalar(audit_inspection,
                "SELECT count(*) FROM recovery_checkpoint;") == 0);
  assert(scalar(audit_inspection,
                "SELECT count(*) FROM recovery_projection_outbox;") == 0);
  assert(scalar(audit_inspection,
                "SELECT count(*) FROM recovery_baseline;") == 0);
  assert(sqlite3_close(audit_inspection) == SQLITE_OK);


  opened = {};
  std::filesystem::remove_all(root);
}
