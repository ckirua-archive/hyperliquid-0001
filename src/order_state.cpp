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
