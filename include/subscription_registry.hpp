#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace hyperliquid {

using SubscriptionClientId = std::uint64_t;

// A subscription is deliberately limited to the routing identity. It never
// contains a private key, signature, or signed request body.
struct SubscriptionKey {
  SubscriptionClientId client_id{0};
  std::string account;

  friend bool operator==(const SubscriptionKey&, const SubscriptionKey&) =
      default;
};

struct SubscriptionKeyHash {
  [[nodiscard]] std::size_t operator()(const SubscriptionKey& key) const
      noexcept;
};

// Outcomes are returned directly by subscribe/unsubscribe. Error outcomes are
// included in this deterministic vocabulary so callers do not have to infer a
// failure from a boolean.
enum class SubscriptionStatus {
  subscribed,
  already_subscribed,
  unsubscribed,
  not_subscribed,
  unauthorized,
  capacity_exhausted,
  invalid_client_id,
  invalid_account,
};

// The error category corresponding to a failed SubscriptionStatus. Successful
// and idempotent operations map to none.
enum class SubscriptionError {
  none,
  unauthorized,
  capacity_exhausted,
  invalid_client_id,
  invalid_account,
};

// Authorization changes have their own status vocabulary. Authorization is
// represented only by a client/account pair; the caller is responsible for
// authenticating the account before calling authorize().
enum class AuthorizationStatus {
  authorized,
  already_authorized,
  revoked,
  not_authorized,
  invalid_client_id,
  invalid_account,
};

[[nodiscard]] std::string_view to_string(SubscriptionStatus status) noexcept;
[[nodiscard]] std::string_view to_string(SubscriptionError error) noexcept;
[[nodiscard]] std::string_view to_string(AuthorizationStatus status) noexcept;
[[nodiscard]] SubscriptionError error_for(SubscriptionStatus status) noexcept;

class SubscriptionRegistry final {
 public:
  struct Config {
    // Zero is valid and means that every new subscription is rejected. This
    // makes a misconfigured limit fail closed rather than bypassing the bound.
    std::size_t max_subscriptions_per_client{64};
  };

  SubscriptionRegistry();
  explicit SubscriptionRegistry(Config config);
  explicit SubscriptionRegistry(std::size_t max_subscriptions_per_client);

  SubscriptionRegistry(const SubscriptionRegistry&) = delete;
  SubscriptionRegistry& operator=(const SubscriptionRegistry&) = delete;
  SubscriptionRegistry(SubscriptionRegistry&&) = delete;
  SubscriptionRegistry& operator=(SubscriptionRegistry&&) = delete;

  // authorize() records a client/account pair after the caller has completed
  // authentication. It does not create a subscription.
  [[nodiscard]] AuthorizationStatus authorize(SubscriptionClientId client_id,
                                               std::string_view account);
  [[nodiscard]] AuthorizationStatus revoke(SubscriptionClientId client_id,
                                            std::string_view account);

  // Aliases make the lifecycle intent explicit at call sites.
  [[nodiscard]] AuthorizationStatus authorize_account(
      SubscriptionClientId client_id, std::string_view account) {
    return authorize(client_id, account);
  }
  [[nodiscard]] AuthorizationStatus revoke_account(
      SubscriptionClientId client_id, std::string_view account) {
    return revoke(client_id, account);
  }

  [[nodiscard]] SubscriptionStatus subscribe(SubscriptionClientId client_id,
                                             std::string_view account);
  [[nodiscard]] SubscriptionStatus unsubscribe(SubscriptionClientId client_id,
                                               std::string_view account);

  [[nodiscard]] bool is_authorized(SubscriptionClientId client_id,
                                    std::string_view account) const;
  [[nodiscard]] bool authorized(SubscriptionClientId client_id,
                                std::string_view account) const {
    return is_authorized(client_id, account);
  }
  [[nodiscard]] bool is_subscribed(SubscriptionClientId client_id,
                                   std::string_view account) const;
  [[nodiscard]] bool subscribed(SubscriptionClientId client_id,
                                std::string_view account) const {
    return is_subscribed(client_id, account);
  }

  // snapshot() is sorted by client id and then account, making results stable
  // regardless of the unordered-set bucket layout.
  [[nodiscard]] std::vector<SubscriptionKey> snapshot() const;
  [[nodiscard]] std::vector<SubscriptionKey> snapshot(
      SubscriptionClientId client_id) const;
  [[nodiscard]] std::vector<SubscriptionKey> list() const { return snapshot(); }

  // Returns only account identifiers for one client, sorted lexicographically.
  [[nodiscard]] std::vector<std::string> list_accounts(
      SubscriptionClientId client_id) const;

  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] std::size_t size(SubscriptionClientId client_id) const;
  [[nodiscard]] std::size_t max_subscriptions_per_client() const noexcept {
    return config_.max_subscriptions_per_client;
  }

  // Removes all subscriptions and authorizations for a client, which is useful
  // when a client connection is detached. Unknown clients are harmless.
  void clear_client(SubscriptionClientId client_id);

 private:
  using Keys = std::unordered_set<SubscriptionKey, SubscriptionKeyHash>;

  static bool valid_account(std::string_view account) noexcept;
  static bool valid_client_id(SubscriptionClientId client_id) noexcept;
  static SubscriptionKey key(SubscriptionClientId client_id,
                              std::string_view account);

  Config config_;
  mutable std::mutex mutex_;
  Keys authorized_;
  Keys subscriptions_;
};

}  // namespace hyperliquid
