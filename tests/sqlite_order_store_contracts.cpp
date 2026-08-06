#include "account_lease.hpp"
#include "audit.hpp"
#include "durable_order_store.hpp"
#include <sqlite3.h>

#include <cassert>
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
hp::AccountBinding binding(unsigned char seed = 1) {
  return {*hp::NetworkId::parse("testnet"), digest(seed)};
}
std::filesystem::path temporary_directory() {
  std::string pattern = "/tmp/hl-sqlite-contract-XXXXXX";
  assert(::mkdtemp(pattern.data()) != nullptr);
  return pattern;
}
int scalar(sqlite3* db, const char* sql) {
  sqlite3_stmt* statement{};
  assert(sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK);
  assert(sqlite3_step(statement) == SQLITE_ROW);
  const int result = sqlite3_column_int(statement, 0);
  assert(sqlite3_finalize(statement) == SQLITE_OK);
  return result;
}
}

int main() {
  const auto root = temporary_directory();
  const auto database_path = root / "orders.db";
  const auto ledger_path = root / "epoch.ledger";
  auto first = hp::persistence::open_sqlite_order_store(
      {database_path.string(), ledger_path.string(), binding(), [] { return 1000; }});
  assert(first.has_value());
  const auto health = first->order_store->health();
  assert(health.writer_lock_held && health.account_binding_valid);
  assert(health.epoch_ledger_valid && health.schema_valid && health.writable);
  assert(health.current_fence.has_value());

  sqlite3* inspection{};
  assert(sqlite3_open_v2(database_path.c_str(), &inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  assert(scalar(inspection, "PRAGMA foreign_keys;") == 0); // Per-connection.
  assert(scalar(inspection, "SELECT schema_version FROM schema_meta WHERE singleton=1;") == 2);
  assert(scalar(inspection, "SELECT fence_epoch>0 FROM schema_meta WHERE singleton=1;") == 1);
  sqlite3_stmt* mode{};
  assert(sqlite3_prepare_v2(inspection, "PRAGMA journal_mode;", -1, &mode, nullptr) == SQLITE_OK);
  assert(sqlite3_step(mode) == SQLITE_ROW);
  assert(std::string{reinterpret_cast<const char*>(sqlite3_column_text(mode, 0))} == "wal");
  sqlite3_finalize(mode);
  sqlite3_close(inspection);

  struct stat status {};
  assert(::stat(database_path.c_str(), &status) == 0);
  assert((status.st_mode & 0077) == 0);
  assert(::stat(ledger_path.c_str(), &status) == 0);
  assert((status.st_mode & 0077) == 0);

  auto contender = hp::persistence::open_sqlite_order_store(
      {database_path.string(), ledger_path.string(), binding(), [] { return 1001; }});
  assert(!contender.has_value());
  assert(contender.error().code == hp::StoreErrorCode::busy);

  first = {};
  auto mismatch = hp::persistence::open_sqlite_order_store(
      {database_path.string(), ledger_path.string(), binding(9), [] { return 1002; }});
  assert(!mismatch.has_value());
  assert(mismatch.error().code == hp::StoreErrorCode::account_mismatch);

  auto relative = hp::persistence::open_sqlite_order_store(
      {"relative.db", "relative.ledger", binding(), [] { return 1003; }});
  assert(!relative.has_value());
  assert(relative.error().code == hp::StoreErrorCode::invalid_record);

  const auto shape_root = temporary_directory();
  const auto shape_database = shape_root / "orders.db";
  const auto shape_ledger = shape_root / "epoch.ledger";
  auto shaped = hp::persistence::open_sqlite_order_store(
      {shape_database.string(), shape_ledger.string(), binding(),
       [] { return 2000; }});
  assert(shaped.has_value());
  shaped = {};
  sqlite3* shape_edit{};
  assert(sqlite3_open_v2(shape_database.c_str(), &shape_edit,
                         SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  assert(sqlite3_exec(shape_edit, "DROP INDEX evidence_request_idx;", nullptr,
                      nullptr, nullptr) == SQLITE_OK);
  assert(sqlite3_close(shape_edit) == SQLITE_OK);
  auto invalid_shape = hp::persistence::open_sqlite_order_store(
      {shape_database.string(), shape_ledger.string(), binding(),
       [] { return 2001; }});
  assert(!invalid_shape.has_value());
  assert(invalid_shape.error().code == hp::StoreErrorCode::corrupt);
  std::filesystem::remove_all(shape_root);

  const auto partial_root = temporary_directory();
  const auto partial_database = partial_root / "orders.db";
  const auto partial_ledger = partial_root / "epoch.ledger";
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::open_after_ledger_fsync,
      hp::StoreErrorCode::io);
  auto seeded_ledger = hp::persistence::open_sqlite_order_store(
      {partial_database.string(), partial_ledger.string(), binding(),
       [] { return 3000; }});
  assert(!seeded_ledger.has_value());
  hp::persistence::clear_sqlite_order_store_failpoint();
  sqlite3* partial{};
  assert(sqlite3_open_v2(partial_database.c_str(), &partial,
                         SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                         nullptr) == SQLITE_OK);
  assert(sqlite3_exec(partial, "CREATE TABLE requests(id INTEGER);", nullptr,
                      nullptr, nullptr) == SQLITE_OK);
  assert(sqlite3_close(partial) == SQLITE_OK);
  assert(::chmod(partial_database.c_str(), 0600) == 0);
  auto invalid_partial = hp::persistence::open_sqlite_order_store(
      {partial_database.string(), partial_ledger.string(), binding(),
       [] { return 3001; }});
  assert(!invalid_partial.has_value());
  assert(invalid_partial.error().code == hp::StoreErrorCode::corrupt);
  std::filesystem::remove_all(partial_root);
  std::filesystem::remove_all(root);
}
