#include "client_outcome_serializer.hpp"
#include "sqlite_order_store.hpp"

#include <sqlite3.h>

#include <openssl/sha.h>

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace hyperliquid::persistence {


int configure_sqlite_connection(sqlite3* database) noexcept;
int migrate_sqlite_schema(sqlite3* database, std::string_view network,
                          std::string_view signer_fingerprint,
                          std::int64_t now_ms, std::uint64_t installed_epoch,
                          bool inject_before_commit_failure,
                          bool* account_mismatch) noexcept;
int validate_sqlite_schema(sqlite3* database, std::string_view network,
                           std::string_view signer_fingerprint,
                           std::uint64_t installed_epoch,
                           bool* account_mismatch) noexcept;

namespace {

constexpr std::size_t kRecoveryPageMaximum = 256;
constexpr std::size_t kCanonicalResponseMaximum = 4096;
constexpr std::string_view kLedgerMagic = "HL-EPOCH-LEDGER-1";

struct ArmedFailpoint {
  SqliteStoreFailpoint point{SqliteStoreFailpoint::none};
  StoreErrorCode error{StoreErrorCode::io};
};
std::mutex g_failpoint_mutex;
ArmedFailpoint g_failpoint;

std::optional<StoreErrorCode> consume_failpoint(SqliteStoreFailpoint point) {
  std::lock_guard lock{g_failpoint_mutex};
  if (g_failpoint.point != point) return std::nullopt;
  const auto error = g_failpoint.error;
  g_failpoint.point = SqliteStoreFailpoint::none;
  return error;
}

StoreError store_error(StoreErrorCode code, TransactionBoundary boundary) {
  return StoreError{code, boundary};
}

StoreErrorCode map_sqlite_error(int code) noexcept {
  switch (code & 0xff) {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
      return StoreErrorCode::busy;
    case SQLITE_FULL:
      return StoreErrorCode::full;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB:
    case SQLITE_SCHEMA:
      return StoreErrorCode::corrupt;
    case SQLITE_READONLY:
    case SQLITE_CANTOPEN:
    case SQLITE_IOERR:
      return StoreErrorCode::io;
    case SQLITE_AUTH:
      return StoreErrorCode::account_mismatch;
    default:
      return StoreErrorCode::unavailable;
  }
}
risk::RiskStateTransactionError risk_transaction_store_error(
    StoreErrorCode code, TransactionBoundary boundary) noexcept {
  return {risk::ReservationError::unavailable, StoreError{code, boundary}};
}

risk::RiskStateTransactionError risk_transaction_sql_error(
    int code, TransactionBoundary boundary) noexcept {
  return risk_transaction_store_error(map_sqlite_error(code), boundary);
}


std::string digest_hex(const Sha256Digest& digest) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.resize(sha256_digest_size * 2U);
  std::size_t offset = 0;
  for (const auto value : digest.bytes()) {
    const auto byte = std::to_integer<unsigned char>(value);
    result[offset++] = hex[byte >> 4U];
    result[offset++] = hex[byte & 0x0fU];
  }
  return result;
}

Sha256Digest digest_from_blob(const void* data, int size) {
  if (data == nullptr || size != static_cast<int>(sha256_digest_size))
    throw std::runtime_error("invalid digest");
  Sha256Digest::Bytes bytes{};
  std::memcpy(bytes.data(), data, bytes.size());
  return Sha256Digest{bytes};
}

bool same_account(const AccountBinding& lhs, const AccountBinding& rhs) noexcept {
  return lhs == rhs;
}

std::int64_t default_wall_clock() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool write_all(int descriptor, std::string_view value) noexcept {
  std::size_t written = 0;
  while (written < value.size()) {
    const ssize_t count = ::write(descriptor, value.data() + written,
                                  value.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    written += static_cast<std::size_t>(count);
  }
  return true;
}

bool secure_regular_file(int descriptor) noexcept {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0) return false;
  return S_ISREG(status.st_mode) && status.st_uid == ::geteuid() &&
         (status.st_mode & 0077) == 0;
}

bool secure_directory(const std::filesystem::path& path) noexcept {
  struct stat status {};
  if (::lstat(path.c_str(), &status) != 0) return false;
  return S_ISDIR(status.st_mode) && status.st_uid == ::geteuid() &&
         (status.st_mode & 0077) == 0;
}

bool ensure_secure_parent(const std::filesystem::path& file) {
  const auto parent = file.parent_path();
  if (parent.empty()) return false;
  std::error_code error;
  if (!std::filesystem::exists(parent, error)) {
    if (error || !std::filesystem::create_directories(parent, error) || error)
      return false;
    if (::chmod(parent.c_str(), 0700) != 0) return false;
  }
  return secure_directory(parent);
}

std::string ledger_checksum(std::string_view payload) {
  std::array<unsigned char, SHA256_DIGEST_LENGTH> hash{};
  SHA256(reinterpret_cast<const unsigned char*>(payload.data()), payload.size(),
         hash.data());
  static constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.resize(hash.size() * 2U);
  for (std::size_t index = 0; index < hash.size(); ++index) {
    result[index * 2U] = hex[hash[index] >> 4U];
    result[index * 2U + 1U] = hex[hash[index] & 0x0fU];
  }
  return result;
}

std::string ledger_payload(const AccountBinding& account, std::uint64_t epoch) {
  std::string payload;
  payload.reserve(256);
  payload.append(kLedgerMagic);
  payload.push_back('\n');
  payload.append(account.network.value());
  payload.push_back('\n');
  payload.append(digest_hex(account.signer_account_fingerprint));
  payload.push_back('\n');
  char number[32]{};
  const auto converted = std::to_chars(number, number + sizeof(number), epoch);
  payload.append(number, converted.ptr);
  payload.push_back('\n');
  return payload;
}

struct LedgerValue {
  AccountBinding account;
  std::uint64_t epoch;
};

std::expected<LedgerValue, StoreErrorCode> read_ledger(
    const std::filesystem::path& path) {
  const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) return std::unexpected(StoreErrorCode::io);
  if (!secure_regular_file(descriptor)) {
    ::close(descriptor);
    return std::unexpected(StoreErrorCode::account_mismatch);
  }
  std::string contents;
  contents.resize(1024);
  ssize_t count;
  do {
    count = ::read(descriptor, contents.data(), contents.size());
  } while (count < 0 && errno == EINTR);
  const int close_code = ::close(descriptor);
  if (count <= 0 || close_code != 0 || static_cast<std::size_t>(count) == contents.size())
    return std::unexpected(StoreErrorCode::io);
  contents.resize(static_cast<std::size_t>(count));

  const auto checksum_separator = contents.rfind("checksum=");
  if (checksum_separator == std::string::npos) return std::unexpected(StoreErrorCode::corrupt);
  const auto payload = std::string_view{contents}.substr(0, checksum_separator);
  auto checksum = std::string_view{contents}.substr(checksum_separator + 9U);
  if (!checksum.empty() && checksum.back() == '\n') checksum.remove_suffix(1U);
  if (checksum != ledger_checksum(payload)) return std::unexpected(StoreErrorCode::corrupt);

  std::array<std::string_view, 4> fields{};
  std::size_t begin = 0;
  for (auto& field : fields) {
    const auto end = payload.find('\n', begin);
    if (end == std::string_view::npos) return std::unexpected(StoreErrorCode::corrupt);
    field = payload.substr(begin, end - begin);
    begin = end + 1U;
  }
  if (begin != payload.size() || fields[0] != kLedgerMagic)
    return std::unexpected(StoreErrorCode::corrupt);
  auto network = NetworkId::parse(fields[1]);
  if (!network) return std::unexpected(StoreErrorCode::corrupt);
  if (fields[2].size() != 64U) return std::unexpected(StoreErrorCode::corrupt);
  Sha256Digest::Bytes fingerprint{};
  const auto hex_nibble = [](char character) -> int {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    return -1;
  };
  for (std::size_t index = 0; index < fingerprint.size(); ++index) {
    const int high = hex_nibble(fields[2][index * 2U]);
    const int low = hex_nibble(fields[2][index * 2U + 1U]);
    if (high < 0 || low < 0) return std::unexpected(StoreErrorCode::corrupt);
    fingerprint[index] = static_cast<std::byte>((high << 4) | low);
  }
  std::uint64_t epoch{};
  const auto parsed = std::from_chars(fields[3].data(),
                                      fields[3].data() + fields[3].size(), epoch);
  if (parsed.ec != std::errc{} || parsed.ptr != fields[3].data() + fields[3].size() || epoch == 0)
    return std::unexpected(StoreErrorCode::corrupt);
  return LedgerValue{AccountBinding{std::move(*network), Sha256Digest{fingerprint}}, epoch};
}

StoreResult<void> persist_ledger(const std::filesystem::path& path,
                                 const AccountBinding& account,
                                 std::uint64_t epoch) {
  const std::string payload = ledger_payload(account, epoch);
  const std::string contents = payload + "checksum=" + ledger_checksum(payload) + "\n";
  const auto temporary = path.string() + ".tmp." + std::to_string(::getpid());
  const int descriptor = ::open(temporary.c_str(),
      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (descriptor < 0) return std::unexpected(store_error(StoreErrorCode::io,
                                                        TransactionBoundary::epoch_install));
  bool ok = secure_regular_file(descriptor) && write_all(descriptor, contents) &&
            ::fsync(descriptor) == 0 && ::close(descriptor) == 0;
  if (!ok) {
    (void)::close(descriptor);
    (void)::unlink(temporary.c_str());
    return std::unexpected(store_error(StoreErrorCode::io,
                                       TransactionBoundary::epoch_install));
  }
  if (::rename(temporary.c_str(), path.c_str()) != 0) {
    (void)::unlink(temporary.c_str());
    return std::unexpected(store_error(StoreErrorCode::io,
                                       TransactionBoundary::epoch_install));
  }
  const int directory = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0 || ::fsync(directory) != 0 || ::close(directory) != 0)
    return std::unexpected(store_error(StoreErrorCode::io,
                                       TransactionBoundary::epoch_install));
  return {};
}

class Statement {
 public:
  Statement(sqlite3* database, const char* sql) : database_(database) {
    code_ = sqlite3_prepare_v2(database, sql, -1, &value_, nullptr);
  }
  ~Statement() { if (value_ != nullptr) sqlite3_finalize(value_); }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;
  int code() const noexcept { return code_; }
  sqlite3_stmt* get() const noexcept { return value_; }
  int step() noexcept { return sqlite3_step(value_); }
  int bind_text(int index, std::string_view value) noexcept {
    return sqlite3_bind_text(value_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  }
  int bind_blob(int index, std::span<const std::byte> value) noexcept {
    return sqlite3_bind_blob(value_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  }
  int bind_i64(int index, std::int64_t value) noexcept { return sqlite3_bind_int64(value_, index, value); }
  int bind_u64(int index, std::uint64_t value) noexcept {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max())) return SQLITE_RANGE;
    return bind_i64(index, static_cast<std::int64_t>(value));
  }
  int bind_int(int index, int value) noexcept { return sqlite3_bind_int(value_, index, value); }
  int bind_null(int index) noexcept { return sqlite3_bind_null(value_, index); }
 private:
  sqlite3* database_;
  sqlite3_stmt* value_{};
  int code_{};
};

class Transaction {
 public:
  explicit Transaction(sqlite3* database) : database_(database) {
    nested_ = sqlite3_get_autocommit(database_) == 0;
    code_ = sqlite3_exec(
        database_,
        nested_ ? "SAVEPOINT audit_state_mutation;" : "BEGIN IMMEDIATE;",
        nullptr, nullptr, nullptr);
    active_ = code_ == SQLITE_OK;
  }
  ~Transaction() {
    if (!active_) return;
    if (nested_) {
      (void)sqlite3_exec(database_,
                         "ROLLBACK TO audit_state_mutation;"
                         "RELEASE audit_state_mutation;",
                         nullptr, nullptr, nullptr);
    } else {
      (void)sqlite3_exec(database_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }
  int code() const noexcept { return code_; }
  int commit() noexcept {
    if (!active_) return SQLITE_MISUSE;
    const int result = sqlite3_exec(
        database_,
        nested_ ? "RELEASE audit_state_mutation;" : "COMMIT;",
        nullptr, nullptr, nullptr);
    if (result == SQLITE_OK) active_ = false;
    return result;
  }

 private:
  sqlite3* database_;
  int code_{};
  bool nested_{false};
  bool active_{false};
};

std::string_view request_status_name(DurableRequestStatus status) noexcept {
  switch (status) {
    case DurableRequestStatus::reserved: return "reserved";
    case DurableRequestStatus::risk_approved: return "risk_approved";
    case DurableRequestStatus::retryable_pre_submit: return "retryable_pre_submit";
    case DurableRequestStatus::submit_armed: return "submit_armed";
    case DurableRequestStatus::uncertain: return "uncertain";
    case DurableRequestStatus::accepted: return "accepted";
    case DurableRequestStatus::upstream_rejected: return "upstream_rejected";
    case DurableRequestStatus::risk_rejected: return "risk_rejected";
    case DurableRequestStatus::invalid_rejected: return "invalid_rejected";
  }
  return "invalid_rejected";
}

std::optional<DurableRequestStatus> parse_request_status(std::string_view value) noexcept {
  for (const auto status : {DurableRequestStatus::reserved, DurableRequestStatus::risk_approved,
       DurableRequestStatus::retryable_pre_submit, DurableRequestStatus::submit_armed,
       DurableRequestStatus::uncertain, DurableRequestStatus::accepted,
       DurableRequestStatus::upstream_rejected, DurableRequestStatus::risk_rejected,
       DurableRequestStatus::invalid_rejected}) {
    if (request_status_name(status) == value) return status;
  }
  return std::nullopt;
}

std::string_view order_status_name(DurableClientOrderStatus status) noexcept {
  switch (status) {
    case DurableClientOrderStatus::reserved: return "reserved";
    case DurableClientOrderStatus::risk_approved: return "risk_approved";
    case DurableClientOrderStatus::submit_armed: return "submit_armed";
    case DurableClientOrderStatus::uncertain: return "uncertain";
    case DurableClientOrderStatus::open: return "open";
    case DurableClientOrderStatus::rejected: return "rejected";
    case DurableClientOrderStatus::canceled: return "canceled";
    case DurableClientOrderStatus::filled: return "filled";
  }
  return "rejected";
}

std::optional<DurableClientOrderStatus> parse_order_status(std::string_view value) noexcept {
  for (const auto status : {DurableClientOrderStatus::reserved, DurableClientOrderStatus::risk_approved,
       DurableClientOrderStatus::submit_armed, DurableClientOrderStatus::uncertain,
       DurableClientOrderStatus::open, DurableClientOrderStatus::rejected,
       DurableClientOrderStatus::canceled, DurableClientOrderStatus::filled}) {
    if (order_status_name(status) == value) return status;
  }
  return std::nullopt;
}

std::string_view risk_disposition_name(RiskDisposition value) noexcept {
  switch (value) {
    case RiskDisposition::reserved: return "reserved";
    case RiskDisposition::submission_unknown: return "submission_unknown";
    case RiskDisposition::open: return "open";
    case RiskDisposition::released: return "released";
  }
  return "released";
}

std::optional<RiskDisposition> parse_risk_disposition(std::string_view value) noexcept {
  for (const auto disposition : {RiskDisposition::reserved, RiskDisposition::submission_unknown,
                                 RiskDisposition::open, RiskDisposition::released})
    if (risk_disposition_name(disposition) == value) return disposition;
  return std::nullopt;
}

std::optional<CanonicalOrderOutcome> parse_outcome_kind(std::string_view value) noexcept {
  for (const auto outcome : {CanonicalOrderOutcome::accepted, CanonicalOrderOutcome::open,
       CanonicalOrderOutcome::partially_filled, CanonicalOrderOutcome::filled,
       CanonicalOrderOutcome::canceled, CanonicalOrderOutcome::rejected,
       CanonicalOrderOutcome::indeterminate})
    if (to_string(outcome) == value) return outcome;
  return std::nullopt;
}

bool terminal(DurableRequestStatus status) noexcept {
  return status == DurableRequestStatus::accepted ||
         status == DurableRequestStatus::upstream_rejected ||
         status == DurableRequestStatus::risk_rejected ||
         status == DurableRequestStatus::invalid_rejected;
}

std::string_view text_column(sqlite3_stmt* statement, int index) {
  const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(statement, index));
  if (value == nullptr) throw std::runtime_error("null text");
  return {value, static_cast<std::size_t>(sqlite3_column_bytes(statement, index))};
}

template <typename Identifier>
Identifier parse_identifier(std::string_view value) {
  auto parsed = Identifier::parse(value);
  if (!parsed) throw std::runtime_error("invalid identifier");
  return std::move(*parsed);
}

central::PrincipalId parse_principal(std::string_view value) {
  auto parsed = central::PrincipalId::parse(value);
  if (!parsed) throw std::runtime_error("invalid principal");
  return std::move(*parsed);
}

std::optional<DecimalQuantity> quantity_column(sqlite3_stmt* statement, int index) {
  if (sqlite3_column_type(statement, index) == SQLITE_NULL) return std::nullopt;
  auto parsed = parse_decimal_quantity(text_column(statement, index));
  if (!parsed) throw std::runtime_error("invalid quantity");
  return std::move(*parsed);
}

constexpr const char* kRequestSelect =
  "SELECT principal_id,request_id,client_order_principal_id,client_order_id,"
  "operation,fence_epoch,fence_counter,request_fingerprint,status,"
  "risk_reservation_id,risk_policy_epoch,risk_snapshot_version,risk_disposition,"
  "action_hash,nonce,attempt_no,submit_armed_at_ms,outcome_kind,outcome_source,"
  "outcome_category,outcome_reason,exact_quantity,exact_filled_quantity,"
  "exact_remaining_quantity,exchange_sequence,submission_phase,outcome_retryable,"
  "reconciliation_required,simulated,transport_id,durable_sequence,"
  "exchange_order_id,response_json,next_reconcile_at_ms,reconcile_attempts "
  "FROM requests WHERE principal_id=? AND request_id=?;";

RequestRecord decode_request(sqlite3_stmt* statement) {
  const auto principal = parse_principal(text_column(statement, 0));
  const auto request_id = parse_identifier<RequestId>(text_column(statement, 1));
  const auto order_principal = parse_principal(text_column(statement, 2));
  const auto order_id = parse_identifier<ClientOrderId>(text_column(statement, 3));
  const auto operation_text = text_column(statement, 4);
  const Operation operation = operation_text == "place_order" ? Operation::place_order :
                              operation_text == "cancel_order" ? Operation::cancel_order :
                              throw std::runtime_error("invalid operation");
  const auto status = parse_request_status(text_column(statement, 8));
  if (!status) throw std::runtime_error("invalid status");
  RequestRecord result{
      RequestKey{principal, request_id}, ClientOrderKey{order_principal, order_id}, operation,
      digest_from_blob(sqlite3_column_blob(statement, 7), sqlite3_column_bytes(statement, 7)),
      *status,
      central::FenceToken{static_cast<std::uint64_t>(sqlite3_column_int64(statement, 5)),
                          static_cast<std::uint64_t>(sqlite3_column_int64(statement, 6))},
      std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
  if (sqlite3_column_type(statement, 9) != SQLITE_NULL) {
    auto reservation = parse_identifier<RiskReservationId>(text_column(statement, 9));
    const auto disposition = parse_risk_disposition(text_column(statement, 12));
    if (!disposition || sqlite3_column_type(statement, 10) == SQLITE_NULL ||
        sqlite3_column_type(statement, 11) == SQLITE_NULL)
      throw std::runtime_error("invalid risk record");
    result.risk = RiskReservationRecord{std::move(reservation),
        static_cast<std::uint64_t>(sqlite3_column_int64(statement, 10)),
        static_cast<std::uint64_t>(sqlite3_column_int64(statement, 11)), *disposition};
  }
  if (sqlite3_column_type(statement, 13) != SQLITE_NULL)
    result.action_hash = digest_from_blob(sqlite3_column_blob(statement, 13), sqlite3_column_bytes(statement, 13));
  if (sqlite3_column_type(statement, 14) != SQLITE_NULL)
    result.nonce = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 14));
  if (sqlite3_column_type(statement, 15) != SQLITE_NULL)
    result.attempt_no = static_cast<std::uint32_t>(sqlite3_column_int(statement, 15));
  if (sqlite3_column_type(statement, 16) != SQLITE_NULL)
    result.submit_armed_at_ms = sqlite3_column_int64(statement, 16);
  if (sqlite3_column_type(statement, 17) != SQLITE_NULL) {
    const auto kind = parse_outcome_kind(text_column(statement, 17));
    if (!kind || sqlite3_column_type(statement, 18) == SQLITE_NULL ||
        sqlite3_column_type(statement, 19) == SQLITE_NULL ||
        sqlite3_column_type(statement, 20) == SQLITE_NULL ||
        sqlite3_column_type(statement, 25) == SQLITE_NULL ||
        sqlite3_column_type(statement, 26) == SQLITE_NULL ||
        sqlite3_column_type(statement, 27) == SQLITE_NULL ||
        sqlite3_column_type(statement, 28) == SQLITE_NULL ||
        sqlite3_column_type(statement, 29) == SQLITE_NULL ||
        sqlite3_column_type(statement, 30) == SQLITE_NULL)
      throw std::runtime_error("incomplete outcome");
    const auto source = sqlite3_column_int(statement, 18);
    const auto category = sqlite3_column_int(statement, 19);
    const auto reason = sqlite3_column_int(statement, 20);
    const auto phase = sqlite3_column_int(statement, 25);
    if (source < 0 || source > static_cast<int>(OutcomeSource::reconciliation) ||
        category < 0 || category > static_cast<int>(OutcomeFailureCategory::internal) ||
        reason < 0 || reason > static_cast<int>(OutcomeReason::internal_error) ||
        phase < 0 || phase > static_cast<int>(SubmissionPhase::awaiting_reply))
      throw std::runtime_error("invalid outcome enum");
    std::optional<std::uint64_t> exchange_sequence;
    if (sqlite3_column_type(statement, 24) != SQLITE_NULL)
      exchange_sequence = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 24));
    std::optional<std::string> exchange_id;
    if (sqlite3_column_type(statement, 31) != SQLITE_NULL)
      exchange_id = std::string{text_column(statement, 31)};
    NormalizedOrderOutcome normalized{
      *kind, static_cast<OutcomeSource>(source), static_cast<OutcomeFailureCategory>(category),
      static_cast<OutcomeReason>(reason),
      OutcomeCorrelation{principal, std::string{request_id.value()}, std::string{order_id.value()},
                         std::move(exchange_id),
                         static_cast<std::uint64_t>(sqlite3_column_int64(statement, 29))},
      OutcomeQuantities{quantity_column(statement, 21), quantity_column(statement, 22),
                        quantity_column(statement, 23)}, exchange_sequence,
      static_cast<SubmissionPhase>(phase), sqlite3_column_int(statement, 26) != 0,
      sqlite3_column_int(statement, 27) != 0, sqlite3_column_int(statement, 28) != 0};
    std::string response;
    if (sqlite3_column_type(statement, 32) != SQLITE_NULL)
      response = std::string{text_column(statement, 32)};
    PersistedOrderOutcome persisted{std::move(normalized),
        static_cast<std::uint64_t>(sqlite3_column_int64(statement, 30)), std::move(response)};
    if (persisted.response_json.empty()) persisted.response_json = serialize_client_outcome(persisted);
    if (persisted.response_json.size() > kCanonicalResponseMaximum)
      throw std::runtime_error("oversized response");
    result.outcome = std::move(persisted);
  }
  return result;
}

std::optional<RequestRecord> load_request(sqlite3* database, const RequestKey& key, int* code) {
  Statement statement{database, kRequestSelect};
  *code = statement.code();
  if (*code != SQLITE_OK) return std::nullopt;
  if ((*code = statement.bind_text(1, key.principal_id.value())) != SQLITE_OK ||
      (*code = statement.bind_text(2, key.request_id.value())) != SQLITE_OK)
    return std::nullopt;
  *code = statement.step();
  if (*code == SQLITE_DONE) { *code = SQLITE_OK; return std::nullopt; }
  if (*code != SQLITE_ROW) return std::nullopt;
  try {
    auto result = decode_request(statement.get());
    *code = SQLITE_OK;
    return result;
  } catch (...) {
    *code = SQLITE_CORRUPT;
    return std::nullopt;
  }
}

constexpr const char* kOrderSelect =
  "SELECT principal_id,client_order_id,first_request_principal_id,first_request_id,"
  "last_request_principal_id,last_request_id,request_fingerprint,status,exchange_order_id "
  "FROM client_orders WHERE client_order_id=?;";

std::optional<ClientOrderRecord> load_order(sqlite3* database, std::string_view client_order_id,
                                            int* code) {
  Statement statement{database, kOrderSelect};
  *code = statement.code();
  if (*code != SQLITE_OK || (*code = statement.bind_text(1, client_order_id)) != SQLITE_OK)
    return std::nullopt;
  *code = statement.step();
  if (*code == SQLITE_DONE) { *code = SQLITE_OK; return std::nullopt; }
  if (*code != SQLITE_ROW) return std::nullopt;
  try {
    const auto status = parse_order_status(text_column(statement.get(), 7));
    if (!status) throw std::runtime_error("invalid order status");
    ClientOrderRecord result{
      ClientOrderKey{parse_principal(text_column(statement.get(), 0)),
                     parse_identifier<ClientOrderId>(text_column(statement.get(), 1))},
      RequestKey{parse_principal(text_column(statement.get(), 2)),
                 parse_identifier<RequestId>(text_column(statement.get(), 3))},
      RequestKey{parse_principal(text_column(statement.get(), 4)),
                 parse_identifier<RequestId>(text_column(statement.get(), 5))},
      digest_from_blob(sqlite3_column_blob(statement.get(), 6),
                       sqlite3_column_bytes(statement.get(), 6)),
      *status, std::nullopt};
    if (sqlite3_column_type(statement.get(), 8) != SQLITE_NULL)
      result.exchange_order_id = parse_identifier<ExchangeOrderId>(text_column(statement.get(), 8));
    *code = SQLITE_OK;
    return result;
  } catch (...) {
    *code = SQLITE_CORRUPT;
    return std::nullopt;
  }
}

bool bind_outcome(Statement& statement, int first,
                  const PersistedOrderOutcome& outcome) {
  const auto& normalized = outcome.normalized;
  int code = statement.bind_text(first, to_string(normalized.outcome));
  code = code == SQLITE_OK ? statement.bind_int(first + 1, static_cast<int>(normalized.source)) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 2, static_cast<int>(normalized.failure_category)) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 3, static_cast<int>(normalized.reason)) : code;
  const auto bind_quantity = [&](int index, const std::optional<DecimalQuantity>& quantity) {
    return quantity ? statement.bind_text(index, quantity->value) : statement.bind_null(index);
  };
  code = code == SQLITE_OK ? bind_quantity(first + 4, normalized.quantities.quantity) : code;
  code = code == SQLITE_OK ? bind_quantity(first + 5, normalized.quantities.filled) : code;
  code = code == SQLITE_OK ? bind_quantity(first + 6, normalized.quantities.remaining) : code;
  code = code == SQLITE_OK ? (normalized.exchange_sequence
      ? statement.bind_u64(first + 7, *normalized.exchange_sequence)
      : statement.bind_null(first + 7)) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 8, static_cast<int>(normalized.submission_phase)) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 9, normalized.retryable ? 1 : 0) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 10, normalized.reconciliation_required ? 1 : 0) : code;
  code = code == SQLITE_OK ? statement.bind_int(first + 11, normalized.simulated ? 1 : 0) : code;
  code = code == SQLITE_OK ? statement.bind_u64(first + 12, normalized.correlation.transport_id) : code;
  code = code == SQLITE_OK ? statement.bind_u64(first + 13, outcome.durable_sequence) : code;
  code = code == SQLITE_OK ? (normalized.correlation.exchange_order_id
      ? statement.bind_text(first + 14, *normalized.correlation.exchange_order_id)
      : statement.bind_null(first + 14)) : code;
  code = code == SQLITE_OK ? statement.bind_text(first + 15, outcome.response_json) : code;
  return code == SQLITE_OK;
}

DurableRequestStatus outcome_request_status(const NormalizedOrderOutcome& outcome) noexcept {
  if (outcome.outcome == CanonicalOrderOutcome::indeterminate) return DurableRequestStatus::uncertain;
  if (outcome.outcome == CanonicalOrderOutcome::rejected) return DurableRequestStatus::upstream_rejected;
  return DurableRequestStatus::accepted;
}

DurableClientOrderStatus outcome_order_status(const NormalizedOrderOutcome& outcome) noexcept {
  switch (outcome.outcome) {
    case CanonicalOrderOutcome::accepted:
    case CanonicalOrderOutcome::open:
    case CanonicalOrderOutcome::partially_filled: return DurableClientOrderStatus::open;
    case CanonicalOrderOutcome::filled: return DurableClientOrderStatus::filled;
    case CanonicalOrderOutcome::canceled: return DurableClientOrderStatus::canceled;
    case CanonicalOrderOutcome::rejected: return DurableClientOrderStatus::rejected;
    case CanonicalOrderOutcome::indeterminate: return DurableClientOrderStatus::uncertain;
  }
  return DurableClientOrderStatus::uncertain;
}

RiskDisposition outcome_risk_disposition(const NormalizedOrderOutcome& outcome) noexcept {
  if (outcome.outcome == CanonicalOrderOutcome::indeterminate) return RiskDisposition::submission_unknown;
  if (outcome.outcome == CanonicalOrderOutcome::accepted ||
      outcome.outcome == CanonicalOrderOutcome::open ||
      outcome.outcome == CanonicalOrderOutcome::partially_filled)
    return RiskDisposition::open;
  return RiskDisposition::released;
}

bool correlation_matches(const NormalizedOrderOutcome& outcome,
                         const RequestRecord& request) noexcept {
  return outcome.correlation.principal_id == request.key.principal_id &&
         outcome.correlation.request_id == request.key.request_id.value() &&
         outcome.correlation.client_order_id == request.client_order.client_order_id.value() &&
         (!outcome.correlation.exchange_order_id ||
          outcome.correlation.exchange_order_id->size() <= durable_identifier_max_size);
}
bool valid_local_pre_submit_rejection(
    const NormalizedOrderOutcome& outcome) noexcept {
  using Category = OutcomeFailureCategory;
  using Reason = OutcomeReason;
  if (outcome.outcome != CanonicalOrderOutcome::rejected ||
      outcome.source != OutcomeSource::local_pre_submit ||
      outcome.reconciliation_required ||
      (outcome.submission_phase != SubmissionPhase::reserved &&
       outcome.submission_phase != SubmissionPhase::queued)) {
    return false;
  }
  switch (outcome.failure_category) {
    case Category::validation:
      return outcome.reason == Reason::invalid_request;
    case Category::identity:
      return outcome.reason == Reason::unauthorized_principal;
    case Category::reservation:
      return outcome.reason == Reason::duplicate_request ||
             outcome.reason == Reason::ownership_conflict;
    case Category::risk:
      return outcome.reason == Reason::risk_rejected;
    case Category::signing:
      return outcome.reason == Reason::signer_unavailable ||
             outcome.reason == Reason::signing_failed;
    case Category::capacity:
      return outcome.reason == Reason::gateway_capacity;
    case Category::shutdown:
      return outcome.reason == Reason::gateway_shutdown;
    case Category::internal:
      return outcome.reason == Reason::internal_error;
    default:
      return false;
  }
}

runtime::LeaseTime lease_time_from_ticks(std::int64_t ticks) {
  return runtime::LeaseTime{
      std::chrono::duration_cast<runtime::LeaseTime::duration>(
          std::chrono::milliseconds{ticks})};
}

std::int64_t lease_ticks(runtime::LeaseTime value) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      value.time_since_epoch()).count();
}


class FenceRollbackGuard {
 public:
  explicit FenceRollbackGuard(central::FenceToken& current) noexcept
      : current_(current), before_(current) {}
  ~FenceRollbackGuard() {
    if (!committed_) current_ = before_;
  }
  void commit() noexcept { committed_ = true; }

 private:
  central::FenceToken& current_;
  central::FenceToken before_;
  bool committed_{false};
};

class SqliteOrderStore final : public DurableOrderStore,
                               public DurableEpochLedger,
                               public runtime::AccountLeaseDurability,
                               public runtime::DurableAuditSink,
                               public risk::RiskStateAuthority,
                               public risk::RiskAuditSink,
                               public std::enable_shared_from_this<SqliteOrderStore> {
 public:
  SqliteOrderStore(SqliteOrderStoreConfig config, sqlite3* database,
                   int lock_descriptor, std::uint64_t installed_epoch)
      : config_(std::move(config)), database_(database),
        lock_descriptor_(lock_descriptor), installed_epoch_(installed_epoch),
        current_fence_{installed_epoch, 0} {}

  ~SqliteOrderStore() override {
    if (database_ != nullptr) sqlite3_close_v2(database_);
    if (lock_descriptor_ >= 0) {
      (void)::flock(lock_descriptor_, LOCK_UN);
      (void)::close(lock_descriptor_);
    }
  }
  class AuditOrderStoreAdapter final : public DurableOrderStore {
   public:
    explicit AuditOrderStoreAdapter(SqliteOrderStore& store) noexcept
        : store_(store) {}

    const AccountBinding& account_binding() const noexcept override {
      return store_.account_binding();
    }

    StoreResult<central::FenceToken> install_epoch(
        const AccountBinding& account, std::uint64_t new_epoch) override {
      return store_.install_epoch_locked(account, new_epoch);
    }

    StoreResult<ReserveResult> reserve(
        const AccountBinding& account,
        const ReserveCommand& command) override {
      return store_.reserve_locked(account, command);
    }

    StoreResult<MutationResult> record_risk_decision(
        const AccountBinding& account, const RequestKey& request,
        const central::FenceToken& expected_fence,
        const RiskDecisionRecord& decision) override {
      return store_.record_risk_decision_locked(account, request,
                                                expected_fence, decision);
    }

    StoreResult<MutationResult> record_pre_submit_failure(
        const AccountBinding& account, const RequestKey& request,
        const central::FenceToken& expected_fence,
        const NormalizedOrderOutcome& rejection) override {
      return store_.record_pre_submit_failure_locked(
          account, request, expected_fence, rejection);
    }

    StoreResult<ArmResult> arm_submission(
        const AccountBinding& account, const RequestKey& request,
        const central::FenceToken& expected_fence, Sha256Digest action_hash,
        std::uint64_t nonce) override {
      return store_.arm_submission_locked(
          account, request, expected_fence, std::move(action_hash), nonce);
    }

    StoreResult<LookupResult> lookup(
        const AccountBinding& account, const RequestKey& request,
        const Sha256Digest& request_fingerprint) const override {
      return store_.lookup_locked(account, request, request_fingerprint);
    }

    StoreResult<RecoveryPage> list_recovery_work(
        const AccountBinding& account, const RecoveryCursor& cursor,
        std::size_t limit) const override {
      return store_.list_recovery_work_locked(account, cursor, limit);
    }

    StoreResult<ClaimResult> claim_reconciliation(
        const AccountBinding& account, const RequestKey& request,
        const central::FenceToken& expected_fence, std::int64_t now_ms,
        std::int64_t claim_until_ms) override {
      return store_.claim_reconciliation_locked(
          account, request, expected_fence, now_ms, claim_until_ms);
    }

    StoreResult<OutcomeCommitResult> record_reconciled_outcome(
        const AccountBinding& account, const RequestKey& request,
        const central::FenceToken& expected_fence,
        const NormalizedOrderOutcome& outcome,
        const ReconciliationEvidence& evidence) override {
      return store_.commit_outcome_locked(
          account, request, expected_fence, outcome, &evidence,
          TransactionBoundary::recovery_commit,
          SqliteStoreFailpoint::recovery_commit_before_commit);
    }

    void commit(const AccountBinding& account,
                const central::FenceToken& fence,
                NormalizedOrderOutcome outcome,
                Completion completion) override {
      auto request_id = RequestId::parse(outcome.correlation.request_id);
      if (!request_id) {
        completion(std::unexpected(store_error(
            StoreErrorCode::invalid_record,
            TransactionBoundary::terminal_commit)));
        return;
      }
      completion(store_.commit_outcome_locked(
          account,
          RequestKey{outcome.correlation.principal_id, std::move(*request_id)},
          fence, outcome, nullptr, TransactionBoundary::terminal_commit,
          SqliteStoreFailpoint::outcome_before_commit));
    }

    StoreHealth health() const override { return store_.health_locked(); }

   private:
    SqliteOrderStore& store_;
  };

  class AuditLeaseDurabilityAdapter final
      : public runtime::AccountLeaseDurability {
   public:
    explicit AuditLeaseDurabilityAdapter(SqliteOrderStore& store) noexcept
        : store_(store) {}

    const AccountBinding& account_binding() const noexcept override {
      return store_.account_binding();
    }

    std::expected<central::FenceToken, runtime::LeaseError> install_epoch(
        const AccountBinding& account, std::uint64_t epoch,
        runtime::LeaseTime) override {
      auto result = store_.install_epoch_locked(account, epoch);
      if (!result)
        return std::unexpected(map_lease_error(result.error().code));
      return *result;
    }

    std::expected<runtime::LeaseGrant, runtime::LeaseError> acquire(
        const AccountBinding& account, runtime::LeaseHolderId holder,
        runtime::HostBootId host_boot, std::uint64_t installed_epoch,
        runtime::LeaseTime now, std::chrono::milliseconds ttl,
        std::chrono::milliseconds quarantine) override {
      return store_.acquire_locked(account, holder, host_boot, installed_epoch,
                                   now, ttl, quarantine);
    }

    std::expected<runtime::LeaseGrant, runtime::LeaseError> renew(
        const runtime::LeaseGrant& expected, runtime::LeaseTime now,
        std::chrono::milliseconds ttl) override {
      return store_.renew_locked(expected, now, ttl);
    }

    std::expected<void, runtime::LeaseError> release(
        const runtime::LeaseGrant& expected, runtime::LeaseTime now,
        runtime::LeaseReleaseReason reason) override {
      return store_.release_locked(expected, now, reason);
    }

    std::expected<runtime::LeaseStatus, runtime::LeaseError> inspect(
        const AccountBinding& account) const override {
      return store_.inspect_locked(account);
    }

   private:
    SqliteOrderStore& store_;
  };

  class AuditContext final : public runtime::AuditTransactionContext {
   public:
    explicit AuditContext(SqliteOrderStore& store) noexcept
        : order_store_(store), lease_durability_(store) {}

    DurableOrderStore* durable_order_store() noexcept override {
      return &order_store_;
    }

    runtime::AccountLeaseDurability* lease_durability() noexcept override {
      return &lease_durability_;
    }

   private:
    AuditOrderStoreAdapter order_store_;
    AuditLeaseDurabilityAdapter lease_durability_;
  };

  const AccountBinding& account_binding() const noexcept override { return config_.account; }

  std::expected<void, risk::AuditError> record(
      const risk::RiskDecisionRecord& decision) override {
    std::lock_guard lock{mutex_};
    if (!writable_ || quarantined_ || database_ == nullptr)
      return std::unexpected(risk::AuditError::unavailable);
    if (decision.decision != risk::RiskDecision::rejected)
      return std::unexpected(risk::AuditError::internal);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(risk::AuditError::unavailable);
    if (auto appended = append_risk_audit_locked(decision); !appended)
      return appended;
    if (auto fault =
            consume_failpoint(SqliteStoreFailpoint::audit_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(risk::AuditError::unavailable);
    }
    if (transaction.commit() != SQLITE_OK) {
      mark_failed(map_sqlite_error(sqlite3_errcode(database_)));
      return std::unexpected(risk::AuditError::unavailable);
    }
    return {};
  }

  StoreResult<std::uint64_t> advance_epoch(
      const AccountBinding& account,
      std::optional<std::uint64_t> observed_database_epoch) override {
    std::lock_guard lock{mutex_};
    if (!same_account(account, config_.account))
      return std::unexpected(store_error(StoreErrorCode::account_mismatch,
                                         TransactionBoundary::epoch_install));
    auto stored = read_ledger(config_.epoch_ledger_path);
    if (!stored) return std::unexpected(store_error(stored.error(), TransactionBoundary::epoch_install));
    if (!same_account(stored->account, account))
      return std::unexpected(store_error(StoreErrorCode::account_mismatch,
                                         TransactionBoundary::epoch_install));
    const auto observed = observed_database_epoch.value_or(0);
    const auto highest = std::max(stored->epoch, observed);
    if (highest == std::numeric_limits<std::uint64_t>::max())
      return std::unexpected(store_error(StoreErrorCode::full, TransactionBoundary::epoch_install));
    const auto next = highest + 1U;
    if (auto persisted = persist_ledger(config_.epoch_ledger_path, account, next); !persisted)
      return std::unexpected(persisted.error());
    return next;
  }

  StoreResult<central::FenceToken> install_epoch(
      const AccountBinding& account, std::uint64_t new_epoch) override {
    std::lock_guard lock{mutex_};
    return install_epoch_locked(account, new_epoch);
  }

  std::expected<central::FenceToken, runtime::LeaseError> install_epoch(
      const AccountBinding& account, std::uint64_t epoch,
      runtime::LeaseTime) override {
    std::lock_guard lock{mutex_};
    auto result = install_epoch_locked(account, epoch);
    if (!result) return std::unexpected(map_lease_error(result.error().code));
    return *result;
  }

  StoreResult<ReserveResult> reserve(const AccountBinding& account,
                                     const ReserveCommand& command) override {
    std::lock_guard lock{mutex_};
    return reserve_locked(account, command);
  }

  StoreResult<ReserveResult> reserve_locked(const AccountBinding& account,
                                            const ReserveCommand& command) {
    constexpr auto boundary = TransactionBoundary::reserve;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    if (command.request.principal_id != command.client_order.principal_id ||
        !detail::valid_durable_identifier(command.request.request_id.value()) ||
        !detail::valid_durable_identifier(command.client_order.client_order_id.value()))
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    int code{};
    auto existing = load_request(database_, command.request, &code);
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    if (existing) {
      ReserveResult result{};
      result.request = *existing;
      result.ownership = OwnershipCode::owned_by_request_principal;
      if (!(existing->request_fingerprint == command.request_fingerprint)) {
        result.code = ReserveCode::idempotency_conflict;
      } else if (existing->outcome) {
        result.code = ReserveCode::replay;
        result.replay = existing->outcome;
      } else if (existing->status == DurableRequestStatus::submit_armed ||
                 existing->status == DurableRequestStatus::uncertain) {
        result.code = ReserveCode::uncertain;
      } else {
        result.code = ReserveCode::in_progress;
      }
      return result;
    }

    auto order = load_order(database_, command.client_order.client_order_id.value(), &code);
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    OwnershipCode ownership = OwnershipCode::created;
    ReserveCode rejection_code = ReserveCode::reserved;
    const NormalizedOrderOutcome* rejection = nullptr;
    if (command.operation == Operation::place_order && order) {
      if (order->key.principal_id == command.request.principal_id) {
        ownership = OwnershipCode::owned_by_request_principal;
        rejection_code = ReserveCode::client_order_exists;
        rejection = &command.rejection_outcomes.client_order_exists;
      } else {
        ownership = OwnershipCode::ownership_conflict;
        rejection_code = ReserveCode::ownership_conflict;
        rejection = &command.rejection_outcomes.ownership_conflict;
      }
    } else if (command.operation == Operation::cancel_order) {
      if (!order) {
        ownership = OwnershipCode::target_missing;
        rejection_code = ReserveCode::cancel_target_missing;
        rejection = &command.rejection_outcomes.cancel_target_missing;
      } else if (order->key.principal_id != command.request.principal_id) {
        ownership = OwnershipCode::ownership_conflict;
        rejection_code = ReserveCode::ownership_conflict;
        rejection = &command.rejection_outcomes.ownership_conflict;
      } else {
        ownership = OwnershipCode::owned_by_request_principal;
      }
    }
    if (rejection != nullptr &&
        (rejection->outcome != CanonicalOrderOutcome::rejected ||
         rejection->retryable || rejection->reconciliation_required ||
         rejection->correlation.principal_id != command.request.principal_id ||
         rejection->correlation.request_id != command.request.request_id.value() ||
         rejection->correlation.client_order_id != command.client_order.client_order_id.value()))
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));

    // Stamp the active writer-lease fence onto the request. Allocating a new
    // counter here would desync schema_meta from account_lease and make
    // SubmissionFence::issue reject every live submit (stale_fence).
    if (current_fence_.fence_epoch == 0U ||
        current_fence_.fence_epoch != installed_epoch_ ||
        current_fence_.fence_counter == 0U) {
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    }
    const central::FenceToken fence = current_fence_;
    std::optional<PersistedOrderOutcome> persisted_rejection;
    if (rejection != nullptr) {
      auto sequence = allocate_sequence(boundary);
      if (!sequence) return std::unexpected(sequence.error());
      PersistedOrderOutcome persisted{*rejection, *sequence, {}};
      persisted.response_json = serialize_client_outcome(persisted);
      if (persisted.response_json.size() > kCanonicalResponseMaximum)
        return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
      persisted_rejection = std::move(persisted);
    }

    Statement insert{database_,
      "INSERT INTO requests(principal_id,request_id,client_order_principal_id,"
      "client_order_id,operation,fence_epoch,fence_counter,request_fingerprint,status,"
      "created_at_ms,updated_at_ms,outcome_kind,outcome_source,outcome_category,"
      "outcome_reason,exact_quantity,exact_filled_quantity,exact_remaining_quantity,"
      "exchange_sequence,submission_phase,outcome_retryable,reconciliation_required,"
      "simulated,transport_id,durable_sequence,exchange_order_id,response_json,completed_at_ms)"
      " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);"};
    if (insert.code() != SQLITE_OK) return sql_failure(insert.code(), boundary);
    const auto now = now_ms();
    code = insert.bind_text(1, command.request.principal_id.value());
    code = code == SQLITE_OK ? insert.bind_text(2, command.request.request_id.value()) : code;
    code = code == SQLITE_OK ? insert.bind_text(3, command.client_order.principal_id.value()) : code;
    code = code == SQLITE_OK ? insert.bind_text(4, command.client_order.client_order_id.value()) : code;
    code = code == SQLITE_OK ? insert.bind_text(5, command.operation == Operation::place_order ? "place_order" : "cancel_order") : code;
    code = code == SQLITE_OK ? insert.bind_u64(6, fence.fence_epoch) : code;
    code = code == SQLITE_OK ? insert.bind_u64(7, fence.fence_counter) : code;
    code = code == SQLITE_OK ? insert.bind_blob(8, command.request_fingerprint.bytes()) : code;
    code = code == SQLITE_OK ? insert.bind_text(9, rejection ? "invalid_rejected" : "reserved") : code;
    code = code == SQLITE_OK ? insert.bind_i64(10, now) : code;
    code = code == SQLITE_OK ? insert.bind_i64(11, now) : code;
    if (persisted_rejection) {
      if (code == SQLITE_OK && !bind_outcome(insert, 12, *persisted_rejection)) code = SQLITE_RANGE;
      code = code == SQLITE_OK ? insert.bind_i64(28, now) : code;
    } else {
      for (int index = 12; index <= 28 && code == SQLITE_OK; ++index) code = insert.bind_null(index);
    }
    if (code != SQLITE_OK || insert.step() != SQLITE_DONE) return sql_failure(sqlite3_errcode(database_), boundary);

    if (command.operation == Operation::place_order && rejection == nullptr) {
      Statement insert_order{database_,
        "INSERT INTO client_orders(principal_id,client_order_id,first_request_principal_id,"
        "first_request_id,last_request_principal_id,last_request_id,request_fingerprint,status,"
        "created_at_ms,updated_at_ms) VALUES(?,?,?,?,?,?,?,?,?,?);"};
      if (insert_order.code() != SQLITE_OK) return sql_failure(insert_order.code(), boundary);
      code = insert_order.bind_text(1, command.client_order.principal_id.value());
      code = code == SQLITE_OK ? insert_order.bind_text(2, command.client_order.client_order_id.value()) : code;
      code = code == SQLITE_OK ? insert_order.bind_text(3, command.request.principal_id.value()) : code;
      code = code == SQLITE_OK ? insert_order.bind_text(4, command.request.request_id.value()) : code;
      code = code == SQLITE_OK ? insert_order.bind_text(5, command.request.principal_id.value()) : code;
      code = code == SQLITE_OK ? insert_order.bind_text(6, command.request.request_id.value()) : code;
      code = code == SQLITE_OK ? insert_order.bind_blob(7, command.request_fingerprint.bytes()) : code;
      code = code == SQLITE_OK ? insert_order.bind_text(8, "reserved") : code;
      code = code == SQLITE_OK ? insert_order.bind_i64(9, now) : code;
      code = code == SQLITE_OK ? insert_order.bind_i64(10, now) : code;
      if (code != SQLITE_OK || insert_order.step() != SQLITE_DONE)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::reserve_before_commit))
      return injected_failure(*fault, boundary);
    code = transaction.commit();
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    auto current = load_request(database_, command.request, &code);
    if (!current || code != SQLITE_OK) return sql_failure(code == SQLITE_OK ? SQLITE_CORRUPT : code, boundary);
    ReserveResult result{rejection ? rejection_code : ReserveCode::reserved, ownership,
                         *current, order, persisted_rejection};
    if (!rejection && command.operation == Operation::place_order)
      result.client_order = load_order(database_, command.client_order.client_order_id.value(), &code);
    else if (order) result.client_order = order;
    return result;
  }

  StoreResult<MutationResult> record_risk_decision(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const RiskDecisionRecord& decision) override {
    std::lock_guard lock{mutex_};
    return record_risk_decision_locked(account, request, expected_fence,
                                       decision);
  }

  StoreResult<MutationResult> record_risk_decision_locked(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const RiskDecisionRecord& decision) {
    constexpr auto boundary = TransactionBoundary::risk;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    const bool valid_approval = decision.decision == RiskDecision::approved && decision.reservation && !decision.rejection;
    const bool valid_rejection = decision.decision == RiskDecision::rejected && !decision.reservation && decision.rejection;
    if (!valid_approval && !valid_rejection)
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    int code{};
    auto current = load_request(database_, request, &code);
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    if (!current) return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    if (current->fence != expected_fence || expected_fence.fence_epoch != installed_epoch_)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    const bool revalidating =
        current->status == DurableRequestStatus::retryable_pre_submit;
    if (current->status != DurableRequestStatus::reserved && !revalidating) {
      if (current->status == DurableRequestStatus::risk_approved &&
          decision.reservation && current->risk == decision.reservation)
        return MutationResult{MutationCode::idempotent_replay, *current,
                              current->outcome};
      if (current->outcome && decision.rejection &&
          current->outcome->normalized == *decision.rejection)
        return MutationResult{MutationCode::idempotent_replay, *current,
                              current->outcome};
      return std::unexpected(
          store_error(StoreErrorCode::invalid_transition, boundary));
    }
    const auto now = now_ms();
    std::optional<PersistedOrderOutcome> persisted;
    if (valid_rejection) {
      if (!correlation_matches(*decision.rejection, *current) ||
          !valid_local_pre_submit_rejection(*decision.rejection) ||
          decision.rejection->failure_category !=
              OutcomeFailureCategory::risk ||
          decision.rejection->reason != OutcomeReason::risk_rejected ||
          decision.rejection->retryable)
        return std::unexpected(
            store_error(StoreErrorCode::invalid_record, boundary));
      auto sequence = allocate_sequence(boundary);
      if (!sequence) return std::unexpected(sequence.error());
      persisted = PersistedOrderOutcome{*decision.rejection, *sequence, {}};
      persisted->response_json = serialize_client_outcome(*persisted);
    }
    Statement update{database_, valid_approval ?
      "UPDATE requests SET status='risk_approved',risk_reservation_id=?,risk_policy_epoch=?,"
      "risk_snapshot_version=?,risk_disposition='reserved',updated_at_ms=?,completed_at_ms=NULL,"
      "outcome_kind=NULL,outcome_source=NULL,outcome_category=NULL,outcome_reason=NULL,"
      "exact_quantity=NULL,exact_filled_quantity=NULL,exact_remaining_quantity=NULL,"
      "exchange_sequence=NULL,submission_phase=NULL,outcome_retryable=NULL,"
      "reconciliation_required=NULL,simulated=NULL,transport_id=NULL,durable_sequence=NULL,"
      "exchange_order_id=NULL,response_json=NULL WHERE principal_id=? "
      "AND request_id=? AND status IN ('reserved','retryable_pre_submit') AND fence_epoch=? "
      "AND fence_counter=? AND (SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;" :
      "UPDATE requests SET status='risk_rejected',updated_at_ms=?,completed_at_ms=?,"
      "risk_disposition=CASE WHEN status='retryable_pre_submit' THEN 'released' "
      "ELSE risk_disposition END,outcome_kind=?,outcome_source=?,outcome_category=?,outcome_reason=?,"
      "exact_quantity=?,exact_filled_quantity=?,exact_remaining_quantity=?,exchange_sequence=?,submission_phase=?,"
      "outcome_retryable=?,reconciliation_required=?,simulated=?,transport_id=?,durable_sequence=?,"
      "exchange_order_id=?,response_json=? WHERE principal_id=? AND request_id=? "
      "AND status IN ('reserved','retryable_pre_submit') AND fence_epoch=? AND fence_counter=? "
      "AND (SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    if (update.code() != SQLITE_OK) return sql_failure(update.code(), boundary);
    if (valid_approval) {
      code = update.bind_text(1, decision.reservation->reservation_id.value());
      code = code == SQLITE_OK ? update.bind_u64(2, decision.reservation->policy_epoch) : code;
      code = code == SQLITE_OK ? update.bind_u64(3, decision.reservation->snapshot_version) : code;
      code = code == SQLITE_OK ? update.bind_i64(4, now) : code;
      code = code == SQLITE_OK ? update.bind_text(5, request.principal_id.value()) : code;
      code = code == SQLITE_OK ? update.bind_text(6, request.request_id.value()) : code;
      code = code == SQLITE_OK ? update.bind_u64(7, expected_fence.fence_epoch) : code;
      code = code == SQLITE_OK ? update.bind_u64(8, expected_fence.fence_counter) : code;
      code = code == SQLITE_OK ? update.bind_u64(9, expected_fence.fence_epoch) : code;
    } else {
      code = update.bind_i64(1, now);
      code = code == SQLITE_OK ? update.bind_i64(2, now) : code;
      if (code == SQLITE_OK && !bind_outcome(update, 3, *persisted)) code = SQLITE_RANGE;
      code = code == SQLITE_OK ? update.bind_text(19, request.principal_id.value()) : code;
      code = code == SQLITE_OK ? update.bind_text(20, request.request_id.value()) : code;
      code = code == SQLITE_OK ? update.bind_u64(21, expected_fence.fence_epoch) : code;
      code = code == SQLITE_OK ? update.bind_u64(22, expected_fence.fence_counter) : code;
      code = code == SQLITE_OK ? update.bind_u64(23, expected_fence.fence_epoch) : code;
    }
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return sql_failure(code == SQLITE_OK ? sqlite3_errcode(database_) : code, boundary);
    if (valid_approval) {
      Statement risk{database_,
        "INSERT INTO risk_reservations(reservation_id,principal_id,request_id,policy_epoch,"
        "snapshot_version,disposition,created_at_ms,updated_at_ms) "
        "VALUES(?,?,?,?,?,'reserved',?,?) ON CONFLICT(principal_id,request_id) DO UPDATE SET "
        "reservation_id=excluded.reservation_id,policy_epoch=excluded.policy_epoch,"
        "snapshot_version=excluded.snapshot_version,disposition='reserved',"
        "updated_at_ms=excluded.updated_at_ms;"};
      if (risk.code() != SQLITE_OK) return sql_failure(risk.code(), boundary);
      code = risk.bind_text(1, decision.reservation->reservation_id.value());
      code = code == SQLITE_OK ? risk.bind_text(2, request.principal_id.value()) : code;
      code = code == SQLITE_OK ? risk.bind_text(3, request.request_id.value()) : code;
      code = code == SQLITE_OK ? risk.bind_u64(4, decision.reservation->policy_epoch) : code;
      code = code == SQLITE_OK ? risk.bind_u64(5, decision.reservation->snapshot_version) : code;
      code = code == SQLITE_OK ? risk.bind_i64(6, now) : code;
      code = code == SQLITE_OK ? risk.bind_i64(7, now) : code;
      if (code != SQLITE_OK || risk.step() != SQLITE_DONE ||
          sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    } else if (revalidating) {
      Statement release{database_,
        "UPDATE risk_reservations SET disposition='released',updated_at_ms=? "
        "WHERE principal_id=? AND request_id=? AND disposition='reserved';"};
      code = release.code();
      if (code == SQLITE_OK) code = release.bind_i64(1, now);
      if (code == SQLITE_OK) code = release.bind_text(2, request.principal_id.value());
      if (code == SQLITE_OK) code = release.bind_text(3, request.request_id.value());
      if (code != SQLITE_OK || release.step() != SQLITE_DONE ||
          sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (current->operation == Operation::place_order) {
      Statement order_update{database_, valid_approval ?
        "UPDATE client_orders SET status='risk_approved',updated_at_ms=? WHERE principal_id=? "
        "AND client_order_id=? AND status IN ('reserved','risk_approved');" :
        "UPDATE client_orders SET status='rejected',updated_at_ms=? WHERE principal_id=? "
        "AND client_order_id=? AND status IN ('reserved','risk_approved');"};
      code = order_update.code();
      if (code == SQLITE_OK) code = order_update.bind_i64(1, now);
      if (code == SQLITE_OK) code = order_update.bind_text(2, current->client_order.principal_id.value());
      if (code == SQLITE_OK) code = order_update.bind_text(3, current->client_order.client_order_id.value());
      if (code != SQLITE_OK || order_update.step() != SQLITE_DONE ||
          sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::risk_before_commit))
      return injected_failure(*fault, boundary);
    code = transaction.commit();
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return sql_failure(SQLITE_CORRUPT, boundary);
    return MutationResult{MutationCode::committed, *current, persisted};
  }

  StoreResult<MutationResult> record_pre_submit_failure(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& rejection) override {
    std::lock_guard lock{mutex_};
    return record_pre_submit_failure_locked(account, request, expected_fence,
                                            rejection);
  }

  StoreResult<MutationResult> record_pre_submit_failure_locked(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& rejection) {
    constexpr auto boundary = TransactionBoundary::risk;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return sql_failure(transaction.code(), boundary);
    int code{};
    auto current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK)
      return std::unexpected(
          store_error(StoreErrorCode::invalid_record, boundary));
    if (current->fence != expected_fence ||
        expected_fence.fence_epoch != installed_epoch_)
      return std::unexpected(
          store_error(StoreErrorCode::stale_fence, boundary));
    if (current->status != DurableRequestStatus::risk_approved &&
        current->status != DurableRequestStatus::retryable_pre_submit)
      return std::unexpected(
          store_error(StoreErrorCode::invalid_transition, boundary));
    if (!correlation_matches(rejection, *current) ||
        !valid_local_pre_submit_rejection(rejection))
      return std::unexpected(
          store_error(StoreErrorCode::invalid_record, boundary));

    const auto now = now_ms();
    std::optional<PersistedOrderOutcome> persisted;
    if (!rejection.retryable) {
      auto sequence = allocate_sequence(boundary);
      if (!sequence) return std::unexpected(sequence.error());
      persisted = PersistedOrderOutcome{rejection, *sequence, {}};
      persisted->response_json = serialize_client_outcome(*persisted);
    }

    Statement update{database_, rejection.retryable ?
      "UPDATE requests SET status='retryable_pre_submit',updated_at_ms=?,completed_at_ms=NULL,"
      "outcome_kind=NULL,outcome_source=NULL,outcome_category=NULL,outcome_reason=NULL,"
      "exact_quantity=NULL,exact_filled_quantity=NULL,exact_remaining_quantity=NULL,"
      "exchange_sequence=NULL,submission_phase=NULL,outcome_retryable=NULL,"
      "reconciliation_required=NULL,simulated=NULL,transport_id=NULL,durable_sequence=NULL,"
      "exchange_order_id=NULL,response_json=NULL WHERE principal_id=? AND request_id=? "
      "AND fence_epoch=? AND fence_counter=? AND status IN "
      "('risk_approved','retryable_pre_submit') AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;" :
      "UPDATE requests SET status='invalid_rejected',risk_disposition='released',"
      "updated_at_ms=?,completed_at_ms=?,outcome_kind=?,outcome_source=?,"
      "outcome_category=?,outcome_reason=?,exact_quantity=?,exact_filled_quantity=?,"
      "exact_remaining_quantity=?,exchange_sequence=?,submission_phase=?,outcome_retryable=?,"
      "reconciliation_required=?,simulated=?,transport_id=?,durable_sequence=?,exchange_order_id=?,"
      "response_json=? WHERE principal_id=? AND request_id=? AND fence_epoch=? AND fence_counter=? "
      "AND status IN ('risk_approved','retryable_pre_submit') AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    code = update.code();
    if (rejection.retryable) {
      if (code == SQLITE_OK) code = update.bind_i64(1, now);
      if (code == SQLITE_OK) code = update.bind_text(2, request.principal_id.value());
      if (code == SQLITE_OK) code = update.bind_text(3, request.request_id.value());
      if (code == SQLITE_OK) code = update.bind_u64(4, expected_fence.fence_epoch);
      if (code == SQLITE_OK) code = update.bind_u64(5, expected_fence.fence_counter);
      if (code == SQLITE_OK) code = update.bind_u64(6, expected_fence.fence_epoch);
    } else {
      if (code == SQLITE_OK) code = update.bind_i64(1, now);
      if (code == SQLITE_OK) code = update.bind_i64(2, now);
      if (code == SQLITE_OK && !bind_outcome(update, 3, *persisted))
        code = SQLITE_RANGE;
      if (code == SQLITE_OK) code = update.bind_text(19, request.principal_id.value());
      if (code == SQLITE_OK) code = update.bind_text(20, request.request_id.value());
      if (code == SQLITE_OK) code = update.bind_u64(21, expected_fence.fence_epoch);
      if (code == SQLITE_OK) code = update.bind_u64(22, expected_fence.fence_counter);
      if (code == SQLITE_OK) code = update.bind_u64(23, expected_fence.fence_epoch);
    }
    if (code != SQLITE_OK || update.step() != SQLITE_DONE ||
        sqlite3_changes(database_) != 1)
      return sql_failure(code == SQLITE_OK ? sqlite3_errcode(database_) : code,
                         boundary);

    if (!rejection.retryable) {
      Statement risk{database_,
        "UPDATE risk_reservations SET disposition='released',updated_at_ms=? "
        "WHERE principal_id=? AND request_id=? AND reservation_id=? "
        "AND disposition='reserved';"};
      code = risk.code();
      if (code == SQLITE_OK) code = risk.bind_i64(1, now);
      if (code == SQLITE_OK) code = risk.bind_text(2, request.principal_id.value());
      if (code == SQLITE_OK) code = risk.bind_text(3, request.request_id.value());
      if (code == SQLITE_OK && current->risk)
        code = risk.bind_text(4, current->risk->reservation_id.value());
      else if (code == SQLITE_OK)
        code = SQLITE_CONSTRAINT;
      if (code != SQLITE_OK || risk.step() != SQLITE_DONE ||
          sqlite3_changes(database_) != 1)
        return sql_failure(code == SQLITE_OK ? sqlite3_errcode(database_) : code,
                           boundary);

      if (current->operation == Operation::place_order) {
        Statement order{database_,
          "UPDATE client_orders SET status='rejected',updated_at_ms=? "
          "WHERE principal_id=? AND client_order_id=? AND status='risk_approved';"};
        code = order.code();
        if (code == SQLITE_OK) code = order.bind_i64(1, now);
        if (code == SQLITE_OK) code = order.bind_text(
            2, current->client_order.principal_id.value());
        if (code == SQLITE_OK) code = order.bind_text(
            3, current->client_order.client_order_id.value());
        if (code != SQLITE_OK || order.step() != SQLITE_DONE ||
            sqlite3_changes(database_) != 1)
          return sql_failure(
              code == SQLITE_OK ? sqlite3_errcode(database_) : code, boundary);
      }
    }
    if (transaction.commit() != SQLITE_OK)
      return sql_failure(sqlite3_errcode(database_), boundary);
    current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return sql_failure(SQLITE_CORRUPT, boundary);
    return MutationResult{MutationCode::committed, *current, persisted};
  }

  StoreResult<ArmResult> arm_submission(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, Sha256Digest action_hash,
      std::uint64_t nonce) override {
    std::lock_guard lock{mutex_};
    return arm_submission_locked(account, request, expected_fence,
                                 std::move(action_hash), nonce);
  }

  StoreResult<ArmResult> arm_submission_locked(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, Sha256Digest action_hash,
      std::uint64_t nonce) {
    constexpr auto boundary = TransactionBoundary::arm;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    int code{};
    auto current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    if (current->fence != expected_fence || expected_fence.fence_epoch != installed_epoch_)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (terminal(current->status) || current->status == DurableRequestStatus::uncertain)
      return ArmResult{ArmCode::terminal, *current, std::nullopt};
    if (current->status == DurableRequestStatus::submit_armed) {
      if (current->action_hash == action_hash && current->nonce == nonce && current->attempt_no == 1U)
        return ArmResult{ArmCode::already_armed, *current, std::nullopt};
      return std::unexpected(store_error(StoreErrorCode::invalid_transition, boundary));
    }
    if (current->status != DurableRequestStatus::risk_approved)
      return std::unexpected(store_error(StoreErrorCode::invalid_transition, boundary));
    const auto now = now_ms();
    Statement update{database_,
      "UPDATE requests SET status='submit_armed',action_hash=?,nonce=?,attempt_no=1,"
      "submit_armed_at_ms=?,updated_at_ms=? WHERE principal_id=? AND request_id=? "
      "AND status='risk_approved' AND fence_epoch=? AND fence_counter=? AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    code = update.code();
    if (code == SQLITE_OK) code = update.bind_blob(1, action_hash.bytes());
    if (code == SQLITE_OK) code = update.bind_u64(2, nonce);
    if (code == SQLITE_OK) code = update.bind_i64(3, now);
    if (code == SQLITE_OK) code = update.bind_i64(4, now);
    if (code == SQLITE_OK) code = update.bind_text(5, request.principal_id.value());
    if (code == SQLITE_OK) code = update.bind_text(6, request.request_id.value());
    if (code == SQLITE_OK) code = update.bind_u64(7, expected_fence.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(8, expected_fence.fence_counter);
    if (code == SQLITE_OK) code = update.bind_u64(9, expected_fence.fence_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return sql_failure(sqlite3_errcode(database_), boundary);
    if (current->operation == Operation::place_order) {
      Statement order{database_, "UPDATE client_orders SET status='submit_armed',updated_at_ms=? WHERE principal_id=? AND client_order_id=? AND status='risk_approved';"};
      code = order.code();
      if (code == SQLITE_OK) code = order.bind_i64(1, now);
      if (code == SQLITE_OK) code = order.bind_text(2, current->client_order.principal_id.value());
      if (code == SQLITE_OK) code = order.bind_text(3, current->client_order.client_order_id.value());
      if (code != SQLITE_OK || order.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::arm_before_commit))
      return injected_failure(*fault, boundary);
    code = transaction.commit();
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return sql_failure(SQLITE_CORRUPT, boundary);
    auto token = mint_submission_token(config_.account, request, 1U, expected_fence);
    return ArmResult{ArmCode::armed, *current, std::move(token)};
  }

  StoreResult<LookupResult> lookup(
      const AccountBinding& account, const RequestKey& request,
      const Sha256Digest& request_fingerprint) const override {
    std::lock_guard lock{mutex_};
    return lookup_locked(account, request, request_fingerprint);
  }

  StoreResult<LookupResult> lookup_locked(
      const AccountBinding& account, const RequestKey& request,
      const Sha256Digest& request_fingerprint) const {
    constexpr auto boundary = TransactionBoundary::reserve;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    int code{};
    auto current = load_request(database_, request, &code);
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    if (!current) return LookupResult{LookupCode::absent, std::nullopt, std::nullopt};
    if (!(current->request_fingerprint == request_fingerprint))
      return LookupResult{LookupCode::idempotency_conflict, *current, std::nullopt};
    if (current->outcome && (terminal(current->status) || current->status == DurableRequestStatus::uncertain))
      return LookupResult{LookupCode::replay, *current, current->outcome};
    if (current->status == DurableRequestStatus::submit_armed || current->status == DurableRequestStatus::uncertain)
      return LookupResult{LookupCode::uncertain, *current, current->outcome};
    return LookupResult{LookupCode::in_progress, *current, std::nullopt};
  }

  StoreResult<RecoveryPage> list_recovery_work(
      const AccountBinding& account, const RecoveryCursor& cursor,
      std::size_t limit) const override {
    std::lock_guard lock{mutex_};
    return list_recovery_work_locked(account, cursor, limit);
  }

  StoreResult<RecoveryPage> list_recovery_work_locked(
      const AccountBinding& account, const RecoveryCursor& cursor,
      std::size_t limit) const {
    constexpr auto boundary = TransactionBoundary::recovery_claim;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    if (limit == 0 || limit > kRecoveryPageMaximum)
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    std::string sql =
      "SELECT principal_id,request_id,status,next_reconcile_at_ms,reconcile_attempts "
      "FROM requests WHERE (status IN ('submit_armed','uncertain') OR "
      "(status='accepted' AND outcome_kind='accepted'))";
    if (cursor.after)
      sql += " AND (status,COALESCE(next_reconcile_at_ms,-9223372036854775808),"
             "principal_id,request_id)>(?,?,?,?)";
    sql += " ORDER BY status,COALESCE(next_reconcile_at_ms,-9223372036854775808),"
           "principal_id,request_id LIMIT ?;";
    Statement statement{database_, sql.c_str()};
    int code = statement.code();
    int bind = 1;
    if (cursor.after && code == SQLITE_OK) {
      code = statement.bind_text(bind++, request_status_name(cursor.after->status));
      code = code == SQLITE_OK
          ? statement.bind_i64(
                bind++, cursor.after->next_reconcile_at_ms.value_or(
                            std::numeric_limits<std::int64_t>::min()))
          : code;
      code = code == SQLITE_OK ? statement.bind_text(bind++, cursor.after->request.principal_id.value()) : code;
      code = code == SQLITE_OK ? statement.bind_text(bind++, cursor.after->request.request_id.value()) : code;
    }
    code = code == SQLITE_OK ? statement.bind_u64(bind, limit + 1U) : code;
    if (code != SQLITE_OK) return sql_failure(code, boundary);
    RecoveryPage page{};
    while ((code = statement.step()) == SQLITE_ROW) {
      RequestKey key{parse_principal(text_column(statement.get(), 0)),
                     parse_identifier<RequestId>(text_column(statement.get(), 1))};
      int load_code{};
      auto request = load_request(database_, key, &load_code);
      if (!request || load_code != SQLITE_OK) return sql_failure(SQLITE_CORRUPT, boundary);
      std::optional<std::int64_t> next;
      if (sqlite3_column_type(statement.get(), 3) != SQLITE_NULL)
        next = sqlite3_column_int64(statement.get(), 3);
      page.records.push_back(RecoveryRecord{request->key, request->client_order,
        request->status, request->operation, request->request_fingerprint, request->fence,
        request->action_hash, request->attempt_no, request->submit_armed_at_ms, next,
        static_cast<std::uint32_t>(sqlite3_column_int(statement.get(), 4)),
        request->outcome});
    }
    if (code != SQLITE_DONE) return sql_failure(code, boundary);
    if (page.records.size() > limit) {
      page.records.pop_back();
      const auto& last = page.records.back();
      page.next = RecoveryCursor{
          RecoveryPosition{last.status, last.next_reconcile_at_ms, last.request}};
    }
    return page;
  }

  StoreResult<ClaimResult> claim_reconciliation(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, std::int64_t now_ms_value,
      std::int64_t claim_until_ms) override {
    std::lock_guard lock{mutex_};
    return claim_reconciliation_locked(account, request, expected_fence,
                                       now_ms_value, claim_until_ms);
  }

  StoreResult<ClaimResult> claim_reconciliation_locked(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence, std::int64_t now_ms_value,
      std::int64_t claim_until_ms) {
    constexpr auto boundary = TransactionBoundary::recovery_claim;
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    if (claim_until_ms <= now_ms_value)
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    int code{};
    auto current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    if (current->fence != expected_fence || expected_fence.fence_epoch != installed_epoch_)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (current->status != DurableRequestStatus::uncertain &&
        !(current->status == DurableRequestStatus::accepted && current->outcome &&
          current->outcome->normalized.outcome == CanonicalOrderOutcome::accepted))
      return std::unexpected(store_error(StoreErrorCode::invalid_transition, boundary));
    Statement due{database_, "SELECT next_reconcile_at_ms,reconcile_claim_until_ms FROM requests WHERE principal_id=? AND request_id=?;"};
    code = due.code();
    if (code == SQLITE_OK) code = due.bind_text(1, request.principal_id.value());
    if (code == SQLITE_OK) code = due.bind_text(2, request.request_id.value());
    if (code != SQLITE_OK || due.step() != SQLITE_ROW) return sql_failure(sqlite3_errcode(database_), boundary);
    if (sqlite3_column_type(due.get(), 0) != SQLITE_NULL && sqlite3_column_int64(due.get(), 0) > now_ms_value)
      return ClaimResult{ClaimCode::not_due, recovery_from(*current, due.get()),};
    if (sqlite3_column_type(due.get(), 1) != SQLITE_NULL && sqlite3_column_int64(due.get(), 1) > now_ms_value)
      return ClaimResult{ClaimCode::already_claimed, recovery_from(*current, due.get()),};
    // Recovery ownership is a bounded claim under the request's existing
    // fence. It must not advance the account-wide authoritative lease fence
    // behind LifecycleCoordinator's back.
    Statement update{database_,
      "UPDATE requests SET reconcile_owner_fence_epoch=?,"
      "reconcile_owner_fence_counter=?,reconcile_claim_until_ms=?,"
      "reconcile_attempts=reconcile_attempts+1,updated_at_ms=? "
      "WHERE principal_id=? AND request_id=? AND fence_epoch=? AND fence_counter=? "
      "AND (reconcile_claim_until_ms IS NULL OR reconcile_claim_until_ms<=?) AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    code = update.code();
    if (code == SQLITE_OK) code = update.bind_u64(1, expected_fence.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(2, expected_fence.fence_counter);
    if (code == SQLITE_OK) code = update.bind_i64(3, claim_until_ms);
    if (code == SQLITE_OK) code = update.bind_i64(4, now_ms_value);
    if (code == SQLITE_OK) code = update.bind_text(5, request.principal_id.value());
    if (code == SQLITE_OK) code = update.bind_text(6, request.request_id.value());
    if (code == SQLITE_OK) code = update.bind_u64(7, expected_fence.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(8, expected_fence.fence_counter);
    if (code == SQLITE_OK) code = update.bind_i64(9, now_ms_value);
    if (code == SQLITE_OK) code = update.bind_u64(10, expected_fence.fence_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::recovery_claim_before_commit))
      return injected_failure(*fault, boundary);
    if (transaction.commit() != SQLITE_OK) return sql_failure(sqlite3_errcode(database_), boundary);
    current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return sql_failure(SQLITE_CORRUPT, boundary);
    return ClaimResult{ClaimCode::claimed, recovery_from(*current, nullptr)};
  }

  StoreResult<OutcomeCommitResult> record_reconciled_outcome(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& outcome,
      const ReconciliationEvidence& evidence) override {
    std::lock_guard lock{mutex_};
    return commit_outcome_locked(account, request, expected_fence, outcome,
                                 &evidence, TransactionBoundary::recovery_commit,
                                 SqliteStoreFailpoint::recovery_commit_before_commit);
  }

  void commit(const AccountBinding& account, const central::FenceToken& fence,
              NormalizedOrderOutcome outcome, Completion completion) override {
    auto result = [&]() -> StoreResult<OutcomeCommitResult> {
      std::lock_guard lock{mutex_};
      auto request_id = RequestId::parse(outcome.correlation.request_id);
      if (!request_id) {
        return std::unexpected(store_error(
            StoreErrorCode::invalid_record,
            TransactionBoundary::terminal_commit));
      }
      return commit_outcome_locked(
          account,
          RequestKey{outcome.correlation.principal_id, std::move(*request_id)},
          fence, outcome, nullptr, TransactionBoundary::terminal_commit,
          SqliteStoreFailpoint::outcome_before_commit);
    }();
    completion(std::move(result));
  }

  StoreHealth health() const override {
    std::lock_guard lock{mutex_};
    return health_locked();
  }

  StoreHealth health_locked() const {
    std::size_t unresolved = 0;
    if (database_ != nullptr) {
      Statement count{database_, "SELECT count(*) FROM requests WHERE status IN ('submit_armed','uncertain') OR (status='accepted' AND outcome_kind='accepted');"};
      if (count.code() == SQLITE_OK && count.step() == SQLITE_ROW)
        unresolved = static_cast<std::size_t>(sqlite3_column_int64(count.get(), 0));
    }
    return StoreHealth{lock_descriptor_ >= 0, account_binding_valid_, epoch_ledger_valid_,
      schema_valid_, writable_ && !quarantined_,
      installed_epoch_ == 0 ? std::nullopt : std::optional{current_fence_}, unresolved, failure_};
  }

  std::expected<runtime::LeaseGrant, runtime::LeaseError> acquire(
      const AccountBinding& account, runtime::LeaseHolderId holder,
      runtime::HostBootId host_boot, std::uint64_t installed_epoch,
      runtime::LeaseTime now, std::chrono::milliseconds ttl,
      std::chrono::milliseconds quarantine) override {
    std::lock_guard lock{mutex_};
    return acquire_locked(account, holder, host_boot, installed_epoch, now, ttl,
                          quarantine);
  }

  std::expected<runtime::LeaseGrant, runtime::LeaseError> acquire_locked(
      const AccountBinding& account, runtime::LeaseHolderId holder,
      runtime::HostBootId host_boot, std::uint64_t installed_epoch,
      runtime::LeaseTime now, std::chrono::milliseconds ttl,
      std::chrono::milliseconds quarantine) {
    if (!same_account(account, config_.account)) return std::unexpected(runtime::LeaseError::account_mismatch);
    if (installed_epoch != installed_epoch_ || ttl <= std::chrono::milliseconds::zero() ||
        quarantine < std::chrono::milliseconds::zero()) return std::unexpected(runtime::LeaseError::invalid_timing);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return std::unexpected(runtime::LeaseError::unavailable);
    Statement old{database_, "SELECT holder,host_boot,lease_generation,expires_at_ticks,takeover_not_before_ticks,release_reason FROM account_lease WHERE singleton=1;"};
    if (old.code() != SQLITE_OK) return std::unexpected(runtime::LeaseError::unavailable);
    const int step = old.step();
    std::uint64_t generation = 1;
    if (step == SQLITE_ROW) {
      const auto expires = lease_time_from_ticks(sqlite3_column_int64(old.get(), 3));
      const auto takeover = lease_time_from_ticks(sqlite3_column_int64(old.get(), 4));
      if (sqlite3_column_type(old.get(), 5) == SQLITE_NULL && now < expires)
        return std::unexpected(runtime::LeaseError::writer_held);
      if (now < takeover) return std::unexpected(runtime::LeaseError::writer_held);
      generation = static_cast<std::uint64_t>(sqlite3_column_int64(old.get(), 2)) + 1U;
    } else if (step != SQLITE_DONE) return std::unexpected(runtime::LeaseError::unavailable);
    auto fence = allocate_fence(TransactionBoundary::epoch_install);
    if (!fence) return std::unexpected(runtime::LeaseError::unavailable);
    const auto expires = now + ttl;
    const auto takeover = expires + quarantine;
    Statement upsert{database_,
      "INSERT INTO account_lease(singleton,holder,host_boot,fence_epoch,fence_counter,lease_generation,"
      "acquired_at_ticks,renewed_at_ticks,expires_at_ticks,takeover_not_before_ticks,release_reason)"
      " VALUES(1,?,?,?,?,?,?,?,?,?,NULL) ON CONFLICT(singleton) DO UPDATE SET holder=excluded.holder,"
      "host_boot=excluded.host_boot,fence_epoch=excluded.fence_epoch,fence_counter=excluded.fence_counter,"
      "lease_generation=excluded.lease_generation,acquired_at_ticks=excluded.acquired_at_ticks,"
      "renewed_at_ticks=excluded.renewed_at_ticks,expires_at_ticks=excluded.expires_at_ticks,"
      "takeover_not_before_ticks=excluded.takeover_not_before_ticks,release_reason=NULL;"};
    int code = upsert.code();
    if (code == SQLITE_OK) code = upsert.bind_blob(1, holder.bytes);
    if (code == SQLITE_OK) code = upsert.bind_blob(2, host_boot.bytes);
    if (code == SQLITE_OK) code = upsert.bind_u64(3, fence->fence_epoch);
    if (code == SQLITE_OK) code = upsert.bind_u64(4, fence->fence_counter);
    if (code == SQLITE_OK) code = upsert.bind_u64(5, generation);
    if (code == SQLITE_OK) code = upsert.bind_i64(6, lease_ticks(now));
    if (code == SQLITE_OK) code = upsert.bind_i64(7, lease_ticks(now));
    if (code == SQLITE_OK) code = upsert.bind_i64(8, lease_ticks(expires));
    if (code == SQLITE_OK) code = upsert.bind_i64(9, lease_ticks(takeover));
    if (code != SQLITE_OK || upsert.step() != SQLITE_DONE) return std::unexpected(runtime::LeaseError::unavailable);
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::lease_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(runtime::LeaseError::unavailable);
    }
    if (transaction.commit() != SQLITE_OK) return std::unexpected(runtime::LeaseError::unavailable);
    return runtime::LeaseGrant{config_.account, holder, host_boot, *fence, generation,
                               now, now, expires, takeover};
  }

  std::expected<runtime::LeaseGrant, runtime::LeaseError> renew(
      const runtime::LeaseGrant& expected, runtime::LeaseTime now,
      std::chrono::milliseconds ttl) override {
    std::lock_guard lock{mutex_};
    return renew_locked(expected, now, ttl);
  }

  std::expected<runtime::LeaseGrant, runtime::LeaseError> renew_locked(
      const runtime::LeaseGrant& expected, runtime::LeaseTime now,
      std::chrono::milliseconds ttl) {
    if (!same_account(expected.account, config_.account)) return std::unexpected(runtime::LeaseError::account_mismatch);
    if (ttl <= std::chrono::milliseconds::zero() || now >= expected.expires_at)
      return std::unexpected(runtime::LeaseError::expired);
    const auto expires = now + ttl;
    Statement update{database_,
      "UPDATE account_lease SET renewed_at_ticks=?,expires_at_ticks=?,takeover_not_before_ticks=? "
      "WHERE singleton=1 AND holder=? AND host_boot=? AND fence_epoch=? AND fence_counter=? "
      "AND lease_generation=? AND release_reason IS NULL AND expires_at_ticks>? "
      "AND (SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    int code = update.code();
    if (code == SQLITE_OK) code = update.bind_i64(1, lease_ticks(now));
    if (code == SQLITE_OK) code = update.bind_i64(2, lease_ticks(expires));
    if (code == SQLITE_OK) code = update.bind_i64(3, lease_ticks(expires + (expected.takeover_not_before - expected.expires_at)));
    if (code == SQLITE_OK) code = update.bind_blob(4, expected.holder.bytes);
    if (code == SQLITE_OK) code = update.bind_blob(5, expected.host_boot.bytes);
    if (code == SQLITE_OK) code = update.bind_u64(6, expected.token.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(7, expected.token.fence_counter);
    if (code == SQLITE_OK) code = update.bind_u64(8, expected.lease_generation);
    if (code == SQLITE_OK) code = update.bind_i64(9, lease_ticks(now));
    if (code == SQLITE_OK) code = update.bind_u64(10, expected.token.fence_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(runtime::LeaseError::stale_fence);
    auto result = expected;
    result.renewed_at = now;
    result.expires_at = expires;
    result.takeover_not_before = expires + (expected.takeover_not_before - expected.expires_at);
    return result;
  }

  std::expected<void, runtime::LeaseError> release(
      const runtime::LeaseGrant& expected, runtime::LeaseTime now,
      runtime::LeaseReleaseReason reason) override {
    std::lock_guard lock{mutex_};
    return release_locked(expected, now, reason);
  }

  std::expected<void, runtime::LeaseError> release_locked(
      const runtime::LeaseGrant& expected, runtime::LeaseTime now,
      runtime::LeaseReleaseReason reason) {
    if (!same_account(expected.account, config_.account)) return std::unexpected(runtime::LeaseError::account_mismatch);
    Statement update{database_,
      "UPDATE account_lease SET release_reason=?,renewed_at_ticks=? WHERE singleton=1 AND holder=? "
      "AND host_boot=? AND fence_epoch=? AND fence_counter=? AND lease_generation=? "
      "AND release_reason IS NULL AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    int code = update.code();
    if (code == SQLITE_OK) code = update.bind_int(1, static_cast<int>(reason));
    if (code == SQLITE_OK) code = update.bind_i64(2, lease_ticks(now));
    if (code == SQLITE_OK) code = update.bind_blob(3, expected.holder.bytes);
    if (code == SQLITE_OK) code = update.bind_blob(4, expected.host_boot.bytes);
    if (code == SQLITE_OK) code = update.bind_u64(5, expected.token.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(6, expected.token.fence_counter);
    if (code == SQLITE_OK) code = update.bind_u64(7, expected.lease_generation);
    if (code == SQLITE_OK) code = update.bind_u64(8, expected.token.fence_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(runtime::LeaseError::stale_fence);
    return {};
  }

  std::expected<runtime::LeaseStatus, runtime::LeaseError> inspect(
      const AccountBinding& account) const override {
    std::lock_guard lock{mutex_};
    return inspect_locked(account);
  }

  std::expected<runtime::LeaseStatus, runtime::LeaseError> inspect_locked(
      const AccountBinding& account) const {
    if (!same_account(account, config_.account)) return std::unexpected(runtime::LeaseError::account_mismatch);
    Statement row{database_,
      "SELECT holder,host_boot,fence_epoch,fence_counter,lease_generation,acquired_at_ticks,"
      "renewed_at_ticks,expires_at_ticks,takeover_not_before_ticks,release_reason FROM account_lease WHERE singleton=1;"};
    if (row.code() != SQLITE_OK) return std::unexpected(runtime::LeaseError::unavailable);
    const int code = row.step();
    if (code == SQLITE_DONE) return runtime::LeaseStatus{std::nullopt, std::nullopt, current_fence_};
    if (code != SQLITE_ROW || sqlite3_column_bytes(row.get(), 0) != 16 || sqlite3_column_bytes(row.get(), 1) != 16)
      return std::unexpected(runtime::LeaseError::invalid_record);
    runtime::LeaseHolderId holder{};
    runtime::HostBootId boot{};
    std::memcpy(holder.bytes.data(), sqlite3_column_blob(row.get(), 0), holder.bytes.size());
    std::memcpy(boot.bytes.data(), sqlite3_column_blob(row.get(), 1), boot.bytes.size());
    runtime::LeaseGrant grant{config_.account, holder, boot,
      central::FenceToken{static_cast<std::uint64_t>(sqlite3_column_int64(row.get(), 2)),
                          static_cast<std::uint64_t>(sqlite3_column_int64(row.get(), 3))},
      static_cast<std::uint64_t>(sqlite3_column_int64(row.get(), 4)),
      lease_time_from_ticks(sqlite3_column_int64(row.get(), 5)),
      lease_time_from_ticks(sqlite3_column_int64(row.get(), 6)),
      lease_time_from_ticks(sqlite3_column_int64(row.get(), 7)),
      lease_time_from_ticks(sqlite3_column_int64(row.get(), 8))};
    std::optional<runtime::LeaseReleaseReason> reason;
    if (sqlite3_column_type(row.get(), 9) != SQLITE_NULL) {
      const int raw = sqlite3_column_int(row.get(), 9);
      if (raw < 0 || raw > static_cast<int>(runtime::LeaseReleaseReason::dependency_lost))
        return std::unexpected(runtime::LeaseError::invalid_record);
      reason = static_cast<runtime::LeaseReleaseReason>(raw);
    }
    return runtime::LeaseStatus{grant, reason, current_fence_};
  }

  std::expected<runtime::AuditDurableReceipt, runtime::AuditSinkError> transact(
      const runtime::AuditEvent& event,
      runtime::AuditStateMutation& mutation) override {
    std::lock_guard lock{mutex_};
    if (!same_account(event.account, config_.account) || quarantined_ || !writable_)
      return std::unexpected(runtime::AuditSinkError::rejected);
    if (event.fence && (event.fence->fence_epoch != installed_epoch_ ||
                        event.fence->fence_counter > current_fence_.fence_counter))
      return std::unexpected(runtime::AuditSinkError::rejected);
    const auto timestamp = now_ms();
    auto encoded = runtime::encode_audit_event(event, timestamp);
    if (!encoded) return std::unexpected(runtime::AuditSinkError::rejected);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return std::unexpected(runtime::AuditSinkError::unavailable);
    FenceRollbackGuard fence_rollback{current_fence_};
    AuditContext context{*this};
    if (auto changed = mutation.apply(context); !changed) return std::unexpected(changed.error());
    Statement head{database_, "SELECT sequence,record_hash FROM audit_chain WHERE singleton=1;"};
    if (head.code() != SQLITE_OK || head.step() != SQLITE_ROW || sqlite3_column_bytes(head.get(), 1) != 32)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    const auto sequence = static_cast<std::uint64_t>(sqlite3_column_int64(head.get(), 0)) + 1U;
    Sha256Digest previous = digest_from_blob(sqlite3_column_blob(head.get(), 1), 32);
    auto hash = runtime::compute_audit_record_hash(sequence, timestamp, previous, event);
    if (!hash) return std::unexpected(runtime::AuditSinkError::rejected);
    Statement insert{database_, "INSERT INTO audit_records(audit_sequence,occurred_at_ms,previous_record_hash,record_hash,encoded_event) VALUES(?,?,?,?,?);"};
    int code = insert.code();
    if (code == SQLITE_OK) code = insert.bind_u64(1, sequence);
    if (code == SQLITE_OK) code = insert.bind_i64(2, timestamp);
    if (code == SQLITE_OK) code = insert.bind_blob(3, previous.bytes());
    if (code == SQLITE_OK) code = insert.bind_blob(4, hash->bytes());
    if (code == SQLITE_OK) code = insert.bind_text(5, *encoded);
    if (code != SQLITE_OK || insert.step() != SQLITE_DONE)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    Statement update{database_, "UPDATE audit_chain SET sequence=?,record_hash=? WHERE singleton=1 AND sequence=? AND record_hash=?;"};
    code = update.code();
    if (code == SQLITE_OK) code = update.bind_u64(1, sequence);
    if (code == SQLITE_OK) code = update.bind_blob(2, hash->bytes());
    if (code == SQLITE_OK) code = update.bind_u64(3, sequence - 1U);
    if (code == SQLITE_OK) code = update.bind_blob(4, previous.bytes());
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::audit_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(runtime::AuditSinkError::unavailable);
    }
    if (transaction.commit() != SQLITE_OK) return std::unexpected(runtime::AuditSinkError::unavailable);
    fence_rollback.commit();
    return runtime::AuditDurableReceipt{sequence, timestamp, previous, *hash};
  }

  std::expected<runtime::RecoveryBatchReceipt, runtime::AuditSinkError>
  transact_recovery(
      const runtime::RecoveryCheckpointWrite& recovery,
      std::span<const runtime::AuditEvent> events) override {
    std::lock_guard lock{mutex_};
    if (!same_account(recovery.account, config_.account) || quarantined_ ||
        !writable_ || recovery.full_fence != current_fence_ ||
        events.size() !=
            recovery.outcomes.size() + recovery.ambiguities.size()) {
      return std::unexpected(runtime::AuditSinkError::rejected);
    }
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    FenceRollbackGuard fence_rollback{current_fence_};
    int code = sqlite3_exec(database_, "DELETE FROM recovery_baseline;",
                            nullptr, nullptr, nullptr);
    if (code != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    for (const auto& record : recovery.baseline) {
      Statement insert{
          database_,
          "INSERT INTO recovery_baseline(principal_id,request_id,fence_epoch,"
          "fence_counter,snapshot_generation) VALUES(?,?,?,?,?);"};
      code = insert.code();
      if (code == SQLITE_OK)
        code = insert.bind_text(1, record.request.principal_id.value());
      if (code == SQLITE_OK)
        code = insert.bind_text(2, record.request.request_id.value());
      if (code == SQLITE_OK)
        code = insert.bind_u64(3, record.fence.fence_epoch);
      if (code == SQLITE_OK)
        code = insert.bind_u64(4, record.fence.fence_counter);
      if (code == SQLITE_OK)
        code = insert.bind_u64(5, recovery.snapshot_generation);
      if (code != SQLITE_OK || insert.step() != SQLITE_DONE)
        return std::unexpected(runtime::AuditSinkError::unavailable);
    }

    runtime::RecoveryBatchReceipt result;
    result.outcomes.reserve(recovery.outcomes.size());
    for (const auto& item : recovery.outcomes) {
      auto committed = commit_outcome_locked(
          recovery.account, item.request, item.expected_fence, item.outcome,
          &item.evidence, TransactionBoundary::recovery_commit,
          SqliteStoreFailpoint::recovery_commit_before_commit);
      if (!committed) {
        return std::unexpected(
            committed.error().code == StoreErrorCode::busy ||
                    committed.error().code == StoreErrorCode::io ||
                    committed.error().code == StoreErrorCode::unavailable
                ? runtime::AuditSinkError::unavailable
                : runtime::AuditSinkError::rejected);
      }
      Statement outbox{
          database_,
          "INSERT OR IGNORE INTO recovery_projection_outbox("
          "durable_sequence,principal_id,request_id) VALUES(?,?,?);"};
      code = outbox.code();
      if (code == SQLITE_OK)
        code = outbox.bind_u64(1, committed->outcome.durable_sequence);
      if (code == SQLITE_OK)
        code = outbox.bind_text(2, item.request.principal_id.value());
      if (code == SQLITE_OK)
        code = outbox.bind_text(3, item.request.request_id.value());
      if (code != SQLITE_OK || outbox.step() != SQLITE_DONE)
        return std::unexpected(runtime::AuditSinkError::unavailable);
      result.outcomes.push_back(std::move(committed->outcome));
    }

    for (const auto& item : recovery.ambiguities) {
      Statement update{
          database_,
          "UPDATE requests SET next_reconcile_at_ms=?,"
          "reconcile_claim_until_ms=NULL,reconcile_owner_fence_epoch=NULL,"
          "reconcile_owner_fence_counter=NULL,updated_at_ms=? "
          "WHERE principal_id=? AND request_id=? AND fence_epoch=? AND "
          "fence_counter=? AND status IN ('submit_armed','uncertain','accepted');"};
      code = update.code();
      if (code == SQLITE_OK)
        code = update.bind_i64(1, item.next_reconcile_at_ms);
      if (code == SQLITE_OK) code = update.bind_i64(2, now_ms());
      if (code == SQLITE_OK)
        code = update.bind_text(3, item.request.principal_id.value());
      if (code == SQLITE_OK)
        code = update.bind_text(4, item.request.request_id.value());
      if (code == SQLITE_OK)
        code = update.bind_u64(5, item.expected_fence.fence_epoch);
      if (code == SQLITE_OK)
        code = update.bind_u64(6, item.expected_fence.fence_counter);
      if (code != SQLITE_OK || update.step() != SQLITE_DONE ||
          sqlite3_changes(database_) != 1) {
        return std::unexpected(runtime::AuditSinkError::rejected);
      }
      Statement ambiguity{
          database_,
          "INSERT INTO recovery_ambiguities("
          "principal_id,request_id,owner_fence_epoch,owner_fence_counter,"
          "next_reconcile_at_ms,evidence_source,evidence_observed_at_ms,"
          "evidence_hash) VALUES(?,?,?,?,?,?,?,?) "
          "ON CONFLICT(principal_id,request_id) DO UPDATE SET "
          "owner_fence_epoch=excluded.owner_fence_epoch,"
          "owner_fence_counter=excluded.owner_fence_counter,"
          "next_reconcile_at_ms=excluded.next_reconcile_at_ms,"
          "evidence_source=excluded.evidence_source,"
          "evidence_observed_at_ms=excluded.evidence_observed_at_ms,"
          "evidence_hash=excluded.evidence_hash;"};
      code = ambiguity.code();
      if (code == SQLITE_OK)
        code = ambiguity.bind_text(1, item.request.principal_id.value());
      if (code == SQLITE_OK)
        code = ambiguity.bind_text(2, item.request.request_id.value());
      if (code == SQLITE_OK)
        code = ambiguity.bind_u64(3, item.expected_fence.fence_epoch);
      if (code == SQLITE_OK)
        code = ambiguity.bind_u64(4, item.expected_fence.fence_counter);
      if (code == SQLITE_OK)
        code = ambiguity.bind_i64(5, item.next_reconcile_at_ms);
      if (code == SQLITE_OK)
        code = item.evidence
                   ? ambiguity.bind_int(
                         6, static_cast<int>(item.evidence->source))
                   : ambiguity.bind_null(6);
      if (code == SQLITE_OK)
        code = item.evidence
                   ? ambiguity.bind_i64(7, item.evidence->observed_at_ms)
                   : ambiguity.bind_null(7);
      if (code == SQLITE_OK)
        code = item.evidence
                   ? ambiguity.bind_blob(8,
                                         item.evidence->evidence_hash.bytes())
                   : ambiguity.bind_null(8);
      if (code != SQLITE_OK || ambiguity.step() != SQLITE_DONE)
        return std::unexpected(runtime::AuditSinkError::unavailable);
    }

    Statement checkpoint{
        database_,
        "INSERT INTO recovery_checkpoint("
        "singleton,fence_epoch,fence_counter,lifecycle_generation,"
        "transport_generation,snapshot_generation,exchange_watermark,"
        "fetched_at_ticks,reconciliation_complete,"
        "projection_durable_sequence,committed_at_ms)"
        " VALUES(1,?,?,?,?,?,?,?,?,0,?) "
        "ON CONFLICT(singleton) DO UPDATE SET "
        "fence_epoch=excluded.fence_epoch,fence_counter=excluded.fence_counter,"
        "lifecycle_generation=excluded.lifecycle_generation,"
        "transport_generation=excluded.transport_generation,"
        "snapshot_generation=excluded.snapshot_generation,"
        "exchange_watermark=excluded.exchange_watermark,"
        "fetched_at_ticks=excluded.fetched_at_ticks,"
        "reconciliation_complete=excluded.reconciliation_complete,"
        "projection_durable_sequence=0,committed_at_ms=excluded.committed_at_ms;"};
    code = checkpoint.code();
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(1, recovery.full_fence.fence_epoch);
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(2, recovery.full_fence.fence_counter);
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(3, recovery.lifecycle_generation);
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(4, recovery.transport_generation);
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(5, recovery.snapshot_generation);
    if (code == SQLITE_OK)
      code = recovery.exchange_watermark
                 ? checkpoint.bind_u64(6, *recovery.exchange_watermark)
                 : checkpoint.bind_null(6);
    if (code == SQLITE_OK)
      code = checkpoint.bind_i64(
          7, std::chrono::duration_cast<std::chrono::nanoseconds>(
                 recovery.fetched_at.time_since_epoch())
                 .count());
    if (code == SQLITE_OK)
      code = checkpoint.bind_int(8, recovery.reconciliation_complete ? 1 : 0);
    if (code == SQLITE_OK) code = checkpoint.bind_i64(9, now_ms());
    if (code != SQLITE_OK || checkpoint.step() != SQLITE_DONE)
      return std::unexpected(runtime::AuditSinkError::unavailable);

    Statement head{database_,
                   "SELECT sequence,record_hash FROM audit_chain "
                   "WHERE singleton=1;"};
    if (head.code() != SQLITE_OK || head.step() != SQLITE_ROW ||
        sqlite3_column_bytes(head.get(), 1) != 32)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    std::uint64_t sequence =
        static_cast<std::uint64_t>(sqlite3_column_int64(head.get(), 0));
    Sha256Digest previous =
        digest_from_blob(sqlite3_column_blob(head.get(), 1), 32);
    for (const auto& event : events) {
      const auto timestamp = now_ms();
      auto encoded = runtime::encode_audit_event(event, timestamp);
      auto hash = runtime::compute_audit_record_hash(
          sequence + 1U, timestamp, previous, event);
      if (!encoded || !hash)
        return std::unexpected(runtime::AuditSinkError::rejected);
      Statement insert{
          database_,
          "INSERT INTO audit_records(audit_sequence,occurred_at_ms,"
          "previous_record_hash,record_hash,encoded_event) VALUES(?,?,?,?,?);"};
      code = insert.code();
      if (code == SQLITE_OK) code = insert.bind_u64(1, sequence + 1U);
      if (code == SQLITE_OK) code = insert.bind_i64(2, timestamp);
      if (code == SQLITE_OK) code = insert.bind_blob(3, previous.bytes());
      if (code == SQLITE_OK) code = insert.bind_blob(4, hash->bytes());
      if (code == SQLITE_OK) code = insert.bind_text(5, *encoded);
      if (code != SQLITE_OK || insert.step() != SQLITE_DONE)
        return std::unexpected(runtime::AuditSinkError::unavailable);
      result.audit_receipts.push_back(
          {sequence + 1U, timestamp, previous, *hash});
      ++sequence;
      previous = *hash;
    }
    Statement update_head{
        database_,
        "UPDATE audit_chain SET sequence=?,record_hash=? WHERE singleton=1;"};
    code = update_head.code();
    if (code == SQLITE_OK) code = update_head.bind_u64(1, sequence);
    if (code == SQLITE_OK) code = update_head.bind_blob(2, previous.bytes());
    if (code != SQLITE_OK || update_head.step() != SQLITE_DONE)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    if (auto fault =
            consume_failpoint(SqliteStoreFailpoint::recovery_commit_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(runtime::AuditSinkError::unavailable);
    }
    if (transaction.commit() != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    fence_rollback.commit();
    return result;
  }

  std::expected<runtime::PendingRecoveryProjection, runtime::AuditSinkError>
  pending_recovery_projection(const AccountBinding& account) override {
    std::lock_guard lock{mutex_};
    if (!same_account(account, config_.account) || quarantined_ || !writable_)
      return std::unexpected(runtime::AuditSinkError::rejected);
    Statement checkpoint{
        database_,
        "SELECT fence_epoch,fence_counter,snapshot_generation FROM "
        "recovery_checkpoint WHERE singleton=1;"};
    const int step = checkpoint.step();
    if (checkpoint.code() != SQLITE_OK ||
        (step != SQLITE_ROW && step != SQLITE_DONE))
      return std::unexpected(runtime::AuditSinkError::unavailable);
    runtime::PendingRecoveryProjection result{};
    if (step == SQLITE_DONE) return result;
    result.checkpoint_fence = {
        static_cast<std::uint64_t>(sqlite3_column_int64(checkpoint.get(), 0)),
        static_cast<std::uint64_t>(sqlite3_column_int64(checkpoint.get(), 1))};
    result.snapshot_generation =
        static_cast<std::uint64_t>(sqlite3_column_int64(checkpoint.get(), 2));
    Statement rows{
        database_,
        "SELECT principal_id,request_id FROM recovery_projection_outbox "
        "ORDER BY durable_sequence;"};
    if (rows.code() != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    int row_code;
    while ((row_code = rows.step()) == SQLITE_ROW) {
      RequestKey key{
          parse_principal(text_column(rows.get(), 0)),
          parse_identifier<RequestId>(text_column(rows.get(), 1))};
      int load_code{};
      auto request = load_request(database_, key, &load_code);
      if (!request || load_code != SQLITE_OK || !request->outcome)
        return std::unexpected(runtime::AuditSinkError::unavailable);
      result.outcomes.push_back(*request->outcome);
    }
    if (row_code != SQLITE_DONE)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    return result;
  }

  std::expected<void, runtime::AuditSinkError>
  acknowledge_recovery_projection(
      const AccountBinding& account, const central::FenceToken& fence,
      std::uint64_t snapshot_generation,
      std::uint64_t durable_sequence) override {
    std::lock_guard lock{mutex_};
    if (!same_account(account, config_.account) || quarantined_ || !writable_)
      return std::unexpected(runtime::AuditSinkError::rejected);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    Statement checkpoint{
        database_,
        "UPDATE recovery_checkpoint SET projection_durable_sequence=? "
        "WHERE singleton=1 AND fence_epoch=? AND fence_counter=? AND "
        "snapshot_generation=?;"};
    int code = checkpoint.code();
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(1, durable_sequence);
    if (code == SQLITE_OK) code = checkpoint.bind_u64(2, fence.fence_epoch);
    if (code == SQLITE_OK) code = checkpoint.bind_u64(3, fence.fence_counter);
    if (code == SQLITE_OK)
      code = checkpoint.bind_u64(4, snapshot_generation);
    if (code != SQLITE_OK || checkpoint.step() != SQLITE_DONE ||
        sqlite3_changes(database_) != 1)
      return std::unexpected(runtime::AuditSinkError::rejected);
    Statement erase{
        database_,
        "DELETE FROM recovery_projection_outbox WHERE durable_sequence<=?;"};
    code = erase.code();
    if (code == SQLITE_OK) code = erase.bind_u64(1, durable_sequence);
    if (code != SQLITE_OK || erase.step() != SQLITE_DONE)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    if (transaction.commit() != SQLITE_OK)
      return std::unexpected(runtime::AuditSinkError::unavailable);
    return {};
  }

  StoreResult<void> recover_armed_rows() {
    std::lock_guard lock{mutex_};
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(store_error(map_sqlite_error(transaction.code()), TransactionBoundary::recovery_claim));
    Statement rows{database_,
      "SELECT principal_id,request_id FROM requests WHERE "
      "status IN ('submit_armed','uncertain') OR "
      "(status='accepted' AND outcome_kind='accepted') "
      "ORDER BY principal_id,request_id;"};
    if (rows.code() != SQLITE_OK) return std::unexpected(store_error(map_sqlite_error(rows.code()), TransactionBoundary::recovery_claim));
    std::vector<std::pair<std::string, std::string>> keys;
    int code;
    while ((code = rows.step()) == SQLITE_ROW)
      keys.emplace_back(text_column(rows.get(), 0), text_column(rows.get(), 1));
    if (code != SQLITE_DONE) return std::unexpected(store_error(map_sqlite_error(code), TransactionBoundary::recovery_claim));
    for (const auto& [principal, request] : keys) {
      auto fence = allocate_fence(TransactionBoundary::recovery_claim);
      if (!fence) return std::unexpected(fence.error());
      Statement update{database_,
        "UPDATE requests SET status=CASE WHEN status='submit_armed' "
        "THEN 'uncertain' ELSE status END,fence_epoch=?,fence_counter=?,"
        "next_reconcile_at_ms=?,reconcile_claim_until_ms=NULL,updated_at_ms=? "
        "WHERE principal_id=? AND request_id=? AND "
        "(status IN ('submit_armed','uncertain') OR "
        "(status='accepted' AND outcome_kind='accepted'));"};
      code = update.code();
      if (code == SQLITE_OK) code = update.bind_u64(1, fence->fence_epoch);
      if (code == SQLITE_OK) code = update.bind_u64(2, fence->fence_counter);
      if (code == SQLITE_OK) code = update.bind_i64(3, now_ms());
      if (code == SQLITE_OK) code = update.bind_i64(4, now_ms());
      if (code == SQLITE_OK) code = update.bind_text(5, principal);
      if (code == SQLITE_OK) code = update.bind_text(6, request);
      if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
        return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), TransactionBoundary::recovery_claim));
      Statement order{database_,
        "UPDATE client_orders SET status='uncertain',updated_at_ms=? WHERE "
        "(last_request_principal_id,last_request_id)=(?,?) AND status='submit_armed';"};
      code = order.code();
      if (code == SQLITE_OK) code = order.bind_i64(1, now_ms());
      if (code == SQLITE_OK) code = order.bind_text(2, principal);
      if (code == SQLITE_OK) code = order.bind_text(3, request);
      if (code != SQLITE_OK || order.step() != SQLITE_DONE)
        return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), TransactionBoundary::recovery_claim));
      Statement risk{database_,
        "UPDATE risk_reservations SET disposition='submission_unknown',updated_at_ms=? "
        "WHERE principal_id=? AND request_id=? AND disposition='reserved';"};
      code = risk.code();
      if (code == SQLITE_OK) code = risk.bind_i64(1, now_ms());
      if (code == SQLITE_OK) code = risk.bind_text(2, principal);
      if (code == SQLITE_OK) code = risk.bind_text(3, request);
      if (code != SQLITE_OK || risk.step() != SQLITE_DONE)
        return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), TransactionBoundary::recovery_claim));
    }
    if (transaction.commit() != SQLITE_OK)
      return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), TransactionBoundary::recovery_claim));
    return {};
  }

  std::expected<risk::RiskStateView, risk::SnapshotError> read(
      std::string_view account, const central::PrincipalId&,
      std::span<const std::int64_t> assets) const override {
    if (!config_.account_risk_snapshot || !config_.market_risk_snapshot)
      return std::unexpected(risk::SnapshotError::unavailable);
    auto account_snapshot = config_.account_risk_snapshot(account);
    if (!account_snapshot) return std::unexpected(account_snapshot.error());
    auto market_snapshot = config_.market_risk_snapshot(assets);
    if (!market_snapshot) return std::unexpected(market_snapshot.error());
    if ((*account_snapshot)->account != account ||
        !(*account_snapshot)->coverage.complete())
      return std::unexpected(risk::SnapshotError::account_unavailable);

    try {
      std::lock_guard lock{mutex_};
      Statement meta{database_,
                     "SELECT generation,policy_epoch FROM risk_ledger_meta "
                     "WHERE singleton=1;"};
      if (meta.code() != SQLITE_OK || meta.step() != SQLITE_ROW)
        return std::unexpected(risk::SnapshotError::unavailable);
      auto ledger = std::make_shared<risk::DurableRiskLedgerSnapshot>();
      ledger->generation =
          static_cast<risk::Revision>(sqlite3_column_int64(meta.get(), 0));
      ledger->policy_epoch =
          static_cast<risk::PolicyEpoch>(sqlite3_column_int64(meta.get(), 1));
      ledger->fence = current_fence_;
      ledger->initial_reconciliation_complete = true;

      Statement rows{database_,
          "SELECT r.reservation_id,r.principal_id,c.client_order_id,"
          "r.disposition,d.asset,d.worst_case_sign,d.worst_case_magnitude,"
          "d.reserved_reference_notional,d.open_order_count,"
          "d.released_reference_notional,d.released_open_order_count,"
          "d.reduce_only FROM risk_reservations r "
          "JOIN requests q ON (q.principal_id,q.request_id)="
          "(r.principal_id,r.request_id) "
          "JOIN client_orders c ON (c.last_request_principal_id,"
          "c.last_request_id)=(r.principal_id,r.request_id) "
          "LEFT JOIN risk_reservation_deltas d "
          "ON d.reservation_id=r.reservation_id "
          "ORDER BY r.reservation_id,d.asset;"};
      if (rows.code() != SQLITE_OK)
        return std::unexpected(risk::SnapshotError::unavailable);
      std::string prior;
      risk::DurableRiskReservationState* current = nullptr;
      int code = SQLITE_OK;
      while ((code = rows.step()) == SQLITE_ROW) {
        const std::string reservation_text{text_column(rows.get(), 0)};
        if (reservation_text != prior) {
          auto reservation = RiskReservationId::parse(reservation_text);
          auto principal =
              central::PrincipalId::parse(text_column(rows.get(), 1));
          auto client = ClientOrderId::parse(text_column(rows.get(), 2));
          const auto disposition =
              parse_risk_disposition(text_column(rows.get(), 3));
          if (!reservation || !principal || !client || !disposition)
            return std::unexpected(risk::SnapshotError::internal);
          ledger->reservations.push_back(
              {std::move(*reservation), std::move(*principal),
               std::move(*client), *disposition,
               (*account_snapshot)->exchange_watermark, {}});
          current = &ledger->reservations.back();
          prior = reservation_text;
        }
        if (sqlite3_column_type(rows.get(), 4) == SQLITE_NULL) {
          if (current && risk::retains_risk_exposure(current->disposition))
            return std::unexpected(risk::SnapshotError::internal);
          continue;
        }
        risk::Decimal18 magnitude;
        magnitude.units =
            risk::DecimalUnits{text_column(rows.get(), 6)};
        auto quantity = risk::SignedDecimal18::from_sign_and_magnitude(
            static_cast<risk::DecimalSign>(
                sqlite3_column_int(rows.get(), 5)),
            magnitude);
        if (!quantity)
          return std::unexpected(risk::SnapshotError::internal);
        risk::RiskDelta delta{
            .asset = sqlite3_column_int64(rows.get(), 4),
            .worst_case_quantity = *quantity,
            .reserved_reference_notional =
                risk::NotionalUnits{text_column(rows.get(), 7)},
            .open_order_count = static_cast<std::uint32_t>(
                sqlite3_column_int64(rows.get(), 8)),
            .released_reference_notional =
                risk::NotionalUnits{text_column(rows.get(), 9)},
            .released_open_order_count = static_cast<std::uint32_t>(
                sqlite3_column_int64(rows.get(), 10))};
        current->deltas.push_back(
            {std::move(delta), sqlite3_column_int(rows.get(), 11) != 0});
        if (risk::retains_risk_exposure(current->disposition)) {
          ledger->global_total.open_order_count += delta.open_order_count;
          ledger->global_total.reserved_reference_notional +=
              delta.reserved_reference_notional;
          ledger->global_total.gross_reference_exposure +=
              delta.reserved_reference_notional;
        }
      }
      if (code != SQLITE_DONE)
        return std::unexpected(risk::SnapshotError::unavailable);
      return risk::RiskStateView{std::move(*account_snapshot),
                                 std::move(*market_snapshot),
                                 std::move(ledger)};
    } catch (...) {
      return std::unexpected(risk::SnapshotError::internal);
    }
  }

  std::expected<risk::RiskPermit, risk::RiskStateTransactionError>
  compare_and_reserve(
      const risk::RiskContext& context, risk::PolicyEpoch policy_epoch,
      risk::Revision expected_account, risk::Revision expected_market,
      risk::Revision expected_ledger, std::span<const risk::RiskDelta> deltas,
      const risk::RiskDecisionRecord& allow_record,
      risk::RiskAuditSink& audit) override {
    if (&audit != static_cast<risk::RiskAuditSink*>(this)) {
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::audit_unavailable, std::nullopt});
    }
    const std::array<std::int64_t, 0> no_assets{};
    auto view = read(context.account, context.principal_id, no_assets);
    // Cancel reservations intentionally pass empty deltas and revision 0
    // ("ignore freshness"). Place/amend still require exact CAS revisions.
    const bool cancel_reservation = deltas.empty();
    if (!view || view->ledger->fence != current_fence_ ||
        (!cancel_reservation &&
         (view->account->snapshot_generation != expected_account ||
          view->market->generation != expected_market ||
          view->ledger->generation != expected_ledger))) {
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::state_conflict, std::nullopt});
    }
    if (allow_record.principal_id != context.principal_id ||
        allow_record.request_id != context.request_id ||
        allow_record.client_order_id != context.client_order_id ||
        allow_record.account != context.account ||
        allow_record.policy_epoch != policy_epoch) {
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::internal, std::nullopt});
    }
    const risk::Revision cas_ledger =
        cancel_reservation ? view->ledger->generation : expected_ledger;

    const std::string reservation_text =
        "risk-" + ledger_checksum(std::string{context.principal_id.value()} +
                                  ":" +
                                  std::string{context.request_id.value()});
    auto reservation = RiskReservationId::parse(reservation_text);
    if (!reservation)
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::internal, std::nullopt});
    risk::RiskDecisionRecord audited = allow_record;
    audited.reservation_id = *reservation;

    std::lock_guard lock{mutex_};
    if (!writable_ || quarantined_ || database_ == nullptr)
      return std::unexpected(risk_transaction_store_error(
          failure_.value_or(StoreErrorCode::unavailable),
          TransactionBoundary::risk));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(risk_transaction_store_error(
          StoreErrorCode::busy, TransactionBoundary::risk));
    Statement meta{database_,
        "SELECT generation FROM risk_ledger_meta WHERE singleton=1;"};
    if (meta.code() != SQLITE_OK || meta.step() != SQLITE_ROW ||
        static_cast<risk::Revision>(
            sqlite3_column_int64(meta.get(), 0)) != cas_ledger) {
      std::cerr << "risk-reserve deny meta_cas cas_ledger=" << cas_ledger
                << '\n';
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::state_conflict,
          StoreError{StoreErrorCode::stale_fence,
                     TransactionBoundary::risk}});
    }
    Statement request{database_,
        "SELECT fence_epoch,fence_counter,status FROM requests "
        "WHERE principal_id=? AND request_id=?;"};
    int code = request.code();
    if (code == SQLITE_OK)
      code = request.bind_text(1, context.principal_id.value());
    if (code == SQLITE_OK)
      code = request.bind_text(2, context.request_id.value());
    if (code != SQLITE_OK || request.step() != SQLITE_ROW ||
        static_cast<std::uint64_t>(
            sqlite3_column_int64(request.get(), 0)) !=
            current_fence_.fence_epoch ||
        static_cast<std::uint64_t>(
            sqlite3_column_int64(request.get(), 1)) !=
            current_fence_.fence_counter ||
        text_column(request.get(), 2) != "reserved") {
      std::cerr << "risk-reserve deny request_status\n";
      return std::unexpected(risk::RiskStateTransactionError{
          risk::ReservationError::state_conflict,
          StoreError{StoreErrorCode::stale_fence,
                     TransactionBoundary::risk}});
    }
    if (auto recorded = append_risk_audit_locked(audited); !recorded) {
      std::cerr << "risk-reserve deny audit_append\n";
      return std::unexpected(risk::RiskStateTransactionError{
          recorded.error() == risk::AuditError::unavailable
              ? risk::ReservationError::audit_unavailable
              : risk::ReservationError::internal,
          std::nullopt});
    }

    Statement insert{database_,
        "INSERT INTO risk_reservations(reservation_id,principal_id,"
        "request_id,policy_epoch,snapshot_version,disposition,created_at_ms,"
        "updated_at_ms) VALUES(?,?,?,?,?,'reserved',?,?);"};
    code = insert.code();
    if (code == SQLITE_OK) code = insert.bind_text(1, reservation_text);
    if (code == SQLITE_OK)
      code = insert.bind_text(2, context.principal_id.value());
    if (code == SQLITE_OK)
      code = insert.bind_text(3, context.request_id.value());
    if (code == SQLITE_OK) code = insert.bind_u64(4, policy_epoch);
    if (code == SQLITE_OK) code = insert.bind_u64(5, cas_ledger);
    if (code == SQLITE_OK) code = insert.bind_i64(6, now_ms());
    if (code == SQLITE_OK) code = insert.bind_i64(7, now_ms());
    if (code != SQLITE_OK || insert.step() != SQLITE_DONE) {
      std::cerr << "risk-reserve deny insert_reservation sql="
                << sqlite3_errcode(database_) << '\n';
      return std::unexpected(risk_transaction_sql_error(
          sqlite3_errcode(database_), TransactionBoundary::risk));
    }
      Statement insert_delta{database_,
          "INSERT INTO risk_reservation_deltas(reservation_id,asset,"
          "worst_case_sign,worst_case_magnitude,"
          "reserved_reference_notional,open_order_count,"
          "released_reference_notional,released_open_order_count,"
          "reduce_only) VALUES(?,?,?,?,?,?,?,?,0);"};
      code = insert_delta.code();
      if (code == SQLITE_OK)
        code = insert_delta.bind_text(1, reservation_text);
      if (code == SQLITE_OK) code = insert_delta.bind_i64(2, delta.asset);
      if (code == SQLITE_OK)
        code = insert_delta.bind_i64(
            3, static_cast<std::int64_t>(delta.worst_case_quantity.sign()));
      if (code == SQLITE_OK)
        code = insert_delta.bind_text(
            4, delta.worst_case_quantity.magnitude().units.convert_to<std::string>());
      if (code == SQLITE_OK)
        code = insert_delta.bind_text(
            5, delta.reserved_reference_notional.convert_to<std::string>());
      if (code == SQLITE_OK)
        code = insert_delta.bind_i64(6, delta.open_order_count);
      if (code == SQLITE_OK)
        code = insert_delta.bind_text(
            7, delta.released_reference_notional.convert_to<std::string>());
      if (code == SQLITE_OK)
        code = insert_delta.bind_i64(8, delta.released_open_order_count);
      if (code != SQLITE_OK || insert_delta.step() != SQLITE_DONE)
        return std::unexpected(risk_transaction_sql_error(
            sqlite3_errcode(database_), TransactionBoundary::risk));
    }
    Statement advance{database_,
        "UPDATE risk_ledger_meta SET generation=generation+1,"
        "policy_epoch=? WHERE singleton=1 AND generation=?;"};
    code = advance.code();
    if (code == SQLITE_OK) code = advance.bind_u64(1, policy_epoch);
    if (code == SQLITE_OK) code = advance.bind_u64(2, cas_ledger);
    if (code != SQLITE_OK || advance.step() != SQLITE_DONE ||
        sqlite3_changes(database_) != 1)
      return std::unexpected(risk_transaction_sql_error(
          sqlite3_errcode(database_), TransactionBoundary::risk));
    if (auto fault =
            consume_failpoint(SqliteStoreFailpoint::audit_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(risk_transaction_store_error(
          *fault, TransactionBoundary::risk));
    }
    if (auto fault =
            consume_failpoint(SqliteStoreFailpoint::risk_before_commit)) {
      mark_failed(*fault);
      return std::unexpected(risk_transaction_store_error(
          *fault, TransactionBoundary::risk));
    }
    if (transaction.commit() != SQLITE_OK) {
      mark_failed(map_sqlite_error(sqlite3_errcode(database_)));
      return std::unexpected(risk_transaction_sql_error(
          sqlite3_errcode(database_), TransactionBoundary::risk));
    }
    return risk::RiskPermit{std::move(*reservation), policy_epoch,
                            cas_ledger + 1U,
                            std::vector<risk::RiskDelta>{deltas.begin(),
                                                         deltas.end()}};
  }

  std::expected<void, risk::RiskStateTransactionError> apply_outcome(
      const RiskReservationId& reservation_id,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& outcome) override {
    std::lock_guard lock{mutex_};
    if (expected_fence != current_fence_)
      return std::unexpected(risk_transaction_store_error(
          StoreErrorCode::stale_fence, TransactionBoundary::terminal_commit));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK)
      return std::unexpected(risk_transaction_store_error(
          StoreErrorCode::busy, TransactionBoundary::terminal_commit));
    Statement update{database_,
        "UPDATE risk_reservations SET disposition=?,updated_at_ms=? "
        "WHERE reservation_id=?;"};
    int code = update.code();
    if (code == SQLITE_OK)
      code = update.bind_text(
          1, risk_disposition_name(risk::risk_disposition_after(outcome)));
    if (code == SQLITE_OK) code = update.bind_i64(2, now_ms());
    if (code == SQLITE_OK)
      code = update.bind_text(3, reservation_id.value());
    if (code != SQLITE_OK || update.step() != SQLITE_DONE ||
        sqlite3_changes(database_) != 1)
      return std::unexpected(risk_transaction_sql_error(
          sqlite3_errcode(database_), TransactionBoundary::terminal_commit));
    Statement advance{database_,
        "UPDATE risk_ledger_meta SET generation=generation+1 "
        "WHERE singleton=1;"};
    if (advance.code() != SQLITE_OK || advance.step() != SQLITE_DONE ||
        transaction.commit() != SQLITE_OK)
      return std::unexpected(risk_transaction_sql_error(
          sqlite3_errcode(database_), TransactionBoundary::terminal_commit));
    return {};
  }

  std::expected<void, risk::RiskStateTransactionError> reconcile(
      const RiskReservationId& reservation_id,
      const central::FenceToken& expected_fence,
      const ReconciledRecoveryRecord& result) override {
    return apply_outcome(reservation_id, expected_fence, result.outcome);
  }

 private:
  static Sha256Digest sha256(std::string_view value) noexcept {
    Sha256Digest::Bytes bytes{};
    SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(),
           reinterpret_cast<unsigned char*>(bytes.data()));
    return Sha256Digest{bytes};
  }

  static runtime::AuditAction risk_audit_action(
      risk::IntentKind intent) noexcept {
    switch (intent) {
      case risk::IntentKind::place:
      case risk::IntentKind::batch_place:
        return runtime::AuditAction::place;
      case risk::IntentKind::cancel:
      case risk::IntentKind::batch_cancel:
        return runtime::AuditAction::cancel;
      case risk::IntentKind::amend:
        return runtime::AuditAction::modify;
    }
    return runtime::AuditAction::admin;
  }

  bool risk_network_matches(risk::PolicyNetwork network) const noexcept {
    return (network == risk::PolicyNetwork::mainnet &&
            config_.account.network.value() == "mainnet") ||
           (network == risk::PolicyNetwork::testnet &&
            config_.account.network.value() == "testnet");
  }

  std::expected<void, risk::AuditError> append_risk_audit_locked(
      const risk::RiskDecisionRecord& decision) {
    const bool allowed =
        decision.decision == risk::RiskDecision::allowed &&
        decision.reservation_id.has_value() &&
        !decision.rejection_code.has_value();
    const bool rejected =
        decision.decision == risk::RiskDecision::rejected &&
        !decision.reservation_id.has_value() &&
        decision.rejection_code.has_value();
    if ((!allowed && !rejected) || decision.account.empty() ||
        decision.account.size() > durable_identifier_max_size ||
        !risk_network_matches(decision.network))
      return std::unexpected(risk::AuditError::internal);

    std::string identity_material;
    identity_material.reserve(512);
    identity_material.append(decision.principal_id.value());
    identity_material.push_back('\0');
    identity_material.append(decision.request_id.value());
    identity_material.push_back('\0');
    identity_material.append(decision.client_order_id.value());
    identity_material.push_back('\0');
    identity_material.append(decision.account);
    identity_material.push_back('\0');
    identity_material.append(std::to_string(decision.policy_epoch));
    identity_material.push_back('\0');
    identity_material.append(std::to_string(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            decision.evaluated_at.time_since_epoch())
            .count()));
    if (decision.reservation_id) {
      identity_material.push_back('\0');
      identity_material.append(decision.reservation_id->value());
    }
    if (decision.rejection_code) {
      identity_material.push_back('\0');
      identity_material.append(
          std::to_string(static_cast<unsigned>(*decision.rejection_code)));
    }
    const auto identity_hash = sha256(identity_material);
    runtime::AuditId audit_id{};
    std::copy_n(identity_hash.bytes().begin(), audit_id.bytes.size(),
                audit_id.bytes.begin());

    const auto service_version =
        sha256("sqlite-order-store-risk-audit-v1");
    runtime::AuditEvent event{
        .audit_id = audit_id,
        .event_type = runtime::AuditEventType::risk_decision,
        .account = config_.account,
        .principal_id = decision.principal_id,
        .request_id = decision.request_id,
        .client_order_id = decision.client_order_id,
        .reservation_id = decision.reservation_id,
        .action = risk_audit_action(decision.intent_kind),
        .decision = allowed ? runtime::AuditDecision::accepted
                            : runtime::AuditDecision::risk_rejected,
        .risk_code = decision.rejection_code,
        .policy_generation =
            std::max<risk::PolicyEpoch>(decision.policy_epoch, 1U),
        .snapshot_generation =
            std::max<risk::Revision>(decision.account_revision, 1U),
        .service_version = service_version,
        .deployment_id = "sqlite-order-store"};
    const auto timestamp = now_ms();
    auto encoded = runtime::encode_audit_event(event, timestamp);
    if (!encoded)
      return std::unexpected(risk::AuditError::internal);

    Statement head{
        database_,
        "SELECT sequence,record_hash FROM audit_chain WHERE singleton=1;"};
    if (head.code() != SQLITE_OK || head.step() != SQLITE_ROW ||
        sqlite3_column_bytes(head.get(), 1) != 32)
      return std::unexpected(risk::AuditError::unavailable);
    const auto old_sequence =
        static_cast<std::uint64_t>(sqlite3_column_int64(head.get(), 0));
    if (old_sequence == std::numeric_limits<std::uint64_t>::max())
      return std::unexpected(risk::AuditError::unavailable);
    const auto sequence = old_sequence + 1U;
    const auto previous =
        digest_from_blob(sqlite3_column_blob(head.get(), 1), 32);
    auto record_hash = runtime::compute_audit_record_hash(
        sequence, timestamp, previous, event);
    if (!record_hash)
      return std::unexpected(risk::AuditError::internal);

    Statement insert{
        database_,
        "INSERT INTO audit_records(audit_sequence,occurred_at_ms,"
        "previous_record_hash,record_hash,encoded_event) VALUES(?,?,?,?,?);"};
    int code = insert.code();
    if (code == SQLITE_OK) code = insert.bind_u64(1, sequence);
    if (code == SQLITE_OK) code = insert.bind_i64(2, timestamp);
    if (code == SQLITE_OK) code = insert.bind_blob(3, previous.bytes());
    if (code == SQLITE_OK) code = insert.bind_blob(4, record_hash->bytes());
    if (code == SQLITE_OK) code = insert.bind_text(5, *encoded);
    if (code != SQLITE_OK || insert.step() != SQLITE_DONE)
      return std::unexpected(risk::AuditError::unavailable);

    Statement update{
        database_,
        "UPDATE audit_chain SET sequence=?,record_hash=? WHERE singleton=1 "
        "AND sequence=? AND record_hash=?;"};
    code = update.code();
    if (code == SQLITE_OK) code = update.bind_u64(1, sequence);
    if (code == SQLITE_OK) code = update.bind_blob(2, record_hash->bytes());
    if (code == SQLITE_OK) code = update.bind_u64(3, old_sequence);
    if (code == SQLITE_OK) code = update.bind_blob(4, previous.bytes());
    if (code != SQLITE_OK || update.step() != SQLITE_DONE ||
        sqlite3_changes(database_) != 1)
      return std::unexpected(risk::AuditError::unavailable);
    return {};
  }

  static runtime::LeaseError map_lease_error(StoreErrorCode error) noexcept {
    switch (error) {
      case StoreErrorCode::account_mismatch: return runtime::LeaseError::account_mismatch;
      case StoreErrorCode::stale_fence: return runtime::LeaseError::stale_epoch;
      default: return runtime::LeaseError::unavailable;
    }
  }

  std::int64_t now_ms() const noexcept {
    return config_.wall_clock ? config_.wall_clock() : default_wall_clock();
  }

  std::optional<StoreError> preflight(const AccountBinding& account,
                                      TransactionBoundary boundary) const {
    if (!same_account(account, config_.account)) return store_error(StoreErrorCode::account_mismatch, boundary);
    if (!writable_ || quarantined_ || database_ == nullptr) return store_error(failure_.value_or(StoreErrorCode::unavailable), boundary);
    return std::nullopt;
  }

  StoreResult<central::FenceToken> install_epoch_locked(
      const AccountBinding& account, std::uint64_t new_epoch) {
    constexpr auto boundary = TransactionBoundary::epoch_install;
    if (!same_account(account, config_.account))
      return std::unexpected(store_error(StoreErrorCode::account_mismatch, boundary));
    if (new_epoch <= installed_epoch_)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    auto ledger = read_ledger(config_.epoch_ledger_path);
    if (!ledger || !same_account(ledger->account, account) || ledger->epoch < new_epoch)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    Statement update{database_, "UPDATE schema_meta SET fence_epoch=?,fence_counter=0 WHERE singleton=1 AND fence_epoch<? AND quarantined=0;"};
    int code = update.code();
    if (code == SQLITE_OK) code = update.bind_u64(1, new_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(2, new_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (auto fault = consume_failpoint(SqliteStoreFailpoint::epoch_before_commit))
      return injected_failure(*fault, boundary);
    if (transaction.commit() != SQLITE_OK) return sql_failure(sqlite3_errcode(database_), boundary);
    installed_epoch_ = new_epoch;
    current_fence_ = central::FenceToken{new_epoch, 0};
    return current_fence_;
  }

  StoreResult<central::FenceToken> allocate_fence(TransactionBoundary boundary) const {
    Statement update{database_,
      "UPDATE schema_meta SET fence_counter=fence_counter+1 WHERE singleton=1 "
      "AND fence_epoch=? AND fence_counter<9223372036854775807 AND quarantined=0;"};
    int code = update.code();
    if (code == SQLITE_OK) code = update.bind_u64(1, installed_epoch_);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(store_error(code == SQLITE_OK ? StoreErrorCode::stale_fence : map_sqlite_error(code), boundary));
    Statement read{database_, "SELECT fence_counter FROM schema_meta WHERE singleton=1 AND fence_epoch=?;"};
    code = read.code();
    if (code == SQLITE_OK) code = read.bind_u64(1, installed_epoch_);
    if (code != SQLITE_OK || read.step() != SQLITE_ROW)
      return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), boundary));
    const auto counter = static_cast<std::uint64_t>(sqlite3_column_int64(read.get(), 0));
    current_fence_ = central::FenceToken{installed_epoch_, counter};
    return current_fence_;
  }

  StoreResult<std::uint64_t> allocate_sequence(TransactionBoundary boundary) const {
    Statement update{database_,
      "UPDATE schema_meta SET durable_sequence=durable_sequence+1 WHERE singleton=1 "
      "AND durable_sequence<9223372036854775807 AND quarantined=0;"};
    if (update.code() != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), boundary));
    Statement read{database_, "SELECT durable_sequence FROM schema_meta WHERE singleton=1;"};
    if (read.code() != SQLITE_OK || read.step() != SQLITE_ROW)
      return std::unexpected(store_error(map_sqlite_error(sqlite3_errcode(database_)), boundary));
    return static_cast<std::uint64_t>(sqlite3_column_int64(read.get(), 0));
  }

  void mark_failed(StoreErrorCode code) const noexcept {
    failure_ = code;
    writable_ = false;
  }

  std::unexpected<StoreError> injected_failure(
      StoreErrorCode code, TransactionBoundary boundary) const {
    mark_failed(code);
    return std::unexpected(store_error(code, boundary));
  }

  std::unexpected<StoreError> sql_failure(
      int code, TransactionBoundary boundary) const {
    const auto mapped = map_sqlite_error(code);
    failure_ = mapped;
    writable_ = false;
    return std::unexpected(store_error(mapped, boundary));
  }

  RecoveryRecord recovery_from(const RequestRecord& request, sqlite3_stmt* due) const {
    std::optional<std::int64_t> next;
    if (due != nullptr && sqlite3_column_type(due, 0) != SQLITE_NULL)
      next = sqlite3_column_int64(due, 0);
    Statement attempts{database_, "SELECT reconcile_attempts,next_reconcile_at_ms FROM requests WHERE principal_id=? AND request_id=?;"};
    std::uint32_t count = 0;
    if (attempts.code() == SQLITE_OK && attempts.bind_text(1, request.key.principal_id.value()) == SQLITE_OK &&
        attempts.bind_text(2, request.key.request_id.value()) == SQLITE_OK && attempts.step() == SQLITE_ROW) {
      count = static_cast<std::uint32_t>(sqlite3_column_int(attempts.get(), 0));
      if (!next && sqlite3_column_type(attempts.get(), 1) != SQLITE_NULL) next = sqlite3_column_int64(attempts.get(), 1);
    }
    return RecoveryRecord{request.key, request.client_order, request.status, request.operation,
      request.request_fingerprint, request.fence, request.action_hash, request.attempt_no,
      request.submit_armed_at_ms, next, count, request.outcome};
  }

  StoreResult<OutcomeCommitResult> commit_outcome_locked(
      const AccountBinding& account, const RequestKey& request,
      const central::FenceToken& expected_fence,
      const NormalizedOrderOutcome& outcome,
      const ReconciliationEvidence* evidence, TransactionBoundary boundary,
      SqliteStoreFailpoint failpoint) {
    if (auto error = preflight(account, boundary)) return std::unexpected(*error);
    Transaction transaction{database_};
    if (transaction.code() != SQLITE_OK) return sql_failure(transaction.code(), boundary);
    int code{};
    auto current = load_request(database_, request, &code);
    if (!current || code != SQLITE_OK) return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    if (current->fence != expected_fence || expected_fence.fence_epoch != installed_epoch_)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (!correlation_matches(outcome, *current))
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    if (current->outcome) {
      if (current->outcome->normalized == outcome)
        return OutcomeCommitResult{OutcomeCommitCode::idempotent_replay,
                                   *current->outcome};
      const bool resolves_indeterminate =
          evidence != nullptr &&
          current->outcome->normalized.outcome ==
              CanonicalOrderOutcome::indeterminate &&
          outcome.outcome != CanonicalOrderOutcome::indeterminate;
      const bool refines_bare_acceptance =
          evidence != nullptr &&
          current->outcome->normalized.outcome ==
              CanonicalOrderOutcome::accepted &&
          outcome.outcome != CanonicalOrderOutcome::accepted &&
          outcome.outcome != CanonicalOrderOutcome::indeterminate;
      if (!resolves_indeterminate && !refines_bare_acceptance) {
        quarantine(boundary);
        return std::unexpected(
            store_error(StoreErrorCode::divergent_outcome, boundary));
      }
    }
    if (current->status != DurableRequestStatus::submit_armed &&
        current->status != DurableRequestStatus::uncertain &&
        !(evidence != nullptr &&
          current->status == DurableRequestStatus::accepted))
      return std::unexpected(
          store_error(StoreErrorCode::invalid_transition, boundary));
    if (evidence != nullptr && (evidence->observed_at_ms > now_ms() + 300000 ||
        evidence->observed_at_ms < 0))
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    auto sequence = allocate_sequence(boundary);
    if (!sequence) return std::unexpected(sequence.error());
    PersistedOrderOutcome persisted{outcome, *sequence, {}};
    persisted.response_json = serialize_client_outcome(persisted);
    if (persisted.response_json.size() > kCanonicalResponseMaximum)
      return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
    const auto request_status = outcome_request_status(outcome);
    const auto order_status = outcome_order_status(outcome);
    const auto risk_status = outcome_risk_disposition(outcome);
    const auto now = now_ms();
    Statement update{database_,
      "UPDATE requests SET status=?,updated_at_ms=?,completed_at_ms=?,next_reconcile_at_ms=?,"
      "reconcile_claim_until_ms=NULL,outcome_kind=?,outcome_source=?,outcome_category=?,outcome_reason=?,"
      "exact_quantity=?,exact_filled_quantity=?,exact_remaining_quantity=?,exchange_sequence=?,"
      "submission_phase=?,outcome_retryable=?,reconciliation_required=?,simulated=?,transport_id=?,"
      "durable_sequence=?,exchange_order_id=?,response_json=?,risk_disposition=? WHERE principal_id=? "
      "AND request_id=? AND status IN ('submit_armed','uncertain','accepted') "
      "AND fence_epoch=? AND fence_counter=? AND "
      "(SELECT fence_epoch FROM schema_meta WHERE singleton=1)=?;"};
    code = update.code();
    if (code == SQLITE_OK) code = update.bind_text(1, request_status_name(request_status));
    if (code == SQLITE_OK) code = update.bind_i64(2, now);
    if (code == SQLITE_OK) code = outcome.outcome == CanonicalOrderOutcome::indeterminate ? update.bind_null(3) : update.bind_i64(3, now);
    if (code == SQLITE_OK) code = outcome.outcome == CanonicalOrderOutcome::indeterminate ? update.bind_i64(4, now) : update.bind_null(4);
    if (code == SQLITE_OK && !bind_outcome(update, 5, persisted)) code = SQLITE_RANGE;
    if (code == SQLITE_OK) code = update.bind_text(21, risk_disposition_name(risk_status));
    if (code == SQLITE_OK) code = update.bind_text(22, request.principal_id.value());
    if (code == SQLITE_OK) code = update.bind_text(23, request.request_id.value());
    if (code == SQLITE_OK) code = update.bind_u64(24, expected_fence.fence_epoch);
    if (code == SQLITE_OK) code = update.bind_u64(25, expected_fence.fence_counter);
    if (code == SQLITE_OK) code = update.bind_u64(26, expected_fence.fence_epoch);
    if (code != SQLITE_OK || update.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
      return std::unexpected(store_error(StoreErrorCode::stale_fence, boundary));
    if (current->operation == Operation::place_order) {
      Statement order{database_,
        "UPDATE client_orders SET status=?,exchange_order_id=COALESCE(?,exchange_order_id),"
        "last_request_principal_id=?,last_request_id=?,updated_at_ms=? WHERE principal_id=? "
        "AND client_order_id=? AND status IN ('submit_armed','uncertain','open');"};
      code = order.code();
      if (code == SQLITE_OK) code = order.bind_text(1, order_status_name(order_status));
      if (code == SQLITE_OK) code = outcome.correlation.exchange_order_id
          ? order.bind_text(2, *outcome.correlation.exchange_order_id) : order.bind_null(2);
      if (code == SQLITE_OK) code = order.bind_text(3, request.principal_id.value());
      if (code == SQLITE_OK) code = order.bind_text(4, request.request_id.value());
      if (code == SQLITE_OK) code = order.bind_i64(5, now);
      if (code == SQLITE_OK) code = order.bind_text(6, current->client_order.principal_id.value());
      if (code == SQLITE_OK) code = order.bind_text(7, current->client_order.client_order_id.value());
      if (code != SQLITE_OK || order.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    } else if (outcome.outcome != CanonicalOrderOutcome::rejected &&
               outcome.outcome != CanonicalOrderOutcome::indeterminate) {
      Statement cancel{database_,
        "UPDATE client_orders SET status=?,exchange_order_id=COALESCE(?,exchange_order_id),"
        "last_request_principal_id=?,last_request_id=?,updated_at_ms=? WHERE principal_id=? AND client_order_id=?;"};
      code = cancel.code();
      if (code == SQLITE_OK) code = cancel.bind_text(1, order_status_name(order_status));
      if (code == SQLITE_OK) code = outcome.correlation.exchange_order_id
          ? cancel.bind_text(2, *outcome.correlation.exchange_order_id) : cancel.bind_null(2);
      if (code == SQLITE_OK) code = cancel.bind_text(3, request.principal_id.value());
      if (code == SQLITE_OK) code = cancel.bind_text(4, request.request_id.value());
      if (code == SQLITE_OK) code = cancel.bind_i64(5, now);
      if (code == SQLITE_OK) code = cancel.bind_text(6, current->client_order.principal_id.value());
      if (code == SQLITE_OK) code = cancel.bind_text(7, current->client_order.client_order_id.value());
      if (code != SQLITE_OK || cancel.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (current->risk) {
      Statement risk{database_,
        "UPDATE risk_reservations SET disposition=?,updated_at_ms=? WHERE reservation_id=? "
        "AND principal_id=? AND request_id=?;"};
      code = risk.code();
      if (code == SQLITE_OK) code = risk.bind_text(1, risk_disposition_name(risk_status));
      if (code == SQLITE_OK) code = risk.bind_i64(2, now);
      if (code == SQLITE_OK) code = risk.bind_text(3, current->risk->reservation_id.value());
      if (code == SQLITE_OK) code = risk.bind_text(4, request.principal_id.value());
      if (code == SQLITE_OK) code = risk.bind_text(5, request.request_id.value());
      if (code != SQLITE_OK || risk.step() != SQLITE_DONE || sqlite3_changes(database_) != 1)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (evidence != nullptr) {
      Statement insert_evidence{database_,
        "INSERT INTO reconciliation_evidence(principal_id,request_id,source,observed_at_ms,evidence_hash) VALUES(?,?,?,?,?);"};
      code = insert_evidence.code();
      if (code == SQLITE_OK) code = insert_evidence.bind_text(1, request.principal_id.value());
      if (code == SQLITE_OK) code = insert_evidence.bind_text(2, request.request_id.value());
      if (code == SQLITE_OK) code = insert_evidence.bind_int(3, static_cast<int>(evidence->source));
      if (code == SQLITE_OK) code = insert_evidence.bind_i64(4, evidence->observed_at_ms);
      if (code == SQLITE_OK) code = insert_evidence.bind_blob(5, evidence->evidence_hash.bytes());
      if (code != SQLITE_OK || insert_evidence.step() != SQLITE_DONE)
        return sql_failure(sqlite3_errcode(database_), boundary);
    }
    if (auto fault = consume_failpoint(failpoint))
      return injected_failure(*fault, boundary);
    if (transaction.commit() != SQLITE_OK) return sql_failure(sqlite3_errcode(database_), boundary);
    return OutcomeCommitResult{OutcomeCommitCode::committed, std::move(persisted)};
  }

  void quarantine(TransactionBoundary) const {
    (void)sqlite3_exec(database_, "ROLLBACK;", nullptr, nullptr, nullptr);
    if (sqlite3_exec(database_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK) {
      if (sqlite3_exec(database_, "UPDATE schema_meta SET quarantined=1 WHERE singleton=1;", nullptr, nullptr, nullptr) == SQLITE_OK)
        (void)sqlite3_exec(database_, "COMMIT;", nullptr, nullptr, nullptr);
      else
        (void)sqlite3_exec(database_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    quarantined_ = true;
    writable_ = false;
    failure_ = StoreErrorCode::divergent_outcome;
  }

  SqliteOrderStoreConfig config_;
  sqlite3* database_{};
  int lock_descriptor_{-1};
  mutable std::mutex mutex_;
  mutable std::uint64_t installed_epoch_{};
  mutable central::FenceToken current_fence_{};
  mutable bool account_binding_valid_{true};
  mutable bool epoch_ledger_valid_{true};
  mutable bool schema_valid_{true};
  mutable bool writable_{true};
  mutable bool quarantined_{false};
  mutable std::optional<StoreErrorCode> failure_;
};

StoreResult<std::optional<std::uint64_t>> observe_database_epoch(
    const std::filesystem::path& path, const AccountBinding& account,
    bool exists) {
  if (!exists) return std::optional<std::uint64_t>{};
  sqlite3* database = nullptr;
  const int open_code = sqlite3_open_v2(
      path.c_str(), &database, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX,
      nullptr);
  if (open_code != SQLITE_OK) {
    if (database != nullptr) sqlite3_close_v2(database);
    return std::unexpected(store_error(map_sqlite_error(open_code),
                                       TransactionBoundary::epoch_install));
  }
  Statement has_meta{
      database,
      "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='schema_meta';"};
  const int meta_step =
      has_meta.code() == SQLITE_OK ? has_meta.step() : has_meta.code();
  if (meta_step != SQLITE_ROW) {
    Statement objects{
        database,
        "SELECT count(*) FROM sqlite_schema WHERE name NOT LIKE 'sqlite_%' "
        "AND type IN ('table','index','trigger','view');"};
    const bool empty =
        meta_step == SQLITE_DONE && objects.code() == SQLITE_OK &&
        objects.step() == SQLITE_ROW &&
        sqlite3_column_int64(objects.get(), 0) == 0;
    sqlite3_close_v2(database);
    if (empty) return std::optional<std::uint64_t>{};
    return std::unexpected(store_error(StoreErrorCode::corrupt,
                                       TransactionBoundary::epoch_install));
  }
  Statement meta{
      database,
      "SELECT network,signer_account_fingerprint,fence_epoch FROM schema_meta "
      "WHERE singleton=1;"};
  if (meta.code() != SQLITE_OK || meta.step() != SQLITE_ROW) {
    sqlite3_close_v2(database);
    return std::unexpected(store_error(StoreErrorCode::corrupt,
                                       TransactionBoundary::epoch_install));
  }
  const bool binding =
      text_column(meta.get(), 0) == account.network.value() &&
      text_column(meta.get(), 1) ==
          digest_hex(account.signer_account_fingerprint);
  const auto epoch =
      static_cast<std::uint64_t>(sqlite3_column_int64(meta.get(), 2));
  sqlite3_close_v2(database);
  if (!binding)
    return std::unexpected(store_error(StoreErrorCode::account_mismatch,
                                       TransactionBoundary::epoch_install));
  return std::optional<std::uint64_t>{epoch};
}

}  // namespace

void set_sqlite_order_store_failpoint(SqliteStoreFailpoint point,
                                      StoreErrorCode error) noexcept {
  std::lock_guard lock{g_failpoint_mutex};
  g_failpoint = ArmedFailpoint{point, error};
}

void clear_sqlite_order_store_failpoint() noexcept {
  std::lock_guard lock{g_failpoint_mutex};
  g_failpoint = ArmedFailpoint{};
}

StoreResult<SqlitePersistence> open_sqlite_order_store(
    SqliteOrderStoreConfig config) {
  constexpr auto boundary = TransactionBoundary::epoch_install;
  const std::filesystem::path database_path{config.database_path};
  const std::filesystem::path ledger_path{config.epoch_ledger_path};
  if (!database_path.is_absolute() || !ledger_path.is_absolute() ||
      config.database_path == ":memory:" || database_path == ledger_path ||
      !detail::valid_durable_identifier(config.account.network.value()))
    return std::unexpected(store_error(StoreErrorCode::invalid_record, boundary));
  if (!ensure_secure_parent(database_path) || !ensure_secure_parent(ledger_path))
    return std::unexpected(store_error(StoreErrorCode::io, boundary));

  const auto lock_path = database_path.string() + ".writer.lock";
  const int lock_descriptor = ::open(lock_path.c_str(),
      O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (lock_descriptor < 0 || !secure_regular_file(lock_descriptor) ||
      ::flock(lock_descriptor, LOCK_EX | LOCK_NB) != 0) {
    if (lock_descriptor >= 0) ::close(lock_descriptor);
    return std::unexpected(store_error(StoreErrorCode::busy, boundary));
  }

  std::error_code filesystem_error;
  const bool database_exists = std::filesystem::exists(database_path, filesystem_error);
  const bool ledger_exists = std::filesystem::exists(ledger_path, filesystem_error);
  if (filesystem_error || (database_exists && !ledger_exists)) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(StoreErrorCode::io, boundary));
  }
  if (database_exists) {
    const int descriptor = ::open(database_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const bool secure = descriptor >= 0 && secure_regular_file(descriptor);
    if (descriptor >= 0) ::close(descriptor);
    if (!secure) {
      ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
      return std::unexpected(store_error(StoreErrorCode::account_mismatch, boundary));
    }
  }

  auto observed = observe_database_epoch(database_path, config.account, database_exists);
  if (!observed) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(observed.error());
  }
  std::uint64_t old_ledger_epoch = 0;
  if (ledger_exists) {
    auto ledger = read_ledger(ledger_path);
    if (!ledger || !same_account(ledger->account, config.account)) {
      ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
      return std::unexpected(store_error(ledger ? StoreErrorCode::account_mismatch : ledger.error(), boundary));
    }
    old_ledger_epoch = ledger->epoch;
  } else if (database_exists) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(StoreErrorCode::io, boundary));
  }
  if (observed->has_value() && old_ledger_epoch < **observed) {
    ::flock(lock_descriptor, LOCK_UN);
    ::close(lock_descriptor);
    return std::unexpected(
        store_error(StoreErrorCode::corrupt, boundary));
  }
  const auto highest = std::max(old_ledger_epoch, observed->value_or(0));
  if (highest == std::numeric_limits<std::uint64_t>::max()) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(StoreErrorCode::full, boundary));
  }
  const auto installed_epoch = highest + 1U;
  if (auto persisted = persist_ledger(ledger_path, config.account, installed_epoch); !persisted) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(persisted.error());
  }
  if (auto fault = consume_failpoint(SqliteStoreFailpoint::open_after_ledger_fsync)) {
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(*fault, boundary));
  }

  sqlite3* database = nullptr;
  int code = sqlite3_open_v2(database_path.c_str(), &database,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
  if (code != SQLITE_OK) {
    if (database != nullptr) sqlite3_close_v2(database);
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(map_sqlite_error(code), boundary));
  }
  (void)::chmod(database_path.c_str(), 0600);
  sqlite3_extended_result_codes(database, 1);
  code = configure_sqlite_connection(database);
  bool account_mismatch = false;
  const bool inject_migration_failure =
      consume_failpoint(SqliteStoreFailpoint::migration_before_commit)
          .has_value();
  if (code == SQLITE_OK)
    code = migrate_sqlite_schema(
        database, config.account.network.value(),
        digest_hex(config.account.signer_account_fingerprint),
        config.wall_clock ? config.wall_clock() : default_wall_clock(),
        installed_epoch, inject_migration_failure, &account_mismatch);
  if (code == SQLITE_OK)
    code = validate_sqlite_schema(database, config.account.network.value(),
      digest_hex(config.account.signer_account_fingerprint), installed_epoch,
      &account_mismatch);
  if (code != SQLITE_OK) {
    sqlite3_close_v2(database);
    ::flock(lock_descriptor, LOCK_UN); ::close(lock_descriptor);
    return std::unexpected(store_error(account_mismatch ? StoreErrorCode::account_mismatch
                                                        : map_sqlite_error(code), boundary));
  }
  for (const auto suffix : {"-wal", "-shm"}) {
    const auto sidecar = database_path.string() + suffix;
    if (std::filesystem::exists(sidecar, filesystem_error)) (void)::chmod(sidecar.c_str(), 0600);
  }

  auto store = std::make_shared<SqliteOrderStore>(std::move(config), database,
                                                  lock_descriptor, installed_epoch);
  if (auto recovery = store->recover_armed_rows(); !recovery) return std::unexpected(recovery.error());
  return SqlitePersistence{
      std::static_pointer_cast<DurableOrderStore>(store),
      std::static_pointer_cast<DurableEpochLedger>(store),
      std::static_pointer_cast<runtime::AccountLeaseDurability>(store),
      std::static_pointer_cast<runtime::DurableAuditSink>(store),
      std::static_pointer_cast<risk::RiskStateAuthority>(store),
      std::static_pointer_cast<risk::RiskAuditSink>(store)};
}

}  // namespace hyperliquid::persistence
