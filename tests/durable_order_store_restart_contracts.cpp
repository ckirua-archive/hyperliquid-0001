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
#include <sys/stat.h>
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
void set_sqlite_order_store_failpoint(SqliteStoreFailpoint,
                                      StoreErrorCode) noexcept;
void clear_sqlite_order_store_failpoint() noexcept;
}

namespace {
hp::Sha256Digest digest(unsigned char seed) {
  hp::Sha256Digest::Bytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(seed + i);
  return hp::Sha256Digest{bytes};
}
hp::AccountBinding account() {
  return {*hp::NetworkId::parse("testnet"), digest(2)};
}
hp::NormalizedOrderOutcome local_rejection(const hp::RequestKey& request,
                                           const hp::ClientOrderKey& order,
                                           hp::OutcomeReason reason) {
  return {hp::CanonicalOrderOutcome::rejected, hp::OutcomeSource::local_pre_submit,
          reason == hp::OutcomeReason::invalid_request
              ? hp::OutcomeFailureCategory::validation
              : hp::OutcomeFailureCategory::reservation,
          reason,
          {request.principal_id, std::string{request.request_id.value()},
           std::string{order.client_order_id.value()}, std::nullopt, 0},
          {}, std::nullopt, hp::SubmissionPhase::reserved, false, false, false};
}
hp::NormalizedOrderOutcome accepted(const hp::RequestKey& request,
                                    const hp::ClientOrderKey& order) {
  return {hp::CanonicalOrderOutcome::open, hp::OutcomeSource::reconciliation,
          hp::OutcomeFailureCategory::none, hp::OutcomeReason::resting,
          {request.principal_id, std::string{request.request_id.value()},
           std::string{order.client_order_id.value()}, std::string{"exchange-recovered"}, 88},
          {}, std::nullopt, hp::SubmissionPhase::awaiting_reply, false, false, false};
}
std::filesystem::path temporary_directory() {
  std::string pattern = "/tmp/hl-restart-contract-XXXXXX";
  assert(::mkdtemp(pattern.data()) != nullptr);
  return pattern;
}
}

int main() {
  const auto root = temporary_directory();
  const auto db = root / "orders.db";
  const auto ledger = root / "epoch.ledger";
  const auto binding = account();
  std::int64_t now = 5000;
  std::size_t upstream_submissions = 0;

  const hp::RequestKey request{*central::PrincipalId::parse("principal-a"),
                               *hp::RequestId::parse("restart-request")};
  const hp::ClientOrderKey order{*central::PrincipalId::parse("principal-a"),
                                 *hp::ClientOrderId::parse("restart-order")};
  const auto fingerprint = digest(10);
  hp::ReserveCommand command{
      request, order, hp::Operation::place_order, fingerprint,
      {local_rejection(request, order, hp::OutcomeReason::duplicate_request),
       local_rejection(request, order, hp::OutcomeReason::ownership_conflict),
       local_rejection(request, order, hp::OutcomeReason::invalid_request)}};

  auto first = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [&] { return now; }});
  assert(first.has_value());
  auto reserved = first->order_store->reserve(binding, command);
  assert(reserved.has_value());
  const auto original_fence = reserved->request->fence;
  auto reservation_id = hp::RiskReservationId::parse("restart-risk");
  hp::RiskDecisionRecord approval{
      hp::RiskDecision::approved,
      hp::RiskReservationRecord{std::move(*reservation_id), 1, 1,
                                hp::RiskDisposition::reserved},
      std::nullopt};
  assert(first->order_store->record_risk_decision(
      binding, request, original_fence, approval).has_value());
  auto armed = first->order_store->arm_submission(
      binding, request, original_fence, digest(12), 99);
  assert(armed.has_value() && armed->token.has_value());
  // The durable barrier is committed. Simulate that process death happens
  // before any socket write: recovery must still never submit automatically.
  first = {};

  ++now;
  auto restarted = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [&] { return now; }});
  assert(restarted.has_value());
  auto page = restarted->order_store->list_recovery_work(
      binding, hp::RecoveryCursor{}, 16);
  assert(page.has_value() && page->records.size() == 1);
  assert(page->records.front().status == hp::DurableRequestStatus::uncertain);
  assert(page->records.front().fence.fence_epoch > original_fence.fence_epoch);
  assert(upstream_submissions == 0);

  const auto recovery_fence = page->records.front().fence;
  auto claimed = restarted->order_store->claim_reconciliation(
      binding, request, recovery_fence, now, now + 1000);
  assert(claimed.has_value() && claimed->code == hp::ClaimCode::claimed);
  assert(claimed->current.fence.fence_counter > recovery_fence.fence_counter);

  hp::ReconciliationEvidence evidence{
      hp::EvidenceSource::startup_order_history, now, digest(13)};
  auto resolved = restarted->order_store->record_reconciled_outcome(
      binding, request, claimed->current.fence, accepted(request, order), evidence);
  assert(resolved.has_value());
  const auto canonical_response = resolved->outcome.response_json;
  assert(!canonical_response.empty());
  assert(upstream_submissions == 0);
  restarted = {};

  ++now;
  auto final_process = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [&] { return now; }});
  assert(final_process.has_value());
  auto replay = final_process->order_store->lookup(binding, request, fingerprint);
  assert(replay.has_value() && replay->code == hp::LookupCode::replay);
  assert(replay->replay->response_json == canonical_response);
  assert(upstream_submissions == 0);

  const auto lease_epoch =
      final_process->order_store->health().current_fence->fence_epoch;
  hp::runtime::LeaseHolderId holder{};
  hp::runtime::HostBootId boot{};
  holder.bytes.fill(std::byte{0x11});
  boot.bytes.fill(std::byte{0x22});
  const hp::runtime::LeaseTime lease_now{
      std::chrono::milliseconds{10'000}};
  auto lease = final_process->lease_durability->acquire(
      binding, holder, boot, lease_epoch, lease_now,
      std::chrono::milliseconds{5'000}, std::chrono::milliseconds{0});
  assert(lease.has_value());
  auto next_epoch =
      final_process->epoch_ledger->advance_epoch(binding, lease_epoch);
  assert(next_epoch.has_value());
  assert(final_process->order_store->install_epoch(binding, *next_epoch)
             .has_value());
  auto stale_renewal = final_process->lease_durability->renew(
      *lease, lease_now + std::chrono::milliseconds{1},
      std::chrono::milliseconds{5'000});
  assert(!stale_renewal.has_value());
  assert(stale_renewal.error() == hp::runtime::LeaseError::stale_fence);
  auto stale_release = final_process->lease_durability->release(
      *lease, lease_now + std::chrono::milliseconds{1},
      hp::runtime::LeaseReleaseReason::graceful_shutdown);
  assert(!stale_release.has_value());
  assert(stale_release.error() == hp::runtime::LeaseError::stale_fence);

  const auto empty_root = temporary_directory();
  const auto empty_db = empty_root / "orders.db";
  const auto empty_ledger = empty_root / "epoch.ledger";
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::open_after_ledger_fsync,
      hp::StoreErrorCode::io);
  auto interrupted_create = hp::persistence::open_sqlite_order_store(
      {empty_db.string(), empty_ledger.string(), binding,
       [] { return 7000; }});
  assert(!interrupted_create.has_value());
  hp::persistence::clear_sqlite_order_store_failpoint();
  sqlite3* empty_database{};
  assert(sqlite3_open_v2(empty_db.c_str(), &empty_database,
                         SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                         nullptr) == SQLITE_OK);
  assert(sqlite3_close(empty_database) == SQLITE_OK);
  assert(::chmod(empty_db.c_str(), 0600) == 0);
  auto resumed_create = hp::persistence::open_sqlite_order_store(
      {empty_db.string(), empty_ledger.string(), binding,
       [] { return 7001; }});
  assert(resumed_create.has_value());
  assert(resumed_create->order_store->health().schema_valid);
  resumed_create = {};
  std::filesystem::remove_all(empty_root);
  final_process = {};
  std::filesystem::remove_all(root);
}
