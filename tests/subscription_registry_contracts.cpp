#include "subscription_registry.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

namespace {

using hyperliquid::AuthorizationStatus;
using hyperliquid::SubscriptionClientId;
using hyperliquid::SubscriptionKey;
using hyperliquid::SubscriptionRegistry;
using hyperliquid::SubscriptionStatus;

void authorize(SubscriptionRegistry& registry, SubscriptionClientId client_id,
               const std::string& account) {
  assert(registry.authorize(client_id, account) ==
         AuthorizationStatus::authorized);
}

void assert_key(const SubscriptionKey& actual, SubscriptionClientId client_id,
                const std::string& account) {
  assert(actual.client_id == client_id);
  assert(actual.account == account);
}

void test_authorization_is_required_and_subscription_is_idempotent() {
  SubscriptionRegistry registry(2);
  constexpr SubscriptionClientId client_id = 101;
  const std::string account = "acct-alpha";

  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::unauthorized);
  assert(!registry.is_authorized(client_id, account));
  assert(registry.size() == 0U);

  authorize(registry, client_id, account);
  assert(registry.is_authorized(client_id, account));
  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::subscribed);
  assert(registry.is_subscribed(client_id, account));
  assert(registry.size(client_id) == 1U);

  // Repeating a successful request does not consume another bounded slot.
  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::already_subscribed);
  assert(registry.size(client_id) == 1U);
  assert(registry.authorize(client_id, account) ==
         AuthorizationStatus::already_authorized);

  assert(registry.subscribe(client_id, "") ==
         SubscriptionStatus::invalid_account);
  assert(registry.authorize(client_id, "") ==
         AuthorizationStatus::invalid_account);
}

void test_capacity_is_per_client_and_reopens_after_unsubscribe() {
  SubscriptionRegistry registry(2);
  constexpr SubscriptionClientId client_id = 202;
  constexpr SubscriptionClientId other_client_id = 303;
  authorize(registry, client_id, "acct-charlie");
  authorize(registry, client_id, "acct-alpha");
  authorize(registry, client_id, "acct-bravo");

  assert(registry.subscribe(client_id, "acct-bravo") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(client_id, "acct-alpha") ==
         SubscriptionStatus::subscribed);
  assert(registry.size(client_id) == 2U);
  assert(registry.subscribe(client_id, "acct-charlie") ==
         SubscriptionStatus::capacity_exhausted);
  assert(registry.size(client_id) == 2U);

  // Capacity is checked after authorization and after duplicate detection.
  assert(registry.subscribe(client_id, "acct-bravo") ==
         SubscriptionStatus::already_subscribed);
  assert(registry.unsubscribe(client_id, "acct-alpha") ==
         SubscriptionStatus::unsubscribed);
  assert(registry.size(client_id) == 1U);
  assert(registry.subscribe(client_id, "acct-charlie") ==
         SubscriptionStatus::subscribed);
  assert(registry.size(client_id) == 2U);

  // The bound applies independently to each client.
  authorize(registry, other_client_id, "acct-alpha");
  assert(registry.subscribe(other_client_id, "acct-alpha") ==
         SubscriptionStatus::subscribed);
  assert(registry.size(other_client_id) == 1U);
  assert(registry.size() == 3U);

  // A zero bound fails closed even for an authorized account.
  SubscriptionRegistry zero_capacity(0);
  authorize(zero_capacity, 404, "acct-zero-bound");
  assert(zero_capacity.subscribe(404, "acct-zero-bound") ==
         SubscriptionStatus::capacity_exhausted);
  assert(zero_capacity.size() == 0U);
}

void test_unsubscribe_and_revoke_remove_access_and_state() {
  SubscriptionRegistry registry;
  constexpr SubscriptionClientId client_id = 505;
  const std::string account = "acct-delta";
  authorize(registry, client_id, account);

  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::subscribed);
  assert(registry.unsubscribe(client_id, account) ==
         SubscriptionStatus::unsubscribed);
  assert(registry.unsubscribe(client_id, account) ==
         SubscriptionStatus::not_subscribed);
  assert(registry.is_authorized(client_id, account));

  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::subscribed);
  assert(registry.revoke(client_id, account) == AuthorizationStatus::revoked);
  assert(!registry.is_authorized(client_id, account));
  assert(!registry.is_subscribed(client_id, account));
  assert(registry.size(client_id) == 0U);
  assert(registry.unsubscribe(client_id, account) ==
         SubscriptionStatus::not_subscribed);
  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::unauthorized);
  assert(registry.revoke(client_id, account) ==
         AuthorizationStatus::not_authorized);

  // Revocation is reversible only through a fresh authorization.
  authorize(registry, client_id, account);
  assert(registry.subscribe(client_id, account) ==
         SubscriptionStatus::subscribed);
}

void test_snapshots_are_sorted_and_account_views_are_stable() {
  SubscriptionRegistry registry;
  constexpr SubscriptionClientId first_client = 7;
  constexpr SubscriptionClientId second_client = 31;

  authorize(registry, second_client, "acct-zulu");
  authorize(registry, first_client, "acct-bravo");
  authorize(registry, second_client, "acct-alpha");
  authorize(registry, second_client, "acct-mike");
  assert(registry.subscribe(second_client, "acct-zulu") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(first_client, "acct-bravo") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(second_client, "acct-mike") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(second_client, "acct-alpha") ==
         SubscriptionStatus::subscribed);

  const std::vector<SubscriptionKey> all = registry.snapshot();
  assert(all.size() == 4U);
  assert_key(all[0], first_client, "acct-bravo");
  assert_key(all[1], second_client, "acct-alpha");
  assert_key(all[2], second_client, "acct-mike");
  assert_key(all[3], second_client, "acct-zulu");

  const std::vector<SubscriptionKey> client_snapshot =
      registry.snapshot(second_client);
  assert(client_snapshot.size() == 3U);
  assert_key(client_snapshot[0], second_client, "acct-alpha");
  assert_key(client_snapshot[1], second_client, "acct-mike");
  assert_key(client_snapshot[2], second_client, "acct-zulu");

  const std::vector<std::string> accounts =
      registry.list_accounts(second_client);
  assert((accounts ==
          std::vector<std::string>{"acct-alpha", "acct-mike", "acct-zulu"}));
  assert(registry.list_accounts(9999).empty());
}

void test_clear_client_removes_authorizations_and_subscriptions() {
  SubscriptionRegistry registry;
  constexpr SubscriptionClientId cleared_client = 606;
  constexpr SubscriptionClientId retained_client = 707;

  authorize(registry, cleared_client, "acct-one");
  authorize(registry, cleared_client, "acct-two");
  authorize(registry, retained_client, "acct-one");
  assert(registry.subscribe(cleared_client, "acct-one") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(cleared_client, "acct-two") ==
         SubscriptionStatus::subscribed);
  assert(registry.subscribe(retained_client, "acct-one") ==
         SubscriptionStatus::subscribed);

  registry.clear_client(9999);  // Unknown clients are harmless.
  assert(registry.size() == 3U);
  registry.clear_client(cleared_client);

  assert(registry.size() == 1U);
  assert(registry.size(cleared_client) == 0U);
  assert(registry.snapshot(cleared_client).empty());
  assert(!registry.is_authorized(cleared_client, "acct-one"));
  assert(!registry.is_authorized(cleared_client, "acct-two"));
  assert(!registry.is_subscribed(cleared_client, "acct-one"));
  assert(registry.is_authorized(retained_client, "acct-one"));
  assert(registry.is_subscribed(retained_client, "acct-one"));

  // Clearing authorization means the same account can no longer subscribe
  // until explicitly authorized again.
  assert(registry.subscribe(cleared_client, "acct-one") ==
         SubscriptionStatus::unauthorized);
  authorize(registry, cleared_client, "acct-one");
  assert(registry.subscribe(cleared_client, "acct-one") ==
         SubscriptionStatus::subscribed);
}

void test_same_subscription_operations_are_atomic_under_concurrency() {
  SubscriptionRegistry registry(1);
  constexpr SubscriptionClientId client_id = 808;
  const std::string account = "acct-concurrent";
  authorize(registry, client_id, account);

  constexpr std::size_t worker_count = 32;
  std::vector<SubscriptionStatus> subscribe_results(worker_count);
  std::vector<std::thread> subscribers;
  subscribers.reserve(worker_count);
  for (std::size_t i = 0; i < worker_count; ++i) {
    subscribers.emplace_back([&registry, &subscribe_results, i, client_id,
                              &account] {
      subscribe_results[i] = registry.subscribe(client_id, account);
    });
  }
  for (auto& worker : subscribers) {
    worker.join();
  }

  assert(std::count(subscribe_results.begin(), subscribe_results.end(),
                    SubscriptionStatus::subscribed) == 1);
  assert(std::count(subscribe_results.begin(), subscribe_results.end(),
                    SubscriptionStatus::already_subscribed) ==
         worker_count - 1);
  assert(registry.size(client_id) == 1U);

  std::vector<SubscriptionStatus> unsubscribe_results(worker_count);
  std::vector<std::thread> unsubscribers;
  unsubscribers.reserve(worker_count);
  for (std::size_t i = 0; i < worker_count; ++i) {
    unsubscribers.emplace_back([&registry, &unsubscribe_results, i, client_id,
                                &account] {
      unsubscribe_results[i] = registry.unsubscribe(client_id, account);
    });
  }
  for (auto& worker : unsubscribers) {
    worker.join();
  }

  assert(std::count(unsubscribe_results.begin(), unsubscribe_results.end(),
                    SubscriptionStatus::unsubscribed) == 1);
  assert(std::count(unsubscribe_results.begin(), unsubscribe_results.end(),
                    SubscriptionStatus::not_subscribed) == worker_count - 1);
  assert(registry.size(client_id) == 0U);
  assert(registry.is_authorized(client_id, account));
}

}  // namespace

int main() {
  test_authorization_is_required_and_subscription_is_idempotent();
  test_capacity_is_per_client_and_reopens_after_unsubscribe();
  test_unsubscribe_and_revoke_remove_access_and_state();
  test_snapshots_are_sorted_and_account_views_are_stable();
  test_clear_client_removes_authorizations_and_subscriptions();
  test_same_subscription_operations_are_atomic_under_concurrency();
}
