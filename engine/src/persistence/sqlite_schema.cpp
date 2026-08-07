#include <sqlite3.h>
#include <array>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace hyperliquid::persistence {

namespace {

constexpr std::int64_t kLatestSchemaVersion = 3;

int execute(sqlite3* database, const char* sql) noexcept {
  return sqlite3_exec(database, sql, nullptr, nullptr, nullptr);
}

int create_version_one(sqlite3* database) noexcept {
  return execute(database, R"SQL(
CREATE TABLE schema_meta (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  schema_version INTEGER NOT NULL CHECK (schema_version BETWEEN 1 AND 3),
  network TEXT NOT NULL CHECK (length(CAST(network AS BLOB)) BETWEEN 1 AND 128),
  signer_account_fingerprint TEXT NOT NULL
    CHECK (length(signer_account_fingerprint) = 64),
  fence_epoch INTEGER NOT NULL CHECK (fence_epoch >= 0),
  fence_counter INTEGER NOT NULL DEFAULT 0 CHECK (fence_counter >= 0),
  durable_sequence INTEGER NOT NULL DEFAULT 0 CHECK (durable_sequence >= 0),
  quarantined INTEGER NOT NULL DEFAULT 0 CHECK (quarantined IN (0, 1)),
  created_at_ms INTEGER NOT NULL,
  migrated_at_ms INTEGER NOT NULL
) STRICT;

CREATE TABLE requests (
  principal_id TEXT NOT NULL
    CHECK (length(CAST(principal_id AS BLOB)) BETWEEN 1 AND 128),
  request_id TEXT NOT NULL
    CHECK (length(CAST(request_id AS BLOB)) BETWEEN 1 AND 128),
  client_order_principal_id TEXT NOT NULL
    CHECK (length(CAST(client_order_principal_id AS BLOB)) BETWEEN 1 AND 128),
  client_order_id TEXT NOT NULL
    CHECK (length(CAST(client_order_id AS BLOB)) BETWEEN 1 AND 128),
  operation TEXT NOT NULL CHECK (operation IN ('place_order', 'cancel_order')),
  fence_epoch INTEGER NOT NULL CHECK (fence_epoch >= 0),
  fence_counter INTEGER NOT NULL CHECK (fence_counter > 0),
  request_fingerprint BLOB NOT NULL CHECK (length(request_fingerprint) = 32),
  status TEXT NOT NULL CHECK (status IN (
    'reserved', 'risk_approved', 'retryable_pre_submit', 'submit_armed',
    'uncertain', 'accepted', 'upstream_rejected', 'risk_rejected',
    'invalid_rejected')),
  risk_reservation_id TEXT,
  risk_policy_epoch INTEGER,
  risk_snapshot_version INTEGER,
  risk_disposition TEXT CHECK (risk_disposition IS NULL OR risk_disposition IN (
    'reserved', 'submission_unknown', 'open', 'released')),
  action_hash BLOB CHECK (action_hash IS NULL OR length(action_hash) = 32),
  nonce INTEGER,
  attempt_no INTEGER CHECK (attempt_no IS NULL OR attempt_no = 1),
  submit_armed_at_ms INTEGER,
  outcome_kind TEXT CHECK (outcome_kind IS NULL OR outcome_kind IN (
    'accepted', 'open', 'partially_filled', 'filled', 'canceled',
    'rejected', 'indeterminate')),
  outcome_source INTEGER,
  outcome_category INTEGER,
  outcome_reason INTEGER,
  exact_quantity TEXT,
  exact_filled_quantity TEXT,
  exact_remaining_quantity TEXT,
  exchange_sequence INTEGER,
  submission_phase INTEGER,
  outcome_retryable INTEGER CHECK (
    outcome_retryable IS NULL OR outcome_retryable IN (0, 1)),
  reconciliation_required INTEGER CHECK (
    reconciliation_required IS NULL OR reconciliation_required IN (0, 1)),
  simulated INTEGER CHECK (simulated IS NULL OR simulated IN (0, 1)),
  transport_id INTEGER,
  durable_sequence INTEGER UNIQUE,
  exchange_order_id TEXT CHECK (
    exchange_order_id IS NULL OR
    length(CAST(exchange_order_id AS BLOB)) BETWEEN 1 AND 128),
  response_json TEXT CHECK (
    response_json IS NULL OR length(CAST(response_json AS BLOB)) <= 4096),
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  completed_at_ms INTEGER,
  next_reconcile_at_ms INTEGER,
  reconcile_attempts INTEGER NOT NULL DEFAULT 0 CHECK (reconcile_attempts >= 0),
  reconcile_owner_fence_epoch INTEGER,
  reconcile_owner_fence_counter INTEGER,
  reconcile_claim_until_ms INTEGER,
  PRIMARY KEY (principal_id, request_id)
) WITHOUT ROWID, STRICT;

CREATE TABLE client_orders (
  principal_id TEXT NOT NULL
    CHECK (length(CAST(principal_id AS BLOB)) BETWEEN 1 AND 128),
  client_order_id TEXT NOT NULL
    CHECK (length(CAST(client_order_id AS BLOB)) BETWEEN 1 AND 128),
  first_request_principal_id TEXT NOT NULL,
  first_request_id TEXT NOT NULL,
  last_request_principal_id TEXT NOT NULL,
  last_request_id TEXT NOT NULL,
  request_fingerprint BLOB NOT NULL CHECK (length(request_fingerprint) = 32),
  status TEXT NOT NULL CHECK (status IN (
    'reserved', 'risk_approved', 'submit_armed', 'uncertain', 'open',
    'rejected', 'canceled', 'filled')),
  exchange_order_id TEXT CHECK (
    exchange_order_id IS NULL OR
    length(CAST(exchange_order_id AS BLOB)) BETWEEN 1 AND 128),
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (principal_id, client_order_id),
  UNIQUE (client_order_id),
  FOREIGN KEY (first_request_principal_id, first_request_id)
    REFERENCES requests(principal_id, request_id)
    DEFERRABLE INITIALLY DEFERRED
) WITHOUT ROWID, STRICT;

CREATE TABLE risk_reservations (
  reservation_id TEXT PRIMARY KEY
    CHECK (length(CAST(reservation_id AS BLOB)) BETWEEN 1 AND 128),
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  policy_epoch INTEGER NOT NULL CHECK (policy_epoch >= 0),
  snapshot_version INTEGER NOT NULL CHECK (snapshot_version >= 0),
  disposition TEXT NOT NULL CHECK (disposition IN (
    'reserved', 'submission_unknown', 'open', 'released')),
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  UNIQUE (principal_id, request_id),
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
) WITHOUT ROWID, STRICT;

CREATE TABLE reconciliation_evidence (
  evidence_id INTEGER PRIMARY KEY,
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  source INTEGER NOT NULL CHECK (source BETWEEN 0 AND 3),
  observed_at_ms INTEGER NOT NULL,
  evidence_hash BLOB NOT NULL CHECK (length(evidence_hash) = 32),
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
) STRICT;

CREATE TABLE account_lease (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  holder BLOB NOT NULL CHECK (length(holder) = 16),
  host_boot BLOB NOT NULL CHECK (length(host_boot) = 16),
  fence_epoch INTEGER NOT NULL,
  fence_counter INTEGER NOT NULL,
  lease_generation INTEGER NOT NULL CHECK (lease_generation > 0),
  acquired_at_ticks INTEGER NOT NULL,
  renewed_at_ticks INTEGER NOT NULL,
  expires_at_ticks INTEGER NOT NULL,
  takeover_not_before_ticks INTEGER NOT NULL,
  release_reason INTEGER
) STRICT;

CREATE TABLE audit_chain (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  sequence INTEGER NOT NULL CHECK (sequence >= 0),
  record_hash BLOB NOT NULL CHECK (length(record_hash) = 32)
) STRICT;
INSERT INTO audit_chain(singleton, sequence, record_hash) VALUES(1, 0, zeroblob(32));

CREATE TABLE audit_records (
  audit_sequence INTEGER PRIMARY KEY CHECK (audit_sequence > 0),
  occurred_at_ms INTEGER NOT NULL,
  previous_record_hash BLOB NOT NULL CHECK (length(previous_record_hash) = 32),
  record_hash BLOB NOT NULL CHECK (length(record_hash) = 32),
  encoded_event TEXT NOT NULL CHECK (length(CAST(encoded_event AS BLOB)) <= 8192)
) STRICT;

CREATE INDEX requests_recovery_idx
  ON requests(status, next_reconcile_at_ms, principal_id, request_id);
CREATE INDEX client_orders_exchange_idx
  ON client_orders(exchange_order_id) WHERE exchange_order_id IS NOT NULL;
CREATE INDEX evidence_request_idx
  ON reconciliation_evidence(principal_id, request_id, evidence_id);
)SQL");
}

int migrate_to_version_two(sqlite3* database, std::int64_t now_ms) noexcept {
  // Version two freezes the schema-v2 canonical response contract. Version one
  // already stores every structured field; this guarded migration records the
  // semantic cutover and gives interrupted upgrades one atomic boundary.
  sqlite3_stmt* statement = nullptr;
  int code = sqlite3_prepare_v2(
      database,
      "UPDATE schema_meta SET schema_version=2,migrated_at_ms=? WHERE singleton=1;",
      -1, &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 1, now_ms);
  if (code == SQLITE_OK && sqlite3_step(statement) != SQLITE_DONE)
    code = sqlite3_errcode(database);
  const int finalize_code = sqlite3_finalize(statement);
  return code == SQLITE_OK ? finalize_code : code;
}

int migrate_to_version_three(sqlite3* database, std::int64_t now_ms) noexcept {
  int code = execute(database, R"SQL(
ALTER TABLE schema_meta RENAME TO schema_meta_v2;
CREATE TABLE schema_meta (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  schema_version INTEGER NOT NULL CHECK (schema_version BETWEEN 1 AND 3),
  network TEXT NOT NULL CHECK (length(CAST(network AS BLOB)) BETWEEN 1 AND 128),
  signer_account_fingerprint TEXT NOT NULL
    CHECK (length(signer_account_fingerprint) = 64),
  fence_epoch INTEGER NOT NULL CHECK (fence_epoch >= 0),
  fence_counter INTEGER NOT NULL DEFAULT 0 CHECK (fence_counter >= 0),
  durable_sequence INTEGER NOT NULL DEFAULT 0 CHECK (durable_sequence >= 0),
  quarantined INTEGER NOT NULL DEFAULT 0 CHECK (quarantined IN (0, 1)),
  created_at_ms INTEGER NOT NULL,
  migrated_at_ms INTEGER NOT NULL
) STRICT;
INSERT INTO schema_meta(
  singleton,schema_version,network,signer_account_fingerprint,fence_epoch,
  fence_counter,durable_sequence,quarantined,created_at_ms,migrated_at_ms)
SELECT singleton,3,network,signer_account_fingerprint,fence_epoch,
  fence_counter,durable_sequence,quarantined,created_at_ms,migrated_at_ms
FROM schema_meta_v2;
DROP TABLE schema_meta_v2;

CREATE TABLE recovery_baseline (
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  fence_epoch INTEGER NOT NULL,
  fence_counter INTEGER NOT NULL,
  snapshot_generation INTEGER NOT NULL,
  PRIMARY KEY (principal_id, request_id),
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
) WITHOUT ROWID, STRICT;

CREATE TABLE recovery_ambiguities (
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  owner_fence_epoch INTEGER NOT NULL,
  owner_fence_counter INTEGER NOT NULL,
  next_reconcile_at_ms INTEGER NOT NULL,
  evidence_source INTEGER,
  evidence_observed_at_ms INTEGER,
  evidence_hash BLOB CHECK (evidence_hash IS NULL OR length(evidence_hash) = 32),
  PRIMARY KEY (principal_id, request_id),
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
) WITHOUT ROWID, STRICT;

CREATE TABLE recovery_projection_outbox (
  durable_sequence INTEGER PRIMARY KEY,
  principal_id TEXT NOT NULL,
  request_id TEXT NOT NULL,
  FOREIGN KEY (principal_id, request_id)
    REFERENCES requests(principal_id, request_id)
) STRICT;

CREATE TABLE recovery_checkpoint (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  fence_epoch INTEGER NOT NULL,
  fence_counter INTEGER NOT NULL,
  lifecycle_generation INTEGER NOT NULL,
  transport_generation INTEGER NOT NULL,
  snapshot_generation INTEGER NOT NULL,
  exchange_watermark INTEGER,
  fetched_at_ticks INTEGER NOT NULL,
  reconciliation_complete INTEGER NOT NULL CHECK (reconciliation_complete IN (0, 1)),
  projection_durable_sequence INTEGER NOT NULL DEFAULT 0,
  committed_at_ms INTEGER NOT NULL
) STRICT;
)SQL");
  if (code != SQLITE_OK) return code;
  sqlite3_stmt* statement = nullptr;
  code = sqlite3_prepare_v2(
      database,
      "UPDATE schema_meta SET schema_version=3,migrated_at_ms=? "
      "WHERE singleton=1;",
      -1, &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 1, now_ms);
  if (code == SQLITE_OK && sqlite3_step(statement) != SQLITE_DONE)
    code = sqlite3_errcode(database);
  const int finalize_code = sqlite3_finalize(statement);
  return code == SQLITE_OK ? finalize_code : code;
}

int create_risk_schema(sqlite3* database) noexcept {
  return execute(database, R"SQL(
CREATE TABLE IF NOT EXISTS risk_ledger_meta (
  singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
  generation INTEGER NOT NULL CHECK (generation >= 0),
  policy_epoch INTEGER NOT NULL CHECK (policy_epoch >= 0)
) STRICT;
INSERT OR IGNORE INTO risk_ledger_meta(singleton,generation,policy_epoch)
  VALUES(1,0,0);
CREATE TABLE IF NOT EXISTS risk_reservation_deltas (
  reservation_id TEXT NOT NULL,
  asset INTEGER NOT NULL,
  worst_case_sign INTEGER NOT NULL CHECK (worst_case_sign BETWEEN 0 AND 2),
  worst_case_magnitude TEXT NOT NULL,
  reserved_reference_notional TEXT NOT NULL,
  open_order_count INTEGER NOT NULL CHECK (open_order_count >= 0),
  released_reference_notional TEXT NOT NULL,
  released_open_order_count INTEGER NOT NULL
    CHECK (released_open_order_count >= 0),
  reduce_only INTEGER NOT NULL CHECK (reduce_only IN (0,1)),
  PRIMARY KEY(reservation_id,asset),
  FOREIGN KEY(reservation_id) REFERENCES risk_reservations(reservation_id)
    ON DELETE CASCADE
) WITHOUT ROWID, STRICT;
)SQL");
}

using SchemaDefinition = std::array<std::string, 4>;

int read_schema_definitions(
    sqlite3* database, std::vector<SchemaDefinition>* definitions) noexcept {
  sqlite3_stmt* statement = nullptr;
  int code = sqlite3_prepare_v2(
      database,
      "SELECT type,name,tbl_name,sql FROM sqlite_schema "
      "WHERE sql IS NOT NULL AND name NOT LIKE 'sqlite_%' "
      "ORDER BY type,name;",
      -1, &statement, nullptr);
  while (code == SQLITE_OK) {
    const int step = sqlite3_step(statement);
    if (step == SQLITE_DONE) break;
    if (step != SQLITE_ROW) {
      code = step;
      break;
    }
    SchemaDefinition definition;
    for (int index = 0; index != 4; ++index) {
      const auto* text = reinterpret_cast<const char*>(
          sqlite3_column_text(statement, index));
      if (text == nullptr) {
        code = SQLITE_CORRUPT;
        break;
      }
      definition[static_cast<std::size_t>(index)] = text;
    }
    if (code == SQLITE_OK) definitions->push_back(std::move(definition));
  }
  const int finalize_code = sqlite3_finalize(statement);
  return code == SQLITE_OK ? finalize_code : code;
}

int validate_canonical_schema(sqlite3* database) noexcept {
  sqlite3* canonical = nullptr;
  int code = sqlite3_open_v2(":memory:", &canonical,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                 SQLITE_OPEN_NOMUTEX,
                             nullptr);
  if (code == SQLITE_OK) code = create_version_one(canonical);
  if (code == SQLITE_OK) code = migrate_to_version_three(canonical, 0);
  if (code == SQLITE_OK) code = create_risk_schema(canonical);
  std::vector<SchemaDefinition> expected;
  std::vector<SchemaDefinition> actual;
  if (code == SQLITE_OK) code = read_schema_definitions(canonical, &expected);
  if (code == SQLITE_OK) code = read_schema_definitions(database, &actual);
  const int close_code =
      canonical == nullptr ? SQLITE_OK : sqlite3_close_v2(canonical);
  if (code == SQLITE_OK) code = close_code;
  if (code != SQLITE_OK) return code;
  return actual == expected ? SQLITE_OK : SQLITE_SCHEMA;
}

}  // namespace

int configure_sqlite_connection(sqlite3* database) noexcept {
  if (execute(database, "PRAGMA foreign_keys=ON;") != SQLITE_OK) return sqlite3_errcode(database);
  if (execute(database, "PRAGMA journal_mode=WAL;") != SQLITE_OK) return sqlite3_errcode(database);
  if (execute(database, "PRAGMA synchronous=FULL;") != SQLITE_OK) return sqlite3_errcode(database);
  if (sqlite3_busy_timeout(database, 250) != SQLITE_OK) return sqlite3_errcode(database);
  if (execute(database, "PRAGMA wal_autocheckpoint=1000;") != SQLITE_OK) return sqlite3_errcode(database);

  const auto verify_integer = [database](const char* pragma,
                                         int expected) noexcept {
    sqlite3_stmt* statement = nullptr;
    int code = sqlite3_prepare_v2(database, pragma, -1, &statement, nullptr);
    if (code == SQLITE_OK) code = sqlite3_step(statement);
    const bool valid =
        code == SQLITE_ROW && sqlite3_column_int(statement, 0) == expected;
    const int finalize_code = sqlite3_finalize(statement);
    if (!valid) return code == SQLITE_ROW ? SQLITE_MISUSE : code;
    return finalize_code;
  };
  const auto verify_text = [database](const char* pragma,
                                      std::string_view expected) noexcept {
    sqlite3_stmt* statement = nullptr;
    int code = sqlite3_prepare_v2(database, pragma, -1, &statement, nullptr);
    if (code == SQLITE_OK) code = sqlite3_step(statement);
    const auto* value =
        code == SQLITE_ROW ? sqlite3_column_text(statement, 0) : nullptr;
    const bool valid =
        value != nullptr &&
        std::string_view{reinterpret_cast<const char*>(value)} == expected;
    const int finalize_code = sqlite3_finalize(statement);
    if (!valid) return code == SQLITE_ROW ? SQLITE_MISUSE : code;
    return finalize_code;
  };
  if (verify_integer("PRAGMA foreign_keys;", 1) != SQLITE_OK)
    return SQLITE_MISUSE;
  if (verify_text("PRAGMA journal_mode;", "wal") != SQLITE_OK)
    return SQLITE_MISUSE;
  if (verify_integer("PRAGMA synchronous;", 2) != SQLITE_OK)
    return SQLITE_MISUSE;
  if (verify_integer("PRAGMA busy_timeout;", 250) != SQLITE_OK)
    return SQLITE_MISUSE;
  return verify_integer("PRAGMA wal_autocheckpoint;", 1000);
}

int migrate_sqlite_schema(sqlite3* database, std::string_view network,
                          std::string_view signer_fingerprint,
                          std::int64_t now_ms, std::uint64_t installed_epoch,
                          bool inject_before_commit_failure,
                          bool* account_mismatch) noexcept {
  *account_mismatch = false;
  int code = execute(database, "BEGIN EXCLUSIVE;");
  if (code != SQLITE_OK) return code;
  const auto rollback = [&]() noexcept { (void)execute(database, "ROLLBACK;"); };

  sqlite3_stmt* statement = nullptr;
  code = sqlite3_prepare_v2(database,
      "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='schema_meta';",
      -1, &statement, nullptr);
  if (code != SQLITE_OK) { rollback(); return code; }
  code = sqlite3_step(statement);
  const bool has_meta = code == SQLITE_ROW;
  if (code != SQLITE_ROW && code != SQLITE_DONE) {
    sqlite3_finalize(statement); rollback(); return code;
  }
  code = sqlite3_finalize(statement);
  if (code != SQLITE_OK) { rollback(); return code; }

  if (!has_meta) {
    code = create_version_one(database);
    if (code != SQLITE_OK) { rollback(); return code; }
    code = sqlite3_prepare_v2(database,
        "INSERT INTO schema_meta(singleton,schema_version,network,"
        "signer_account_fingerprint,fence_epoch,fence_counter,durable_sequence,"
        "quarantined,created_at_ms,migrated_at_ms) VALUES(1,1,?,?,?,0,0,0,?,?);",
        -1, &statement, nullptr);
    if (code == SQLITE_OK) code = sqlite3_bind_text(statement, 1, network.data(),
        static_cast<int>(network.size()), SQLITE_TRANSIENT);
    if (code == SQLITE_OK) code = sqlite3_bind_text(statement, 2,
        signer_fingerprint.data(), static_cast<int>(signer_fingerprint.size()),
        SQLITE_TRANSIENT);
    if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 3,
        static_cast<sqlite3_int64>(installed_epoch));
    if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 4, now_ms);
    if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 5, now_ms);
    if (code == SQLITE_OK && sqlite3_step(statement) != SQLITE_DONE)
      code = sqlite3_errcode(database);
    const int finalize_code = sqlite3_finalize(statement);
    if (code == SQLITE_OK) code = finalize_code;
    if (code != SQLITE_OK) { rollback(); return code; }
  } else {
    code = sqlite3_prepare_v2(database,
        "SELECT schema_version,network,signer_account_fingerprint FROM schema_meta "
        "WHERE singleton=1;", -1, &statement, nullptr);
    if (code == SQLITE_OK) code = sqlite3_step(statement);
    if (code != SQLITE_ROW) {
      sqlite3_finalize(statement); rollback(); return code == SQLITE_DONE ? SQLITE_CORRUPT : code;
    }
    const auto version = sqlite3_column_int64(statement, 0);
    const auto* stored_network = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
    const auto* stored_fingerprint = reinterpret_cast<const char*>(sqlite3_column_text(statement, 2));
    const bool binding_valid = stored_network != nullptr && stored_fingerprint != nullptr &&
      network == stored_network && signer_fingerprint == stored_fingerprint;
    code = sqlite3_finalize(statement);
    if (code != SQLITE_OK) { rollback(); return code; }
    if (!binding_valid) { *account_mismatch = true; rollback(); return SQLITE_AUTH; }
    if (version < 1 || version > kLatestSchemaVersion) { rollback(); return SQLITE_SCHEMA; }
  }

  sqlite3_int64 version = 0;
  code = sqlite3_prepare_v2(database,
      "SELECT schema_version FROM schema_meta WHERE singleton=1;", -1,
      &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_step(statement);
  if (code == SQLITE_ROW) version = sqlite3_column_int64(statement, 0);
  else if (code == SQLITE_DONE) code = SQLITE_CORRUPT;
  const int version_finalize = sqlite3_finalize(statement);
  if (code == SQLITE_ROW) code = version_finalize;
  if (code != SQLITE_OK) { rollback(); return code; }
  if (version == 1) {
    code = migrate_to_version_two(database, now_ms);
    if (code != SQLITE_OK) { rollback(); return code; }
  }
  if (version <= 2) {
    code = migrate_to_version_three(database, now_ms);
    if (code != SQLITE_OK) { rollback(); return code; }
  }
  // Additive risk-authority state. It remains part of the account-bound
  // database and is created inside the same exclusive migration transaction.
  code = create_risk_schema(database);
  if (code != SQLITE_OK) { rollback(); return code; }

  code = sqlite3_prepare_v2(database,
      "UPDATE schema_meta SET fence_epoch=?,fence_counter=0,migrated_at_ms=? "
      "WHERE singleton=1 AND quarantined=0;", -1, &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 1,
      static_cast<sqlite3_int64>(installed_epoch));
  if (code == SQLITE_OK) code = sqlite3_bind_int64(statement, 2, now_ms);
  if (code == SQLITE_OK && sqlite3_step(statement) != SQLITE_DONE)
    code = sqlite3_errcode(database);
  const int update_finalize = sqlite3_finalize(statement);
  if (code == SQLITE_OK) code = update_finalize;
  if (code == SQLITE_OK && sqlite3_changes(database) != 1) code = SQLITE_ABORT;
  if (code != SQLITE_OK) { rollback(); return code; }
  if (inject_before_commit_failure) {
    rollback();
    return SQLITE_IOERR;
  }

  code = execute(database, "COMMIT;");
  if (code != SQLITE_OK) { rollback(); return code; }
  return SQLITE_OK;
}

int validate_sqlite_schema(sqlite3* database, std::string_view network,
                           std::string_view signer_fingerprint,
                           std::uint64_t installed_epoch,
                           bool* account_mismatch) noexcept {
  *account_mismatch = false;
  sqlite3_stmt* statement = nullptr;
  int code = sqlite3_prepare_v2(database,
      "SELECT schema_version,network,signer_account_fingerprint,fence_epoch,"
      "quarantined FROM schema_meta WHERE singleton=1;", -1, &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_step(statement);
  if (code != SQLITE_ROW) {
    sqlite3_finalize(statement);
    return code == SQLITE_DONE ? SQLITE_CORRUPT : code;
  }
  const auto version = sqlite3_column_int64(statement, 0);
  const auto* stored_network = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
  const auto* stored_fingerprint = reinterpret_cast<const char*>(sqlite3_column_text(statement, 2));
  const auto epoch = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 3));
  const bool quarantined = sqlite3_column_int(statement, 4) != 0;
  const bool binding_valid = stored_network != nullptr && stored_fingerprint != nullptr &&
      network == stored_network && signer_fingerprint == stored_fingerprint;
  const int finalize_code = sqlite3_finalize(statement);
  if (finalize_code != SQLITE_OK) return finalize_code;
  if (!binding_valid) { *account_mismatch = true; return SQLITE_AUTH; }
  if (version != kLatestSchemaVersion || epoch != installed_epoch || quarantined)
    return SQLITE_SCHEMA;
  code = validate_canonical_schema(database);
  if (code != SQLITE_OK) return code;

  code = sqlite3_prepare_v2(database, "PRAGMA integrity_check(1);", -1,
                            &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_step(statement);
  const auto* integrity = code == SQLITE_ROW
      ? reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)) : nullptr;
  const bool valid = integrity != nullptr && std::string_view{integrity} == "ok";
  const int integrity_finalize = sqlite3_finalize(statement);
  if (!valid) return code == SQLITE_ROW ? SQLITE_CORRUPT : code;
  if (integrity_finalize != SQLITE_OK) return integrity_finalize;

  code = sqlite3_prepare_v2(database, "PRAGMA foreign_key_check;", -1,
                            &statement, nullptr);
  if (code == SQLITE_OK) code = sqlite3_step(statement);
  const bool foreign_keys_valid = code == SQLITE_DONE;
  const int foreign_key_finalize = sqlite3_finalize(statement);
  if (!foreign_keys_valid) return code == SQLITE_ROW ? SQLITE_CORRUPT : code;
  return foreign_key_finalize;
}

}  // namespace hyperliquid::persistence
