#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hyperliquid {

// Only the client identity is retained. Signed payloads, signatures, and
// private credentials are deliberately absent from this type and the registry.
struct LegacyClientOrderKey {
  std::uint64_t client_id{0};
  std::string client_order_id;

  friend bool operator==(const LegacyClientOrderKey&,
                         const LegacyClientOrderKey&) = default;
};

struct LegacyClientOrderKeyHash {
  [[nodiscard]] std::size_t operator()(
      const LegacyClientOrderKey& key) const noexcept;
};
using LegacyClientOrderIdentity = LegacyClientOrderKey;
using LegacyClientOrderIdentityHash = LegacyClientOrderKeyHash;

enum class ClientOrderReservation {
  reserved,
  in_flight,
  completed,
  ownership_conflict,
  conflict = ownership_conflict,
  owner_conflict = ownership_conflict,
  capacity_exhausted,
  invalid_identifier,
};

using ClientOrderStatus = ClientOrderReservation;
using ClientOrderReservationStatus = ClientOrderReservation;

[[nodiscard]] std::string_view to_string(ClientOrderReservation status) noexcept;

class ClientOrderRegistry final {
 public:
  using Clock = std::chrono::steady_clock;
  using Duration = Clock::duration;
  using Reservation = ClientOrderReservation;
  using Status = ClientOrderReservation;

  struct Config {
    std::size_t max_entries{1024};
    Duration ttl{std::chrono::minutes(5)};
    std::size_t max_response_bytes{4096};
    // Client commands are bounded before this registry is called. This limit
    // keeps direct callers from turning identity storage into an unbounded
    // allocation while retaining the three primary configuration fields above.
    std::size_t max_client_order_id_bytes{256};
  };

  ClientOrderRegistry();
  explicit ClientOrderRegistry(Config config);
  ClientOrderRegistry(std::size_t max_entries, Duration ttl,
                      std::size_t max_response_bytes = 4096);

  ClientOrderRegistry(const ClientOrderRegistry&) = delete;
  ClientOrderRegistry& operator=(const ClientOrderRegistry&) = delete;
  ClientOrderRegistry(ClientOrderRegistry&&) = delete;
  ClientOrderRegistry& operator=(ClientOrderRegistry&&) = delete;

  // Atomically reserves the identity. A matching in-flight or completed
  // identity is reported as such; an order ID owned by another client is a
  // conflict. No identifier is copied until all bounds and ownership checks
  // have succeeded.
  [[nodiscard]] Reservation reserve(std::uint64_t client_id,
                                    std::string_view client_order_id);
  [[nodiscard]] Reservation reserve(const LegacyClientOrderKey& key);

  // Marks an in-flight identity completed and optionally retains a bounded,
  // redacted response. Unknown identities and repeated completion are no-ops.
  void complete(std::uint64_t client_id, std::string_view client_order_id,
                std::string_view response = {});
  void complete(const LegacyClientOrderKey& key,
                std::string_view response = {});

  // Returns a copy of the bounded cached response, if one was retained for a
  // completed identity. In-flight and unknown identities return nullopt.
  [[nodiscard]] std::optional<std::string> cached_response(
      std::uint64_t client_id, std::string_view client_order_id) const;
  [[nodiscard]] std::optional<std::string> cached_response(
      const LegacyClientOrderKey& key) const;

  // Releases an identity so it can be retried. This intentionally removes a
  // completed marker as well as an in-flight marker; callers use complete()
  // for definitive responses and release() only for retryable failures.
  void release(std::uint64_t client_id, std::string_view client_order_id);
  void release(const LegacyClientOrderKey& key);

  // Removes completed identities whose TTL has elapsed. In-flight entries are
  // never implicitly expired.
  [[nodiscard]] std::size_t purge_expired();

  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] std::size_t max_entries() const noexcept {
    return config_.max_entries;
  }
  [[nodiscard]] Duration ttl() const noexcept { return config_.ttl; }
  [[nodiscard]] std::size_t max_response_bytes() const noexcept {
    return config_.max_response_bytes;
  }
  [[nodiscard]] std::size_t max_client_order_id_bytes() const noexcept {
    return config_.max_client_order_id_bytes;
  }

 private:
  struct Entry {
    bool completed{false};
    Clock::time_point completed_at{};
    std::optional<std::string> response;
  };

  using Entries =
      std::unordered_map<LegacyClientOrderKey, Entry,
                         LegacyClientOrderKeyHash>;
  using Owners = std::unordered_map<std::string, std::uint64_t>;

  [[nodiscard]] bool expired(const Entry& entry,
                             Clock::time_point now) const noexcept;
  [[nodiscard]] bool valid_identifier(std::string_view client_order_id) const
      noexcept;
  std::size_t purge_expired_unlocked(Clock::time_point now) noexcept;
  void erase_unlocked(Entries::iterator iterator);

  Config config_;
  mutable std::mutex mutex_;
  Entries entries_;
  Owners owners_;
};

}  // namespace hyperliquid
