#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace central {

enum class AdmissionResult {
  accepted,
  global_rate_limited,
  account_rate_limited,
  queue_full,
};

struct BackpressureConfig {
  double global_rate{100.0};
  double global_burst{20.0};
  double account_rate{100.0};
  double account_burst{20.0};
  std::size_t max_pending{128};
};

class BackpressureController final {
 public:
  using Config = BackpressureConfig;

  explicit BackpressureController(Config config);
  BackpressureController(double global_rate, double global_burst,
                         double account_rate, double account_burst,
                         std::size_t max_pending);

  BackpressureController(const BackpressureController&) = delete;
  BackpressureController& operator=(const BackpressureController&) = delete;
  BackpressureController(BackpressureController&&) = delete;
  BackpressureController& operator=(BackpressureController&&) = delete;

  // Admission records only the account/client identity. The caller retains
  // ownership of any request payload and must call release exactly once for
  // every accepted admission when the work leaves the pending queue.
  [[nodiscard]] AdmissionResult admit(std::string_view account);
  [[nodiscard]] AdmissionResult admit(std::uint64_t client_id);
  // Removes only the rate-limit bucket associated with this client. Any
  // accepted admission remains pending until its owner releases it.
  bool forget_client(std::uint64_t client_id) noexcept;

  // Releases one pending slot. Releasing when empty is a harmless no-op and
  // returns false.
  bool release() noexcept;

  [[nodiscard]] std::size_t pending_size() const noexcept;
  // Counts both string-account and numeric-client buckets.
  [[nodiscard]] std::size_t bucket_size() const noexcept;
  [[nodiscard]] const Config& config() const noexcept { return config_; }

 private:
  using Clock = std::chrono::steady_clock;

  class TokenBucket {
   public:
    TokenBucket() = default;
    TokenBucket(double rate, double capacity);

    [[nodiscard]] bool available(Clock::time_point now) noexcept;
    void take() noexcept { tokens_ -= 1.0; }

   private:
    void refill(Clock::time_point now) noexcept;

    double rate_{0.0};
    double capacity_{1.0};
    double tokens_{1.0};
    Clock::time_point last_{};
  };

  struct AccountKey {
    bool is_client{false};
    std::uint64_t client_id{0};
    std::string account;

    friend bool operator==(const AccountKey& lhs, const AccountKey& rhs) {
      return lhs.is_client == rhs.is_client &&
             (lhs.is_client ? lhs.client_id == rhs.client_id
                            : lhs.account == rhs.account);
    }
  };

  struct AccountKeyHash {
    [[nodiscard]] std::size_t operator()(const AccountKey& key) const noexcept;
  };

  [[nodiscard]] AdmissionResult admit_key(AccountKey key);
  static void validate(const Config& config);

  Config config_;
  TokenBucket global_bucket_;
  mutable std::mutex mutex_;
  std::unordered_map<AccountKey, TokenBucket, AccountKeyHash> account_buckets_;
  std::size_t pending_{0};
};

}  // namespace central
