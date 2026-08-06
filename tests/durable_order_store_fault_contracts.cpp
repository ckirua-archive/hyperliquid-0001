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
void set_sqlite_order_store_failpoint(SqliteStoreFailpoint, StoreErrorCode) noexcept;
void clear_sqlite_order_store_failpoint() noexcept;
StoreResult<SqlitePersistence> open_sqlite_order_store(SqliteOrderStoreConfig);
}

namespace {
hp::Sha256Digest digest(unsigned char seed) {
  hp::Sha256Digest::Bytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(seed + i);
  return hp::Sha256Digest{bytes};
}
hp::AccountBinding account() {
  return {*hp::NetworkId::parse("testnet"), digest(1)};
}
hp::NormalizedOrderOutcome rejected(const hp::RequestKey& request,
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
hp::ReserveCommand command(const hp::RequestKey& request,
                           const hp::ClientOrderKey& order) {
  return {request, order, hp::Operation::place_order, digest(7),
          {rejected(request, order, hp::OutcomeReason::duplicate_request),
           rejected(request, order, hp::OutcomeReason::ownership_conflict),
           rejected(request, order, hp::OutcomeReason::invalid_request)}};
}
std::filesystem::path temporary_directory() {
  std::string pattern = "/tmp/hl-fault-contract-XXXXXX";
  assert(::mkdtemp(pattern.data()) != nullptr);
  return pattern;
}
int row_count(const std::filesystem::path& path, const char* table) {
  sqlite3* db{};
  assert(sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  const std::string sql = std::string{"SELECT count(*) FROM "} + table + ';';
  sqlite3_stmt* statement{};
  assert(sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  assert(sqlite3_step(statement) == SQLITE_ROW);
  const int count = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(db);
  return count;
}

hp::runtime::AuditEvent reservation_event(
    const hp::AccountBinding& binding, const hp::RequestKey& request,
    const hp::ClientOrderKey& order, central::FenceToken fence,
    unsigned char marker) {
  hp::runtime::AuditId id;
  id.bytes.fill(static_cast<std::byte>(marker));
  return hp::runtime::AuditEvent{
      .audit_id = id,
      .event_type = hp::runtime::AuditEventType::durable_reservation,
      .account = binding,
      .principal_id = request.principal_id,
      .request_id = request.request_id,
      .client_order_id = order.client_order_id,
      .fence = fence,
      .action = hp::runtime::AuditAction::place,
      .decision = hp::runtime::AuditDecision::accepted,
      .request_state_after = hp::DurableRequestStatus::reserved,
      .client_order_state_after = hp::DurableClientOrderStatus::reserved,
      .service_version = digest(90),
      .deployment_id = "fault-contract"};
}

class ReserveAuditMutation final : public hp::runtime::AuditStateMutation {
 public:
  ReserveAuditMutation(hp::AccountBinding binding, hp::ReserveCommand command,
                       bool reject_after)
      : binding_(std::move(binding)), command_(std::move(command)),
        reject_after_(reject_after) {}

  std::expected<void, hp::runtime::AuditSinkError> apply(
      hp::runtime::AuditTransactionContext& transaction) override {
    auto* store = transaction.durable_order_store();
    assert(store != nullptr);
    auto reserved = store->reserve(binding_, command_);
    if (!reserved)
      return std::unexpected(hp::runtime::AuditSinkError::unavailable);
    if (reject_after_)
      return std::unexpected(hp::runtime::AuditSinkError::rejected);
    return {};
  }

 private:
  hp::AccountBinding binding_;
  hp::ReserveCommand command_;
  bool reject_after_;
};
}

int main() {
  const auto root = temporary_directory();
  const auto db = root / "orders.db";
  const auto ledger = root / "epoch.ledger";
  const auto binding = account();
  auto opened = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [] { return 1000; }});
  assert(opened.has_value());

  const hp::RequestKey request{*central::PrincipalId::parse("principal-a"),
                               *hp::RequestId::parse("request-fault")};
  const hp::ClientOrderKey order{*central::PrincipalId::parse("principal-a"),
                                 *hp::ClientOrderId::parse("order-fault")};
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::reserve_before_commit,
      hp::StoreErrorCode::full);
  auto failed = opened->order_store->reserve(binding, command(request, order));
  assert(!failed.has_value());
  assert(failed.error().code == hp::StoreErrorCode::full);
  assert(!opened->order_store->health().writable);
  opened = {};
  assert(row_count(db, "requests") == 0);
  assert(row_count(db, "client_orders") == 0);

  hp::persistence::clear_sqlite_order_store_failpoint();
  auto restarted = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [] { return 1001; }});
  assert(restarted.has_value());
  assert(restarted->order_store->health().writable);
  auto reserved = restarted->order_store->reserve(binding, command(request, order));
  assert(reserved.has_value());
  assert(row_count(db, "requests") == 1);
  assert(row_count(db, "client_orders") == 1);

  restarted = {};
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::open_after_ledger_fsync,
      hp::StoreErrorCode::io);
  auto interrupted = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [] { return 1002; }});
  assert(!interrupted.has_value());
  hp::persistence::clear_sqlite_order_store_failpoint();
  auto recovered = hp::persistence::open_sqlite_order_store(
      {db.string(), ledger.string(), binding, [] { return 1003; }});
  assert(recovered.has_value());
  assert(recovered->order_store->health().current_fence->fence_epoch >
         reserved->request->fence.fence_epoch);

  hp::runtime::LeaseHolderId audit_holder{};
  hp::runtime::HostBootId audit_boot{};
  audit_holder.bytes.fill(std::byte{0x31});
  audit_boot.bytes.fill(std::byte{0x32});
  const auto audit_lease = recovered->lease_durability->acquire(
      binding, audit_holder, audit_boot,
      recovered->order_store->health().current_fence->fence_epoch,
      hp::runtime::LeaseTime{std::chrono::milliseconds{10}},
      std::chrono::milliseconds{100}, std::chrono::milliseconds{0});
  assert(audit_lease.has_value());

  const auto rollback_request = hp::RequestKey{
      *central::PrincipalId::parse("principal-a"),
      *hp::RequestId::parse("request-audit-rollback")};
  const auto rollback_order = hp::ClientOrderKey{
      *central::PrincipalId::parse("principal-a"),
      *hp::ClientOrderId::parse("order-audit-rollback")};
  const auto before_fence = *recovered->order_store->health().current_fence;
  const central::FenceToken rollback_fence = before_fence;
  ReserveAuditMutation rollback_mutation{
      binding, command(rollback_request, rollback_order), true};
  auto rolled_back = recovered->audit_sink->transact(
      reservation_event(binding, rollback_request, rollback_order,
                        rollback_fence, 1),
      rollback_mutation);
  assert(!rolled_back.has_value());
  assert(row_count(db, "requests") == 1);
  assert(row_count(db, "audit_records") == 0);
  assert(recovered->order_store->health().current_fence == before_fence);

  const auto commit_request = hp::RequestKey{
      *central::PrincipalId::parse("principal-a"),
      *hp::RequestId::parse("request-audit-commit")};
  const auto commit_order = hp::ClientOrderKey{
      *central::PrincipalId::parse("principal-a"),
      *hp::ClientOrderId::parse("order-audit-commit")};
  ReserveAuditMutation commit_mutation{
      binding, command(commit_request, commit_order), false};
  auto audit_committed = recovered->audit_sink->transact(
      reservation_event(binding, commit_request, commit_order,
                        rollback_fence, 2),
      commit_mutation);
  assert(audit_committed.has_value());
  assert(row_count(db, "requests") == 2);
  assert(row_count(db, "audit_records") == 1);

  recovered = {};

  const auto migration_root = temporary_directory();
  const auto migration_db = migration_root / "orders.db";
  const auto migration_ledger = migration_root / "epoch.ledger";
  auto v2 = hp::persistence::open_sqlite_order_store(
      {migration_db.string(), migration_ledger.string(), binding,
       [] { return 2000; }});
  assert(v2.has_value());
  const auto pre_migration_epoch =
      v2->order_store->health().current_fence->fence_epoch;
  v2 = {};
  sqlite3* migration_edit{};
  assert(sqlite3_open_v2(migration_db.c_str(), &migration_edit,
                         SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  assert(sqlite3_exec(
             migration_edit,
             "DROP TABLE recovery_checkpoint;"
             "DROP TABLE recovery_projection_outbox;"
             "DROP TABLE recovery_ambiguities;"
             "DROP TABLE recovery_baseline;"
             "UPDATE schema_meta SET schema_version=2 WHERE singleton=1;",
             nullptr, nullptr, nullptr) == SQLITE_OK);
  assert(sqlite3_close(migration_edit) == SQLITE_OK);

  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::migration_before_commit,
      hp::StoreErrorCode::io);
  auto migration_failed = hp::persistence::open_sqlite_order_store(
      {migration_db.string(), migration_ledger.string(), binding,
       [] { return 2001; }});
  assert(!migration_failed.has_value());
  hp::persistence::clear_sqlite_order_store_failpoint();
  sqlite3* migration_inspection{};
  assert(sqlite3_open_v2(migration_db.c_str(), &migration_inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* migration_state{};
  assert(sqlite3_prepare_v2(
             migration_inspection,
             "SELECT schema_version,fence_epoch FROM schema_meta WHERE singleton=1;",
             -1, &migration_state, nullptr) == SQLITE_OK);
  assert(sqlite3_step(migration_state) == SQLITE_ROW);
  assert(sqlite3_column_int64(migration_state, 0) == 2);
  assert(static_cast<std::uint64_t>(
             sqlite3_column_int64(migration_state, 1)) ==
         pre_migration_epoch);
  assert(sqlite3_finalize(migration_state) == SQLITE_OK);
  assert(sqlite3_close(migration_inspection) == SQLITE_OK);
  auto migration_restarted = hp::persistence::open_sqlite_order_store(
      {migration_db.string(), migration_ledger.string(), binding,
       [] { return 2002; }});
  assert(migration_restarted.has_value());
  migration_restarted = {};
  std::filesystem::remove_all(migration_root);
  recovered = {};
  std::filesystem::remove_all(root);
}
