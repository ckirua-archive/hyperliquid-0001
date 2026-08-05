#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <optional>
#include <unordered_map>
namespace hyperliquid {

// Only identifiers are retained. In particular, a signed request payload is
// never part of this key or of the deduplicator's state.
struct LegacyRequestKey {
  std::uint64_t client_id{0};
  std::string request_id;

  friend bool operator==(const LegacyRequestKey&, const LegacyRequestKey&) = default;
};

struct LegacyRequestKeyHash {
  [[nodiscard]] std::size_t operator()(const LegacyRequestKey& key) const noexcept;
};

enum class Reservation {
  reserved,
  in_flight,
  completed,
  capacity_exhausted,
};

[[nodiscard]] std::string_view to_string(Reservation status) noexcept;

class RequestDeduplicator final {
 public:
  using Clock = std::chrono::steady_clock;
  using Duration = Clock::duration;
  using Reservation = hyperliquid::Reservation;

  struct Config {
    std::size_t max_entries{1024};
    Duration ttl{std::chrono::minutes(5)};
  };

  explicit RequestDeduplicator(Config config);
  RequestDeduplicator(std::size_t max_entries, Duration ttl);

  RequestDeduplicator(const RequestDeduplicator&) = delete;
  RequestDeduplicator& operator=(const RequestDeduplicator&) = delete;
  RequestDeduplicator(RequestDeduplicator&&) = delete;
  RequestDeduplicator& operator=(RequestDeduplicator&&) = delete;

  // Reserves a new key, or reports why an existing reservation cannot be
  // reused. The map stores only client_id and request_id.
  [[nodiscard]] Reservation reserve(const LegacyRequestKey& key);
  [[nodiscard]] Reservation reserve(std::uint64_t client_id,
                                     std::string_view request_id);

  // Marks an in-flight key as completed. Completion starts the TTL. Unknown
  // keys and already-completed keys are harmless no-ops. The response
  // overload caches only bounded response JSON.
  void complete(const LegacyRequestKey& key);
  void complete(const LegacyRequestKey& key, std::string response);
  void complete(std::uint64_t client_id, std::string_view request_id);
  void complete(std::uint64_t client_id, std::string_view request_id,
                std::string response);

  // Returns a bounded completed response while its completion marker is
  // alive. A missing response, in-flight key, or expired marker returns nullopt.
  [[nodiscard]] std::optional<std::string> cached_response(
      const LegacyRequestKey& key) const;
  [[nodiscard]] std::optional<std::string> cached_response(
      std::uint64_t client_id, std::string_view request_id) const;

  // Releases an in-flight key without retaining a completed marker. Unknown
  // keys and already-expired keys are harmless no-ops.
  void release(const LegacyRequestKey& key);
  void release(std::uint64_t client_id, std::string_view request_id);

  // Removes completed markers whose TTL has elapsed and returns the number
  // removed. In-flight reservations are never expired implicitly.
  [[nodiscard]] std::size_t purge_expired();
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] std::size_t max_entries() const noexcept;

 private:
  static constexpr std::size_t kMaxCachedResponseBytes{4096};

  struct Entry {
    bool completed{false};
    Clock::time_point completed_at{};
    std::optional<std::string> response;
  };

  using Entries = std::unordered_map<LegacyRequestKey, Entry, LegacyRequestKeyHash>;

  void complete_impl(const LegacyRequestKey& key,
                     std::optional<std::string> response);
  [[nodiscard]] bool expired(const Entry& entry,
                             Clock::time_point now) const noexcept;
  std::size_t purge_expired_unlocked(Clock::time_point now) noexcept;

  Config config_;
  mutable std::mutex mutex_;
  Entries entries_;
};

}  // namespace hyperliquid
