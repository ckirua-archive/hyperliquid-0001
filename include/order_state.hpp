#pragma once
#include "hyperliquid.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hyperliquid {

// Canonical served order state. This projection is deliberately separate from
// the legacy gateway event model below: its only mutation input proves that an
// outcome has crossed the durable commit boundary.
struct ProjectedOrderKey {
  central::PrincipalId principal_id;
  std::string client_order_id;

  friend bool operator==(const ProjectedOrderKey&,
                         const ProjectedOrderKey&) = default;
  friend auto operator<=>(const ProjectedOrderKey&,
                          const ProjectedOrderKey&) = default;
};

struct ProjectedOrderRecord {
  NormalizedOrderOutcome normalized;
  std::uint64_t durable_sequence;
  std::uint64_t revision;

  [[nodiscard]] ProjectedOrderKey key() const {
    return {normalized.correlation.principal_id,
            normalized.correlation.client_order_id};
  }
  friend bool operator==(const ProjectedOrderRecord&,
                         const ProjectedOrderRecord&) = default;
};

enum class ProjectionApplyResult : std::uint8_t {
  applied,
  duplicate,
  stale,
  quarantined,
  invalid,
};

enum class ProjectionConflictKind : std::uint8_t {
  divergent_durable_sequence,
  illegal_transition,
  identifier_conflict,
  quantity_regression,
  invalid_persisted_outcome,
};

// Only one bounded conflict is retained. It is canonical typed evidence, not
// an upstream body or unrestricted diagnostic string.
struct ProjectionConflict {
  ProjectionConflictKind kind;
  std::uint64_t durable_sequence;
  std::optional<NormalizedOrderOutcome> existing;
  NormalizedOrderOutcome incoming;
  friend bool operator==(const ProjectionConflict&,
                         const ProjectionConflict&) = default;
};

class CommittedOrderProjection final {
 public:
  CommittedOrderProjection() = default;
  CommittedOrderProjection(const CommittedOrderProjection&) = delete;
  CommittedOrderProjection& operator=(const CommittedOrderProjection&) =
      delete;
  CommittedOrderProjection(CommittedOrderProjection&&) = delete;
  CommittedOrderProjection& operator=(CommittedOrderProjection&&) = delete;

  [[nodiscard]] ProjectionApplyResult apply(
      const PersistedOrderOutcome& committed);

  [[nodiscard]] std::optional<ProjectedOrderRecord> get(
      const central::PrincipalId& principal_id,
      std::string_view client_order_id) const;
  [[nodiscard]] std::vector<ProjectedOrderRecord> snapshot() const;
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] std::uint64_t last_durable_sequence() const;
  [[nodiscard]] bool quarantined() const;
  [[nodiscard]] std::optional<ProjectionConflict> conflict() const;

 private:
  [[nodiscard]] static bool valid(
      const PersistedOrderOutcome& committed) noexcept;
  [[nodiscard]] static bool transition_allowed(
      const NormalizedOrderOutcome& from,
      const NormalizedOrderOutcome& to) noexcept;
  [[nodiscard]] static std::optional<ProjectionConflictKind>
  state_conflict(const NormalizedOrderOutcome& from,
                 const NormalizedOrderOutcome& to) noexcept;
  [[nodiscard]] ProjectionApplyResult quarantine(
      ProjectionConflictKind kind, std::uint64_t durable_sequence,
      const NormalizedOrderOutcome& incoming,
      std::optional<NormalizedOrderOutcome> existing);

  mutable std::mutex mutex_;
  std::map<ProjectedOrderKey, ProjectedOrderRecord> entries_;
  std::optional<ProjectedOrderKey> last_applied_key_;
  std::uint64_t last_durable_sequence_{0};
  std::optional<ProjectionConflict> conflict_;
};

using OrderProjection = CommittedOrderProjection;


enum class OrderStatus {
  unknown,
  pending,
  open,
  partially_filled,
  filled,
  canceled,
  rejected,
};

[[nodiscard]] std::string_view to_string(OrderStatus status) noexcept;

struct OrderKey {
  std::string account;
  std::string client_order_id;

  friend bool operator==(const OrderKey&, const OrderKey&) = default;
  friend bool operator<(const OrderKey& left, const OrderKey& right) noexcept {
    return left.account < right.account ||
           (left.account == right.account &&
            left.client_order_id < right.client_order_id);
  }
};

struct OrderKeyHash {
  [[nodiscard]] std::size_t operator()(const OrderKey& key) const noexcept;
};

// This record intentionally contains identifiers and order quantities only. It
// has no wallet credentials, private keys, request bodies, or signed payloads.
struct OrderRecord {
  std::string account;
  std::string client_order_id;
  OrderStatus status{OrderStatus::unknown};
  std::string exchange_order_id;
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  std::uint64_t sequence{0};
  std::uint64_t revision{0};

  [[nodiscard]] OrderKey key() const { return {account, client_order_id}; }
  friend bool operator==(const OrderRecord&, const OrderRecord&) = default;
};

struct OrderEvent {
  std::string account;
  std::string client_order_id;
  OrderStatus status{OrderStatus::unknown};
  std::string event_id;
  std::string exchange_order_id;
  long double quantity{0.0L};
  long double filled_quantity{0.0L};
  long double remaining_quantity{0.0L};
  std::uint64_t sequence{0};

  OrderEvent() = default;
  OrderEvent(std::string account_value, std::string client_id,
             OrderStatus status_value, std::string event_identifier = {})
      : account(std::move(account_value)),
        client_order_id(std::move(client_id)),
        status(status_value),
        event_id(std::move(event_identifier)) {}
  explicit OrderEvent(const OrderRecord& record, std::string event_identifier = {})
      : account(record.account),
        client_order_id(record.client_order_id),
        status(record.status),
        event_id(std::move(event_identifier)),
        exchange_order_id(record.exchange_order_id),
        quantity(record.quantity),
        filled_quantity(record.filled_quantity),
        remaining_quantity(record.remaining_quantity),
        sequence(record.sequence) {}

  [[nodiscard]] OrderKey key() const { return {account, client_order_id}; }
};

enum class OrderEventResult {
  applied,
  duplicate,
  rejected,
  invalid,
};

[[nodiscard]] constexpr bool accepted(OrderEventResult result) noexcept {
  return result == OrderEventResult::applied ||
         result == OrderEventResult::duplicate;
}

enum class OrderChangeKind {
  added,
  removed,
  updated,
};

struct OrderUpdate {
  OrderRecord before;
  OrderRecord after;
};

struct OrderChange {
  OrderChangeKind kind{OrderChangeKind::updated};
  OrderRecord before;
  OrderRecord after;
};

struct ReconciliationResult {
  std::vector<OrderRecord> added;
  std::vector<OrderRecord> removed;
  std::vector<OrderUpdate> updated;
  std::vector<OrderKey> rejected;
  std::vector<OrderChange> changes;

  [[nodiscard]] bool converged() const noexcept { return rejected.empty(); }
  [[nodiscard]] bool empty() const noexcept {
    return added.empty() && removed.empty() && updated.empty() &&
           rejected.empty();
  }
};

class OrderStateModel final {
 public:
  OrderStateModel() = default;
  OrderStateModel(const OrderStateModel&) = delete;
  OrderStateModel& operator=(const OrderStateModel&) = delete;
  OrderStateModel(OrderStateModel&&) = delete;
  OrderStateModel& operator=(OrderStateModel&&) = delete;

  // Applying an event copies all event data into the model while holding one
  // mutex. The event object is never retained or modified by the model.
  [[nodiscard]] OrderEventResult apply(const OrderEvent& event);
  [[nodiscard]] OrderEventResult apply_event(const OrderEvent& event) {
    return apply(event);
  }

  // A complete active-order snapshot is reconciled atomically. Input order
  // does not affect the ordering of returned changes.
  [[nodiscard]] ReconciliationResult reconcile(
      std::span<const OrderRecord> open_orders);
  [[nodiscard]] ReconciliationResult reconcile_open_orders(
      std::span<const OrderRecord> open_orders) {
    return reconcile(open_orders);
  }
  [[nodiscard]] ReconciliationResult reconcile(
      const std::vector<OrderRecord>& open_orders) {
    return reconcile(std::span<const OrderRecord>(open_orders));
  }

  [[nodiscard]] std::optional<OrderRecord> get(
      std::string_view account, std::string_view client_order_id) const;
  [[nodiscard]] std::optional<OrderRecord> get(const OrderKey& key) const;
  [[nodiscard]] std::optional<OrderRecord> query(
      std::string_view account, std::string_view client_order_id) const {
    return get(account, client_order_id);
  }
  [[nodiscard]] bool contains(std::string_view account,
                              std::string_view client_order_id) const;
  [[nodiscard]] std::vector<OrderRecord> snapshot() const;
  [[nodiscard]] std::vector<OrderRecord> snapshot(
      std::string_view account) const;
  [[nodiscard]] std::size_t size() const;
  void clear();

 private:
  struct Entry {
    OrderRecord record;
    std::unordered_set<std::string> event_ids;
  };

  [[nodiscard]] static bool valid_key(const OrderKey& key) noexcept;
  [[nodiscard]] static bool active(OrderStatus status) noexcept;
  [[nodiscard]] static bool transition_allowed(OrderStatus from,
                                                OrderStatus to) noexcept;
  [[nodiscard]] static std::string event_identity(const OrderEvent& event);
  [[nodiscard]] static bool record_changed(const OrderRecord& left,
                                            const OrderRecord& right) noexcept;

  mutable std::mutex mutex_;
  std::map<OrderKey, Entry> entries_;
};

// Short aliases keep the model convenient for callers without introducing a
// second implementation or exposing any mutable internal storage.
using OrderState = OrderStateModel;
using CentralizedOrderState = OrderStateModel;

}  // namespace hyperliquid
