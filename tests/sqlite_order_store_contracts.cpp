#include "account_lease.hpp"
#include "audit.hpp"
#include "durable_order_store.hpp"
#include "sqlite_order_store.hpp"
#include <sqlite3.h>

#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace hp = hyperliquid;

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
hp::NormalizedOrderOutcome rejection(const hp::RequestKey& request,
                                     const hp::ClientOrderKey& order,
                                     hp::OutcomeReason reason) {
  return {hp::CanonicalOrderOutcome::rejected,
          hp::OutcomeSource::local_pre_submit,
          reason == hp::OutcomeReason::invalid_request
              ? hp::OutcomeFailureCategory::validation
              : hp::OutcomeFailureCategory::reservation,
          reason,
          {request.principal_id, std::string{request.request_id.value()},
           std::string{order.client_order_id.value()}, std::nullopt, 0},
          {}, std::nullopt, hp::SubmissionPhase::reserved,
          false, false, false};
}

hp::ReserveCommand reserve_command(const hp::RequestKey& request,
                                   const hp::ClientOrderKey& order) {
  return {request, order, hp::Operation::place_order, digest(44),
          {rejection(request, order, hp::OutcomeReason::duplicate_request),
           rejection(request, order, hp::OutcomeReason::ownership_conflict),
           rejection(request, order, hp::OutcomeReason::invalid_request)}};
}

class ForeignRiskAuditSink final : public hp::risk::RiskAuditSink {
 public:
  std::expected<void, hp::risk::AuditError> record(
      const hp::risk::RiskDecisionRecord&) override {
    ++calls;
    return {};
  }
  std::size_t calls{};
};
}

int main() {
  const auto root = temporary_directory();
  const auto database_path = root / "orders.db";
  const auto ledger_path = root / "epoch.ledger";
  auto first = hp::persistence::open_sqlite_order_store(
      {database_path.string(), ledger_path.string(), binding(), [] { return 1000; }});
  if (!first)
    std::fprintf(stderr, "initial SQLite open failed: %u\n",
                 static_cast<unsigned>(first.error().code));
  assert(first.has_value());
  const auto health = first->order_store->health();
  assert(health.writer_lock_held && health.account_binding_valid);
  assert(health.epoch_ledger_valid && health.schema_valid && health.writable);
  assert(health.current_fence.has_value());

  sqlite3* inspection{};
  assert(sqlite3_open_v2(database_path.c_str(), &inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  assert(scalar(inspection, "PRAGMA foreign_keys;") == 0); // Per-connection.
  assert(scalar(inspection, "SELECT schema_version FROM schema_meta WHERE singleton=1;") == 3);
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

  const auto risk_root = temporary_directory();
  const auto risk_database = risk_root / "orders.db";
  const auto risk_ledger = risk_root / "epoch.ledger";
  auto account_snapshot = std::make_shared<hp::AccountStateSnapshot>();
  account_snapshot->coverage =
      hp::AccountSnapshotCoverage{true, true, true, true, true, true};
  account_snapshot->account = "risk-account";
  account_snapshot->snapshot_generation = 17;
  auto market_snapshot =
      std::make_shared<hp::risk::MarketStateSnapshot>();
  market_snapshot->generation = 19;
  auto risk_store = hp::persistence::open_sqlite_order_store(
      {risk_database.string(), risk_ledger.string(), binding(),
       [] { return 4000; },
       [account_snapshot](std::string_view account)
           -> std::expected<
               std::shared_ptr<const hp::AccountStateSnapshot>,
               hp::risk::SnapshotError> {
         if (account != account_snapshot->account)
           return std::unexpected(hp::risk::SnapshotError::account_unavailable);
         return account_snapshot;
       },
       [market_snapshot](std::span<const std::int64_t>)
           -> std::expected<
               std::shared_ptr<const hp::risk::MarketStateSnapshot>,
               hp::risk::SnapshotError> {
         return market_snapshot;
       }});
  assert(risk_store.has_value());
  assert(risk_store->risk_audit_sink);
  assert(risk_store->risk_authority);

  const hp::RequestKey risk_request{
      *central::PrincipalId::parse("principal-risk"),
      *hp::RequestId::parse("risk-request")};
  const hp::ClientOrderKey risk_order{
      *central::PrincipalId::parse("principal-risk"),
      *hp::ClientOrderId::parse("risk-order")};
  auto risk_reserved = risk_store->order_store->reserve(
      binding(), reserve_command(risk_request, risk_order));
  assert(risk_reserved.has_value());

  const auto evaluated_at =
      std::chrono::steady_clock::time_point{std::chrono::milliseconds{25}};
  hp::risk::RiskDecisionRecord rejected{
      hp::risk::RiskDecision::rejected,
      hp::risk::IntentKind::place,
      risk_request.principal_id,
      risk_request.request_id,
      risk_order.client_order_id,
      "risk-account",
      hp::risk::PolicyNetwork::testnet,
      7,
      17,
      19,
      0,
      hp::risk::RiskCode::order_notional_limit,
      1,
      std::nullopt,
      std::nullopt,
      evaluated_at,
      {1}};
  assert(risk_store->risk_audit_sink->record(rejected).has_value());

  hp::risk::RiskContext context{
      "risk-account", hp::risk::PolicyNetwork::testnet,
      risk_request.principal_id, risk_request.request_id,
      risk_order.client_order_id, evaluated_at};
  auto quantity = hp::risk::SignedDecimal18::from_sign_and_magnitude(
      hp::risk::DecimalSign::positive, hp::risk::Decimal18{1});
  assert(quantity.has_value());
  hp::risk::RiskDelta delta{1, *quantity, hp::risk::NotionalUnits{100}, 1};
  hp::risk::RiskDecisionRecord allowed{
      hp::risk::RiskDecision::allowed,
      hp::risk::IntentKind::place,
      risk_request.principal_id,
      risk_request.request_id,
      risk_order.client_order_id,
      "risk-account",
      hp::risk::PolicyNetwork::testnet,
      7,
      17,
      19,
      0,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      evaluated_at,
      {1}};
  ForeignRiskAuditSink foreign;
  auto risk_view = risk_store->risk_authority->read(
      "risk-account", risk_request.principal_id, {});
  if (!risk_view)
    std::fprintf(stderr, "risk read failed: %u\n",
                 static_cast<unsigned>(risk_view.error()));
  assert(risk_view.has_value());
  auto wrong_sink = risk_store->risk_authority->compare_and_reserve(
      context, 7, 17, 19, 0, std::span{&delta, 1}, allowed, foreign);
  assert(!wrong_sink.has_value());
  assert(wrong_sink.error().error ==
         hp::risk::ReservationError::audit_unavailable);
  assert(foreign.calls == 0);

  auto permitted = risk_store->risk_authority->compare_and_reserve(
      context, 7, 17, 19, 0, std::span{&delta, 1}, allowed,
      *risk_store->risk_audit_sink);
  if (!permitted) {
    std::fprintf(stderr, "risk reserve failed: %u",
                 static_cast<unsigned>(permitted.error().error));
    if (permitted.error().store_error)
      std::fprintf(stderr, " store=%u",
                   static_cast<unsigned>(
                       permitted.error().store_error->code));
    std::fputc('\n', stderr);
  }
  assert(permitted.has_value());
  const hp::RequestKey failed_request{
      *central::PrincipalId::parse("principal-risk"),
      *hp::RequestId::parse("risk-request-failed")};
  const hp::ClientOrderKey failed_order{
      *central::PrincipalId::parse("principal-risk"),
      *hp::ClientOrderId::parse("risk-order-failed")};
  auto failed_reserved = risk_store->order_store->reserve(
      binding(), reserve_command(failed_request, failed_order));
  assert(failed_reserved.has_value());
  auto failed_context = context;
  failed_context.request_id = failed_request.request_id;
  failed_context.client_order_id = failed_order.client_order_id;
  auto failed_allow = allowed;
  failed_allow.request_id = failed_request.request_id;
  failed_allow.client_order_id = failed_order.client_order_id;
  hp::persistence::set_sqlite_order_store_failpoint(
      hp::persistence::SqliteStoreFailpoint::audit_before_commit,
      hp::StoreErrorCode::io);
  auto injected = risk_store->risk_authority->compare_and_reserve(
      failed_context, 7, 17, 19, 1, std::span{&delta, 1}, failed_allow,
      *risk_store->risk_audit_sink);
  assert(!injected.has_value());
  hp::persistence::clear_sqlite_order_store_failpoint();
  sqlite3* risk_inspection{};
  assert(sqlite3_open_v2(risk_database.c_str(), &risk_inspection,
                         SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  assert(scalar(risk_inspection, "SELECT count(*) FROM audit_records;") == 2);
  assert(scalar(risk_inspection,
                "SELECT count(*) FROM risk_reservations;") == 1);
  assert(scalar(risk_inspection,
                "SELECT count(*) FROM risk_reservation_deltas;") == 1);
  assert(sqlite3_close(risk_inspection) == SQLITE_OK);
  risk_store = {};
  std::filesystem::remove_all(risk_root);
  std::filesystem::remove_all(root);
}
