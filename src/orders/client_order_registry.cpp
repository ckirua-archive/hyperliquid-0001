#include "client_order_registry.hpp"

#include <functional>
#include <iterator>
#include <utility>

namespace hyperliquid {

std::size_t LegacyClientOrderKeyHash::operator()(
    const LegacyClientOrderKey& key) const noexcept {
  const std::size_t client_hash = std::hash<std::uint64_t>{}(key.client_id);
  const std::size_t order_hash = std::hash<std::string>{}(key.client_order_id);
  constexpr std::size_t mixing_constant =
      static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
  return client_hash ^ (order_hash + mixing_constant + (client_hash << 6U) +
                        (client_hash >> 2U));
}

std::string_view to_string(ClientOrderReservation status) noexcept {
  switch (status) {
    case ClientOrderReservation::reserved: return "reserved";
    case ClientOrderReservation::in_flight: return "in_flight";
    case ClientOrderReservation::completed: return "completed";
    case ClientOrderReservation::ownership_conflict:
      return "ownership_conflict";
    case ClientOrderReservation::capacity_exhausted:
      return "capacity_exhausted";
    case ClientOrderReservation::invalid_identifier:
      return "invalid_identifier";
  }
  return "capacity_exhausted";
}

ClientOrderRegistry::ClientOrderRegistry() : ClientOrderRegistry(Config{}) {}

ClientOrderRegistry::ClientOrderRegistry(Config config)
    : config_(std::move(config)) {}

ClientOrderRegistry::ClientOrderRegistry(std::size_t max_entries,
                                         Duration ttl,
                                         std::size_t max_response_bytes)
    : ClientOrderRegistry(
          Config{max_entries, ttl, max_response_bytes, 256U}) {}

bool ClientOrderRegistry::expired(const Entry& entry,
                                  Clock::time_point now) const noexcept {
  if (!entry.completed) return false;
  if (config_.ttl <= Duration::zero()) return true;
  return now >= entry.completed_at && now - entry.completed_at >= config_.ttl;
}

bool ClientOrderRegistry::valid_identifier(
    std::string_view client_order_id) const noexcept {
  return !client_order_id.empty() &&
         client_order_id.size() <= config_.max_client_order_id_bytes;
}

void ClientOrderRegistry::erase_unlocked(Entries::iterator iterator) {
  const std::uint64_t client_id = iterator->first.client_id;
  const std::string& client_order_id = iterator->first.client_order_id;
  const auto owner = owners_.find(client_order_id);
  if (owner != owners_.end() && owner->second == client_id) {
    owners_.erase(owner);
  }
  entries_.erase(iterator);
}

std::size_t ClientOrderRegistry::purge_expired_unlocked(
    Clock::time_point now) noexcept {
  std::size_t removed = 0;
  for (auto iterator = entries_.begin(); iterator != entries_.end();) {
    if (!expired(iterator->second, now)) {
      ++iterator;
      continue;
    }
    auto next = std::next(iterator);
    erase_unlocked(iterator);
    iterator = next;
    ++removed;
  }
  return removed;
}

ClientOrderRegistry::Reservation ClientOrderRegistry::reserve(
    std::uint64_t client_id, std::string_view client_order_id) {
  if (!valid_identifier(client_order_id)) {
    return Reservation::invalid_identifier;
  }

  std::string order_id(client_order_id);
  LegacyClientOrderKey key{client_id, order_id};
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  purge_expired_unlocked(now);

  const auto existing = entries_.find(key);
  if (existing != entries_.end()) {
    return existing->second.completed ? Reservation::completed
                                      : Reservation::in_flight;
  }

  const auto owner = owners_.find(order_id);
  if (owner != owners_.end()) {
    if (owner->second != client_id) {
      return Reservation::ownership_conflict;
    }
    // The owner index and entry map are maintained together. If a stale
    // owner is ever observed, clear it rather than blocking a valid retry.
    owners_.erase(owner);
  }

  if (entries_.size() >= config_.max_entries) {
    return Reservation::capacity_exhausted;
  }

  entries_.emplace(std::move(key), Entry{});
  owners_.emplace(std::move(order_id), client_id);
  return Reservation::reserved;
}

ClientOrderRegistry::Reservation ClientOrderRegistry::reserve(
    const LegacyClientOrderKey& key) {
  return reserve(key.client_id, key.client_order_id);
}

void ClientOrderRegistry::complete(std::uint64_t client_id,
                                   std::string_view client_order_id,
                                   std::string_view response) {
  if (!valid_identifier(client_order_id)) return;

  LegacyClientOrderKey key{client_id, std::string(client_order_id)};
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  purge_expired_unlocked(now);

  const auto iterator = entries_.find(key);
  if (iterator == entries_.end() || iterator->second.completed) return;

  iterator->second.completed = true;
  iterator->second.completed_at = now;
  iterator->second.response.reset();
  if (!response.empty() && response.size() <= config_.max_response_bytes) {
    iterator->second.response.emplace(response);
  }
}

void ClientOrderRegistry::complete(const LegacyClientOrderKey& key,
                                   std::string_view response) {
  complete(key.client_id, key.client_order_id, response);
}

std::optional<std::string> ClientOrderRegistry::cached_response(
    std::uint64_t client_id, std::string_view client_order_id) const {
  if (!valid_identifier(client_order_id)) return std::nullopt;

  const LegacyClientOrderKey key{client_id, std::string(client_order_id)};
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  const auto iterator = entries_.find(key);
  if (iterator == entries_.end() || expired(iterator->second, now) ||
      !iterator->second.completed || !iterator->second.response.has_value()) {
    return std::nullopt;
  }
  return iterator->second.response;
}

std::optional<std::string> ClientOrderRegistry::cached_response(
    const LegacyClientOrderKey& key) const {
  return cached_response(key.client_id, key.client_order_id);
}

void ClientOrderRegistry::release(std::uint64_t client_id,
                                  std::string_view client_order_id) {
  if (!valid_identifier(client_order_id)) return;

  const LegacyClientOrderKey key{client_id, std::string(client_order_id)};
  std::lock_guard lock(mutex_);
  const auto iterator = entries_.find(key);
  if (iterator != entries_.end()) {
    erase_unlocked(iterator);
  }
}

void ClientOrderRegistry::release(const LegacyClientOrderKey& key) {
  release(key.client_id, key.client_order_id);
}

std::size_t ClientOrderRegistry::purge_expired() {
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  return purge_expired_unlocked(now);
}

std::size_t ClientOrderRegistry::size() const {
  std::lock_guard lock(mutex_);
  return entries_.size();
}

}  // namespace hyperliquid
