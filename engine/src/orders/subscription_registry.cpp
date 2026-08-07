#include "subscription_registry.hpp"

#include <algorithm>
#include <functional>
#include <utility>

namespace hyperliquid {

std::size_t SubscriptionKeyHash::operator()(
    const SubscriptionKey& key) const noexcept {
  const std::size_t client_hash = std::hash<SubscriptionClientId>{}(key.client_id);
  const std::size_t account_hash = std::hash<std::string>{}(key.account);
  constexpr std::size_t mixing_constant =
      static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
  return client_hash ^ (account_hash + mixing_constant +
                        (client_hash << 6U) + (client_hash >> 2U));
}

std::string_view to_string(SubscriptionStatus status) noexcept {
  switch (status) {
    case SubscriptionStatus::subscribed: return "subscribed";
    case SubscriptionStatus::already_subscribed: return "already_subscribed";
    case SubscriptionStatus::unsubscribed: return "unsubscribed";
    case SubscriptionStatus::not_subscribed: return "not_subscribed";
    case SubscriptionStatus::unauthorized: return "unauthorized";
    case SubscriptionStatus::capacity_exhausted: return "capacity_exhausted";
    case SubscriptionStatus::invalid_client_id: return "invalid_client_id";
    case SubscriptionStatus::invalid_account: return "invalid_account";
  }
  return "invalid_account";
}

std::string_view to_string(SubscriptionError error) noexcept {
  switch (error) {
    case SubscriptionError::none: return "none";
    case SubscriptionError::unauthorized: return "unauthorized";
    case SubscriptionError::capacity_exhausted: return "capacity_exhausted";
    case SubscriptionError::invalid_client_id: return "invalid_client_id";
    case SubscriptionError::invalid_account: return "invalid_account";
  }
  return "invalid_account";
}

std::string_view to_string(AuthorizationStatus status) noexcept {
  switch (status) {
    case AuthorizationStatus::authorized: return "authorized";
    case AuthorizationStatus::already_authorized: return "already_authorized";
    case AuthorizationStatus::revoked: return "revoked";
    case AuthorizationStatus::not_authorized: return "not_authorized";
    case AuthorizationStatus::invalid_client_id: return "invalid_client_id";
    case AuthorizationStatus::invalid_account: return "invalid_account";
  }
  return "invalid_account";
}

SubscriptionError error_for(SubscriptionStatus status) noexcept {
  switch (status) {
    case SubscriptionStatus::subscribed:
    case SubscriptionStatus::already_subscribed:
    case SubscriptionStatus::unsubscribed:
    case SubscriptionStatus::not_subscribed:
      return SubscriptionError::none;
    case SubscriptionStatus::unauthorized:
      return SubscriptionError::unauthorized;
    case SubscriptionStatus::capacity_exhausted:
      return SubscriptionError::capacity_exhausted;
    case SubscriptionStatus::invalid_client_id:
      return SubscriptionError::invalid_client_id;
    case SubscriptionStatus::invalid_account:

      return SubscriptionError::invalid_account;
  }
  return SubscriptionError::invalid_account;
}
SubscriptionRegistry::SubscriptionRegistry() : SubscriptionRegistry(Config{}) {}

SubscriptionRegistry::SubscriptionRegistry(Config config)
    : config_(std::move(config)) {}

SubscriptionRegistry::SubscriptionRegistry(
    std::size_t max_subscriptions_per_client)
    : SubscriptionRegistry(Config{max_subscriptions_per_client}) {}

bool SubscriptionRegistry::valid_account(std::string_view account) noexcept {
  return !account.empty();
}

bool SubscriptionRegistry::valid_client_id(
    SubscriptionClientId /*client_id*/) noexcept {
  // Client id zero is a valid opaque transport identifier. Validation is kept
  // as a named seam so callers receive a stable error vocabulary if the
  // identifier policy changes later.
  return true;
}

SubscriptionKey SubscriptionRegistry::key(SubscriptionClientId client_id,
                                           std::string_view account) {
  return SubscriptionKey{client_id, std::string(account)};
}

AuthorizationStatus SubscriptionRegistry::authorize(
    SubscriptionClientId client_id, std::string_view account) {
  if (!valid_client_id(client_id)) {
    return AuthorizationStatus::invalid_client_id;
  }
  if (!valid_account(account)) {
    return AuthorizationStatus::invalid_account;
  }

  std::lock_guard lock(mutex_);
  const auto [iterator, inserted] = authorized_.insert(key(client_id, account));
  (void)iterator;
  return inserted ? AuthorizationStatus::authorized
                  : AuthorizationStatus::already_authorized;
}

AuthorizationStatus SubscriptionRegistry::revoke(
    SubscriptionClientId client_id, std::string_view account) {
  if (!valid_client_id(client_id)) {
    return AuthorizationStatus::invalid_client_id;
  }
  if (!valid_account(account)) {
    return AuthorizationStatus::invalid_account;
  }

  std::lock_guard lock(mutex_);
  const SubscriptionKey lookup = key(client_id, account);
  const auto authorization = authorized_.find(lookup);
  if (authorization == authorized_.end()) {
    return AuthorizationStatus::not_authorized;
  }

  authorized_.erase(authorization);
  // Revocation immediately removes access, even if the caller does not issue
  // a separate unsubscribe operation.
  subscriptions_.erase(lookup);
  return AuthorizationStatus::revoked;
}

SubscriptionStatus SubscriptionRegistry::subscribe(
    SubscriptionClientId client_id, std::string_view account) {
  if (!valid_client_id(client_id)) {
    return SubscriptionStatus::invalid_client_id;
  }
  if (!valid_account(account)) {
    return SubscriptionStatus::invalid_account;
  }

  std::lock_guard lock(mutex_);
  const SubscriptionKey lookup = key(client_id, account);
  if (authorized_.find(lookup) == authorized_.end()) {
    return SubscriptionStatus::unauthorized;
  }
  if (subscriptions_.find(lookup) != subscriptions_.end()) {
    // Check idempotence before capacity, so a full client can still safely
    // repeat an already successful request.
    return SubscriptionStatus::already_subscribed;
  }

  std::size_t client_count = 0;
  for (const auto& subscription : subscriptions_) {
    if (subscription.client_id == client_id) {
      ++client_count;
    }
  }
  if (client_count >= config_.max_subscriptions_per_client) {
    return SubscriptionStatus::capacity_exhausted;
  }

  subscriptions_.insert(lookup);
  return SubscriptionStatus::subscribed;
}

SubscriptionStatus SubscriptionRegistry::unsubscribe(
    SubscriptionClientId client_id, std::string_view account) {
  if (!valid_client_id(client_id)) {
    return SubscriptionStatus::invalid_client_id;
  }
  if (!valid_account(account)) {
    return SubscriptionStatus::invalid_account;
  }

  std::lock_guard lock(mutex_);
  const auto erased = subscriptions_.erase(key(client_id, account));
  return erased == 0U ? SubscriptionStatus::not_subscribed
                      : SubscriptionStatus::unsubscribed;
}

bool SubscriptionRegistry::is_authorized(
    SubscriptionClientId client_id, std::string_view account) const {
  if (!valid_client_id(client_id) || !valid_account(account)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  return authorized_.find(key(client_id, account)) != authorized_.end();
}

bool SubscriptionRegistry::is_subscribed(
    SubscriptionClientId client_id, std::string_view account) const {
  if (!valid_client_id(client_id) || !valid_account(account)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  return subscriptions_.find(key(client_id, account)) != subscriptions_.end();
}

std::vector<SubscriptionKey> SubscriptionRegistry::snapshot() const {
  std::lock_guard lock(mutex_);
  std::vector<SubscriptionKey> result;
  result.reserve(subscriptions_.size());
  for (const auto& subscription : subscriptions_) {
    result.push_back(subscription);
  }
  std::sort(result.begin(), result.end(), [](const SubscriptionKey& lhs,
                                             const SubscriptionKey& rhs) {
    if (lhs.client_id != rhs.client_id) {
      return lhs.client_id < rhs.client_id;
    }
    return lhs.account < rhs.account;
  });
  return result;
}

std::vector<SubscriptionKey> SubscriptionRegistry::snapshot(
    SubscriptionClientId client_id) const {
  std::lock_guard lock(mutex_);
  std::vector<SubscriptionKey> result;
  for (const auto& subscription : subscriptions_) {
    if (subscription.client_id == client_id) {
      result.push_back(subscription);
    }
  }
  std::sort(result.begin(), result.end(),
            [](const SubscriptionKey& lhs, const SubscriptionKey& rhs) {
              return lhs.account < rhs.account;
            });
  return result;
}

std::vector<std::string> SubscriptionRegistry::list_accounts(
    SubscriptionClientId client_id) const {
  std::lock_guard lock(mutex_);
  std::vector<std::string> result;
  for (const auto& subscription : subscriptions_) {
    if (subscription.client_id == client_id) {
      result.push_back(subscription.account);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::size_t SubscriptionRegistry::size() const {
  std::lock_guard lock(mutex_);
  return subscriptions_.size();
}

std::size_t SubscriptionRegistry::size(SubscriptionClientId client_id) const {
  std::lock_guard lock(mutex_);
  std::size_t result = 0;
  for (const auto& subscription : subscriptions_) {
    if (subscription.client_id == client_id) {
      ++result;
    }
  }
  return result;
}

void SubscriptionRegistry::clear_client(SubscriptionClientId client_id) {
  std::lock_guard lock(mutex_);
  for (auto iterator = authorized_.begin(); iterator != authorized_.end();) {
    if (iterator->client_id == client_id) {
      iterator = authorized_.erase(iterator);
    } else {
      ++iterator;
    }
  }
  for (auto iterator = subscriptions_.begin(); iterator != subscriptions_.end();) {
    if (iterator->client_id == client_id) {
      iterator = subscriptions_.erase(iterator);
    } else {
      ++iterator;
    }
  }
}

}  // namespace hyperliquid
