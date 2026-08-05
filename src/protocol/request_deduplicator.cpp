#include "request_deduplicator.hpp"

#include <functional>
#include <utility>

namespace hyperliquid {

std::size_t LegacyRequestKeyHash::operator()(const LegacyRequestKey& key) const noexcept {
  const std::size_t client_hash = std::hash<std::uint64_t>{}(key.client_id);
  const std::size_t request_hash = std::hash<std::string>{}(key.request_id);
  constexpr std::size_t mixing_constant =
      static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
  return client_hash ^ (request_hash + mixing_constant + (client_hash << 6U) +
                        (client_hash >> 2U));
}

std::string_view to_string(Reservation status) noexcept {
  switch (status) {
    case Reservation::reserved: return "reserved";
    case Reservation::in_flight: return "in_flight";
    case Reservation::completed: return "completed";
    case Reservation::capacity_exhausted: return "capacity_exhausted";
  }
  return "capacity_exhausted";
}

RequestDeduplicator::RequestDeduplicator(Config config)
    : config_(std::move(config)) {}

RequestDeduplicator::RequestDeduplicator(std::size_t max_entries, Duration ttl)
    : RequestDeduplicator(Config{max_entries, ttl}) {}

bool RequestDeduplicator::expired(const Entry& entry,
                                  Clock::time_point now) const noexcept {
  if (!entry.completed) return false;
  if (config_.ttl <= Duration::zero()) return true;
  return now >= entry.completed_at && now - entry.completed_at >= config_.ttl;
}

std::size_t RequestDeduplicator::purge_expired_unlocked(
    Clock::time_point now) noexcept {
  std::size_t removed = 0;
  for (auto iterator = entries_.begin(); iterator != entries_.end();) {
    if (!expired(iterator->second, now)) {
      ++iterator;
      continue;
    }
    iterator = entries_.erase(iterator);
    ++removed;
  }
  return removed;
}

Reservation RequestDeduplicator::reserve(const LegacyRequestKey& key) {
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  purge_expired_unlocked(now);

  const auto existing = entries_.find(key);
  if (existing != entries_.end()) {
    return existing->second.completed ? Reservation::completed
                                      : Reservation::in_flight;
  }
  if (entries_.size() >= config_.max_entries) {
    return Reservation::capacity_exhausted;
  }

  entries_.emplace(key, Entry{});
  return Reservation::reserved;
}

Reservation RequestDeduplicator::reserve(std::uint64_t client_id,
                                          std::string_view request_id) {
  return reserve(LegacyRequestKey{client_id, std::string(request_id)});
}

void RequestDeduplicator::complete_impl(
    const LegacyRequestKey& key, std::optional<std::string> response) {
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  purge_expired_unlocked(now);

  const auto iterator = entries_.find(key);
  if (iterator == entries_.end() || iterator->second.completed) return;
  iterator->second.completed = true;
  iterator->second.completed_at = now;
  if (response.has_value() &&
      response->size() <= kMaxCachedResponseBytes) {
    iterator->second.response = std::move(*response);
  }
}

void RequestDeduplicator::complete(const LegacyRequestKey& key) {
  complete_impl(key, std::nullopt);
}

void RequestDeduplicator::complete(const LegacyRequestKey& key,
                                   std::string response) {
  complete_impl(key, std::move(response));
}

void RequestDeduplicator::complete(std::uint64_t client_id,
                                   std::string_view request_id) {
  complete(LegacyRequestKey{client_id, std::string(request_id)});
}

void RequestDeduplicator::complete(std::uint64_t client_id,
                                   std::string_view request_id,
                                   std::string response) {
  complete(LegacyRequestKey{client_id, std::string(request_id)}, std::move(response));
}

std::optional<std::string> RequestDeduplicator::cached_response(
    const LegacyRequestKey& key) const {
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  const auto iterator = entries_.find(key);
  if (iterator == entries_.end() || expired(iterator->second, now) ||
      !iterator->second.response.has_value()) {
    return std::nullopt;
  }
  return iterator->second.response;
}

std::optional<std::string> RequestDeduplicator::cached_response(
    std::uint64_t client_id, std::string_view request_id) const {
  return cached_response(LegacyRequestKey{client_id, std::string(request_id)});
}

void RequestDeduplicator::release(const LegacyRequestKey& key) {
  std::lock_guard lock(mutex_);
  entries_.erase(key);
}

void RequestDeduplicator::release(std::uint64_t client_id,
                                  std::string_view request_id) {
  release(LegacyRequestKey{client_id, std::string(request_id)});
}

std::size_t RequestDeduplicator::purge_expired() {
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(mutex_);
  return purge_expired_unlocked(now);
}

std::size_t RequestDeduplicator::size() const {
  std::lock_guard lock(mutex_);
  return entries_.size();
}
std::size_t RequestDeduplicator::max_entries() const noexcept {
  return config_.max_entries;
}

}  // namespace hyperliquid
