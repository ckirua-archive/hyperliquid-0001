#include "order_state.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>
#include <tuple>
#include <utility>

namespace hyperliquid {
namespace {

[[nodiscard]] std::size_t fnv_append(std::size_t hash, std::string_view text) noexcept {
  constexpr std::size_t offset = sizeof(std::size_t) == 8U
                                      ? static_cast<std::size_t>(1469598103934665603ULL)
                                      : static_cast<std::size_t>(2166136261U);
  constexpr std::size_t prime = sizeof(std::size_t) == 8U
                                    ? static_cast<std::size_t>(1099511628211ULL)
                                    : static_cast<std::size_t>(16777619U);
  if (hash == 0U) hash = offset;
  for (const unsigned char byte : text) {
    hash ^= static_cast<std::size_t>(byte);
    hash *= prime;
  }
  return hash;
}

[[nodiscard]] int status_number(OrderStatus status) noexcept {
  return static_cast<int>(status);
}

void append_number(std::ostringstream& output, long double value) {
  output << std::setprecision(std::numeric_limits<long double>::max_digits10)
         << value;
}

void append_event_field(std::ostringstream& output, std::string_view value) {
  output << value.size() << ':' << value;
}

[[nodiscard]] bool canonical_decimal(
    const DecimalQuantity& quantity) noexcept {
  const std::string_view value = quantity.value;
  if (value.empty() || value.size() > DecimalQuantity::max_size) return false;
  if (value.size() > 1U && value.front() == '0' && value[1] != '.')
    return false;
  if (value.back() == '.' ||
      (value.back() == '0' && value.contains('.')))
    return false;

  bool saw_point = false;
  for (const char character : value) {
    if (character == '.') {
      if (saw_point || character == value.front()) return false;
      saw_point = true;
    } else if (character < '0' || character > '9') {
      return false;
    }
  }
  return true;
}

[[nodiscard]] int compare_decimal(const DecimalQuantity& left,
                                  const DecimalQuantity& right) noexcept {
  const std::string_view lhs = left.value;
  const std::string_view rhs = right.value;
  const std::size_t lhs_point = lhs.find('.');
  const std::size_t rhs_point = rhs.find('.');
  const std::size_t lhs_integer =
      lhs_point == std::string_view::npos ? lhs.size() : lhs_point;
  const std::size_t rhs_integer =
      rhs_point == std::string_view::npos ? rhs.size() : rhs_point;
  if (lhs_integer != rhs_integer) return lhs_integer < rhs_integer ? -1 : 1;

  const int integer_comparison =
      lhs.substr(0U, lhs_integer).compare(rhs.substr(0U, rhs_integer));
  if (integer_comparison != 0) return integer_comparison < 0 ? -1 : 1;

  const std::string_view lhs_fraction =
      lhs_point == std::string_view::npos ? std::string_view{}
                                          : lhs.substr(lhs_point + 1U);
  const std::string_view rhs_fraction =
      rhs_point == std::string_view::npos ? std::string_view{}
                                          : rhs.substr(rhs_point + 1U);
  const std::size_t common =
      std::min(lhs_fraction.size(), rhs_fraction.size());
  const int fraction_comparison =
      lhs_fraction.substr(0U, common).compare(rhs_fraction.substr(0U, common));
  if (fraction_comparison != 0) return fraction_comparison < 0 ? -1 : 1;
  if (lhs_fraction.size() == rhs_fraction.size()) return 0;
  return lhs_fraction.size() < rhs_fraction.size() ? -1 : 1;
}

[[nodiscard]] bool valid_identifier(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 128U;
}

[[nodiscard]] bool successful(CanonicalOrderOutcome outcome) noexcept {
  return outcome == CanonicalOrderOutcome::accepted ||
         outcome == CanonicalOrderOutcome::open ||
         outcome == CanonicalOrderOutcome::partially_filled ||
         outcome == CanonicalOrderOutcome::filled ||
         outcome == CanonicalOrderOutcome::canceled;
}

[[nodiscard]] bool recognized(CanonicalOrderOutcome outcome) noexcept {
  using Outcome = CanonicalOrderOutcome;
  switch (outcome) {
    case Outcome::accepted:
    case Outcome::open:
    case Outcome::partially_filled:
    case Outcome::filled:
    case Outcome::canceled:
    case Outcome::rejected:
    case Outcome::indeterminate:
      return true;
  }
  return false;
}

}  // namespace

std::string_view to_string(OrderStatus status) noexcept {
  switch (status) {
    case OrderStatus::unknown: return "unknown";
    case OrderStatus::pending: return "pending";
    case OrderStatus::open: return "open";
    case OrderStatus::partially_filled: return "partially_filled";
    case OrderStatus::filled: return "filled";
    case OrderStatus::canceled: return "canceled";
    case OrderStatus::rejected: return "rejected";
  }
  return "unknown";
}

std::size_t OrderKeyHash::operator()(const OrderKey& key) const noexcept {
  std::size_t hash = fnv_append(0U, key.account);
  hash = fnv_append(hash, "\x1f");
  return fnv_append(hash, key.client_order_id);
}

bool CommittedOrderProjection::valid(
    const PersistedOrderOutcome& committed) noexcept {
  const NormalizedOrderOutcome& outcome = committed.normalized;
  if (!recognized(outcome.outcome) || committed.durable_sequence == 0U ||
      committed.response_json.empty() ||
      !valid_identifier(outcome.correlation.request_id) ||
      !valid_identifier(outcome.correlation.client_order_id) ||
      (outcome.correlation.exchange_order_id.has_value() &&
       !valid_identifier(*outcome.correlation.exchange_order_id))) {
    return false;
  }
  const auto valid_quantity = [](const std::optional<DecimalQuantity>& value) {
    return !value.has_value() || canonical_decimal(*value);
  };
  if (!valid_quantity(outcome.quantities.quantity) ||
      !valid_quantity(outcome.quantities.filled) ||
      !valid_quantity(outcome.quantities.remaining)) {
    return false;
  }
  if (successful(outcome.outcome)) {
    return outcome.failure_category == OutcomeFailureCategory::none;
  }
  if (outcome.failure_category == OutcomeFailureCategory::none ||
      outcome.reason == OutcomeReason::none) {
    return false;
  }
  return outcome.outcome != CanonicalOrderOutcome::indeterminate ||
         (outcome.reconciliation_required && !outcome.retryable);
}

bool CommittedOrderProjection::transition_allowed(
    const NormalizedOrderOutcome& from,
    const NormalizedOrderOutcome& to) noexcept {
  using Outcome = CanonicalOrderOutcome;
  switch (from.outcome) {
    case Outcome::accepted:
      return to.outcome == Outcome::open ||
             to.outcome == Outcome::partially_filled ||
             to.outcome == Outcome::filled ||
             to.outcome == Outcome::canceled ||
             to.outcome == Outcome::rejected;
    case Outcome::indeterminate:
      return to.outcome == Outcome::accepted ||
             to.outcome == Outcome::open ||
             to.outcome == Outcome::partially_filled ||
             to.outcome == Outcome::filled ||
             to.outcome == Outcome::canceled ||
             to.outcome == Outcome::rejected;
    case Outcome::open:
      return to.outcome == Outcome::partially_filled ||
             to.outcome == Outcome::filled ||
             to.outcome == Outcome::canceled;
    case Outcome::partially_filled:
      return to.outcome == Outcome::partially_filled ||
             to.outcome == Outcome::filled ||
             to.outcome == Outcome::canceled;
    case Outcome::filled:
    case Outcome::canceled:
    case Outcome::rejected:
      return from == to;
  }
  return false;
}

std::optional<ProjectionConflictKind>
CommittedOrderProjection::state_conflict(
    const NormalizedOrderOutcome& from,
    const NormalizedOrderOutcome& to) noexcept {
  const auto& prior_exchange = from.correlation.exchange_order_id;
  const auto& next_exchange = to.correlation.exchange_order_id;
  if (prior_exchange.has_value() && next_exchange.has_value() &&
      prior_exchange != next_exchange) {
    return ProjectionConflictKind::identifier_conflict;
  }

  const auto& prior_quantity = from.quantities.quantity;
  const auto& next_quantity = to.quantities.quantity;
  if (prior_quantity.has_value() && next_quantity.has_value() &&
      prior_quantity != next_quantity) {
    return ProjectionConflictKind::quantity_regression;
  }

  const auto& prior_filled = from.quantities.filled;
  const auto& next_filled = to.quantities.filled;
  if (prior_filled.has_value() &&
      (!next_filled.has_value() ||
       compare_decimal(*next_filled, *prior_filled) < 0)) {
    return ProjectionConflictKind::quantity_regression;
  }

  const auto& prior_remaining = from.quantities.remaining;
  const auto& next_remaining = to.quantities.remaining;
  if (prior_remaining.has_value() && next_remaining.has_value() &&
      compare_decimal(*next_remaining, *prior_remaining) > 0) {
    return ProjectionConflictKind::quantity_regression;
  }
  return std::nullopt;
}

ProjectionApplyResult CommittedOrderProjection::quarantine(
    ProjectionConflictKind kind, std::uint64_t durable_sequence,
    const NormalizedOrderOutcome& incoming,
    std::optional<NormalizedOrderOutcome> existing) {
  if (!conflict_.has_value()) {
    conflict_.emplace(ProjectionConflict{
        kind, durable_sequence, std::move(existing), incoming});
  }
  return ProjectionApplyResult::quarantined;
}

ProjectionApplyResult CommittedOrderProjection::apply(
    const PersistedOrderOutcome& committed) {
  std::scoped_lock lock(mutex_);
  if (conflict_.has_value()) return ProjectionApplyResult::quarantined;
  if (!valid(committed)) {
    const auto ignored = quarantine(
        ProjectionConflictKind::invalid_persisted_outcome,
        committed.durable_sequence, committed.normalized, std::nullopt);
    (void)ignored;
    return ProjectionApplyResult::invalid;
  }
  if (committed.durable_sequence < last_durable_sequence_)
    return ProjectionApplyResult::stale;

  const ProjectedOrderKey key{
      committed.normalized.correlation.principal_id,
      committed.normalized.correlation.client_order_id};
  if (committed.durable_sequence == last_durable_sequence_) {
    std::optional<NormalizedOrderOutcome> previous;
    if (last_applied_key_.has_value()) {
      const auto last = entries_.find(*last_applied_key_);
      if (last != entries_.end()) {
        if (*last_applied_key_ == key &&
            last->second.normalized == committed.normalized) {
          return ProjectionApplyResult::duplicate;
        }
        previous = last->second.normalized;
      }
    }
    return quarantine(
        ProjectionConflictKind::divergent_durable_sequence,
        committed.durable_sequence, committed.normalized,
        std::move(previous));
  }

  const auto current = entries_.find(key);
  if (current != entries_.end()) {
    const NormalizedOrderOutcome& prior = current->second.normalized;
    if (!transition_allowed(prior, committed.normalized)) {
      return quarantine(ProjectionConflictKind::illegal_transition,
                        committed.durable_sequence, committed.normalized,
                        prior);
    }
    if (const auto conflict = state_conflict(prior, committed.normalized);
        conflict.has_value()) {
      return quarantine(*conflict, committed.durable_sequence,
                        committed.normalized, prior);
    }
    current->second =
        ProjectedOrderRecord{committed.normalized,
                             committed.durable_sequence,
                             current->second.revision + 1U};
  } else {
    entries_.emplace(
        key, ProjectedOrderRecord{committed.normalized,
                                  committed.durable_sequence, 1U});
  }
  last_applied_key_ = key;
  last_durable_sequence_ = committed.durable_sequence;
  return ProjectionApplyResult::applied;
}

std::optional<ProjectedOrderRecord> CommittedOrderProjection::get(
    const central::PrincipalId& principal_id,
    std::string_view client_order_id) const {
  std::scoped_lock lock(mutex_);
  const auto found =
      entries_.find(ProjectedOrderKey{principal_id,
                                      std::string{client_order_id}});
  if (found == entries_.end()) return std::nullopt;
  return found->second;
}

std::vector<ProjectedOrderRecord>
CommittedOrderProjection::snapshot() const {
  std::scoped_lock lock(mutex_);
  std::vector<ProjectedOrderRecord> result;
  result.reserve(entries_.size());
  for (const auto& [key, record] : entries_) result.push_back(record);
  return result;
}

std::size_t CommittedOrderProjection::size() const {
  std::scoped_lock lock(mutex_);
  return entries_.size();
}

std::uint64_t CommittedOrderProjection::last_durable_sequence() const {
  std::scoped_lock lock(mutex_);
  return last_durable_sequence_;
}

bool CommittedOrderProjection::quarantined() const {
  std::scoped_lock lock(mutex_);
  return conflict_.has_value();
}

std::optional<ProjectionConflict> CommittedOrderProjection::conflict() const {
  std::scoped_lock lock(mutex_);
  return conflict_;
}

bool OrderStateModel::valid_key(const OrderKey& key) noexcept {
  return !key.account.empty() && !key.client_order_id.empty();
}

bool OrderStateModel::active(OrderStatus status) noexcept {
  return status == OrderStatus::pending || status == OrderStatus::open ||
         status == OrderStatus::partially_filled;
}

bool OrderStateModel::transition_allowed(OrderStatus from,
                                          OrderStatus to) noexcept {
  if (from == to) return true;
  if (from == OrderStatus::unknown) return true;
  if (from == OrderStatus::filled || from == OrderStatus::canceled ||
      from == OrderStatus::rejected)
    return false;

  switch (from) {
    case OrderStatus::pending:
      return to == OrderStatus::open || to == OrderStatus::partially_filled ||
             to == OrderStatus::filled || to == OrderStatus::canceled ||
             to == OrderStatus::rejected;
    case OrderStatus::open:
      return to == OrderStatus::partially_filled || to == OrderStatus::filled ||
             to == OrderStatus::canceled || to == OrderStatus::rejected;
    case OrderStatus::partially_filled:
      return to == OrderStatus::filled || to == OrderStatus::canceled ||
             to == OrderStatus::rejected;
    case OrderStatus::unknown:
    case OrderStatus::filled:
    case OrderStatus::canceled:
    case OrderStatus::rejected: return false;
  }
  return false;
}

std::string OrderStateModel::event_identity(const OrderEvent& event) {
  if (!event.event_id.empty()) return "id:" + event.event_id;

  std::ostringstream output;
  output << "anonymous:";
  append_event_field(output, event.account);
  append_event_field(output, event.client_order_id);
  output << status_number(event.status) << ':';
  append_event_field(output, event.exchange_order_id);
  append_number(output, event.quantity);
  output << ':';
  append_number(output, event.filled_quantity);
  output << ':';
  append_number(output, event.remaining_quantity);
  output << ':' << event.sequence;
  return output.str();
}

bool OrderStateModel::record_changed(const OrderRecord& left,
                                      const OrderRecord& right) noexcept {
  return left.account != right.account ||
         left.client_order_id != right.client_order_id ||
         left.exchange_order_id != right.exchange_order_id ||
         left.status != right.status || left.quantity != right.quantity ||
         left.filled_quantity != right.filled_quantity ||
         left.remaining_quantity != right.remaining_quantity ||
         left.sequence != right.sequence;
}

OrderEventResult OrderStateModel::apply(const OrderEvent& event) {
  const OrderKey key = event.key();
  if (!valid_key(key)) return OrderEventResult::invalid;

  const std::string identity = event_identity(event);
  std::scoped_lock lock(mutex_);
  auto [iterator, inserted] = entries_.try_emplace(key);
  Entry& entry = iterator->second;
  if (!inserted && entry.event_ids.contains(identity))
    return OrderEventResult::duplicate;

  if (!inserted && event.sequence != 0U && entry.record.sequence != 0U &&
      event.sequence < entry.record.sequence)
    return OrderEventResult::rejected;
  if (!inserted &&
      !transition_allowed(entry.record.status, event.status))
    return OrderEventResult::rejected;

  OrderRecord next;
  next.account = event.account;
  next.client_order_id = event.client_order_id;
  next.exchange_order_id = event.exchange_order_id;
  next.status = event.status;
  next.quantity = event.quantity;
  next.filled_quantity = event.filled_quantity;
  next.remaining_quantity = event.remaining_quantity;
  next.sequence = event.sequence;
  next.revision = inserted ? 1U : entry.record.revision + 1U;

  entry.record = std::move(next);
  entry.event_ids.insert(identity);
  return OrderEventResult::applied;
}

ReconciliationResult OrderStateModel::reconcile(
    std::span<const OrderRecord> open_orders) {
  // A map both rejects malformed keys and makes duplicate snapshot entries
  // independent of caller order. For a conflicting duplicate, the
  // lexicographically greatest complete record is selected deterministically.
  std::map<OrderKey, OrderRecord> desired;
  ReconciliationResult result;
  for (const OrderRecord& record : open_orders) {
    const OrderKey key = record.key();
    if (!valid_key(key)) {
      result.rejected.push_back(key);
      continue;
    }
    const auto existing = desired.find(key);
    if (existing == desired.end()) {
      desired.emplace(key, record);
      continue;
    }
    const auto rank = [](const OrderRecord& value) {
      return std::tuple(status_number(value.status), value.exchange_order_id,
                        value.quantity, value.filled_quantity,
                        value.remaining_quantity, value.sequence);
    };
    if (rank(existing->second) < rank(record)) existing->second = record;
  }

  std::scoped_lock lock(mutex_);
  for (const auto& [key, desired_record] : desired) {
    auto iterator = entries_.find(key);
    if (iterator == entries_.end()) {
      Entry entry;
      entry.record = desired_record;
      entry.record.revision = 1U;
      entries_.emplace(key, std::move(entry));
      result.added.push_back(entries_.at(key).record);
      result.changes.push_back(
          {OrderChangeKind::added, OrderRecord{}, entries_.at(key).record});
      continue;
    }

    OrderRecord& current = iterator->second.record;
    if (!record_changed(current, desired_record)) continue;
    if (desired_record.sequence != 0U && current.sequence != 0U &&
        desired_record.sequence < current.sequence) {
      result.rejected.push_back(key);
      continue;
    }
    if (!transition_allowed(current.status, desired_record.status)) {
      result.rejected.push_back(key);
      continue;
    }

    const OrderRecord before = current;
    current = desired_record;
    current.revision = before.revision + 1U;
    result.updated.push_back({before, current});
    result.changes.push_back({OrderChangeKind::updated, before, current});
  }

  // Terminal records are retained as history. Only records representing an
  // active order participate in complete-open-snapshot removal.
  for (auto iterator = entries_.begin(); iterator != entries_.end();) {
    if (active(iterator->second.record.status) &&
        !desired.contains(iterator->first)) {
      const OrderRecord removed = iterator->second.record;
      result.removed.push_back(removed);
      result.changes.push_back(
          {OrderChangeKind::removed, removed, OrderRecord{}});
      iterator = entries_.erase(iterator);
    } else {
      ++iterator;
    }
  }
  std::sort(result.rejected.begin(), result.rejected.end());

  return result;
}

std::optional<OrderRecord> OrderStateModel::get(
    std::string_view account, std::string_view client_order_id) const {
  return get(OrderKey{std::string(account), std::string(client_order_id)});
}

std::optional<OrderRecord> OrderStateModel::get(const OrderKey& key) const {
  if (!valid_key(key)) return std::nullopt;
  std::scoped_lock lock(mutex_);
  const auto iterator = entries_.find(key);
  if (iterator == entries_.end()) return std::nullopt;
  return iterator->second.record;
}

bool OrderStateModel::contains(std::string_view account,
                               std::string_view client_order_id) const {
  return get(account, client_order_id).has_value();
}

std::vector<OrderRecord> OrderStateModel::snapshot() const {
  std::scoped_lock lock(mutex_);
  std::vector<OrderRecord> result;
  result.reserve(entries_.size());
  for (const auto& [key, entry] : entries_) result.push_back(entry.record);
  return result;
}

std::vector<OrderRecord> OrderStateModel::snapshot(
    std::string_view account) const {
  std::scoped_lock lock(mutex_);
  std::vector<OrderRecord> result;
  for (const auto& [key, entry] : entries_) {
    if (key.account == account) result.push_back(entry.record);
  }
  return result;
}

std::size_t OrderStateModel::size() const {
  std::scoped_lock lock(mutex_);
  return entries_.size();
}

void OrderStateModel::clear() {
  std::scoped_lock lock(mutex_);
  entries_.clear();
}

}  // namespace hyperliquid
