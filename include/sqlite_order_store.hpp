#pragma once

#include "account_lease.hpp"
#include "audit.hpp"
#include "durable_order_store.hpp"
#include "risk_state.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hyperliquid::persistence {

enum class SqliteStoreFailpoint : std::uint8_t {
  none,
  open_after_ledger_fsync,
  migration_before_commit,
  reserve_before_commit,
  risk_before_commit,
  arm_before_commit,
  outcome_before_commit,
  recovery_claim_before_commit,
  recovery_commit_before_commit,
  epoch_before_commit,
  audit_before_commit,
  lease_before_commit,
};

using AccountRiskSnapshotRead = std::function<std::expected<
    std::shared_ptr<const AccountStateSnapshot>, risk::SnapshotError>(
    std::string_view account)>;
using MarketRiskSnapshotRead = std::function<std::expected<
    std::shared_ptr<const risk::MarketStateSnapshot>, risk::SnapshotError>(
    std::span<const std::int64_t> assets)>;

struct SqliteOrderStoreConfig final {
  std::string database_path;
  std::string epoch_ledger_path;
  AccountBinding account;
  std::function<std::int64_t()> wall_clock;
  AccountRiskSnapshotRead account_risk_snapshot;
  MarketRiskSnapshotRead market_risk_snapshot;
};

struct SqlitePersistence final {
  std::shared_ptr<DurableOrderStore> order_store;
  std::shared_ptr<DurableEpochLedger> epoch_ledger;
  std::shared_ptr<runtime::AccountLeaseDurability> lease_durability;
  std::shared_ptr<runtime::DurableAuditSink> audit_sink;
  std::shared_ptr<risk::RiskStateAuthority> risk_authority;
  std::shared_ptr<risk::RiskAuditSink> risk_audit_sink;
};

[[nodiscard]] StoreResult<SqlitePersistence> open_sqlite_order_store(
    SqliteOrderStoreConfig config);

// Deterministic fault injection is exported for focused durability verification;
// production callers leave the failpoint cleared.
void set_sqlite_order_store_failpoint(SqliteStoreFailpoint point,
                                      StoreErrorCode error) noexcept;
void clear_sqlite_order_store_failpoint() noexcept;

}  // namespace hyperliquid::persistence
