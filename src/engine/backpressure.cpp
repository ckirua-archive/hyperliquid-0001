#include <algorithm>
#include "backpressure.hpp"

#include <cmath>
#include <functional>
#include <stdexcept>
#include <utility>

namespace central {

BackpressureController::TokenBucket::TokenBucket(double rate, double capacity)
    : rate_(rate),
      capacity_(capacity),
      tokens_(capacity),
      last_(Clock::now()) {
  if (!std::isfinite(rate) || rate < 0.0 || !std::isfinite(capacity) ||
      capacity <= 0.0) {
    throw std::invalid_argument("invalid backpressure rate configuration");
  }
}

void BackpressureController::TokenBucket::refill(Clock::time_point now) noexcept {
  const auto elapsed = std::chrono::duration<double>(now - last_).count();
  if (elapsed > 0.0) {
    tokens_ = std::min(capacity_, tokens_ + elapsed * rate_);
  }
  last_ = now;
}

bool BackpressureController::TokenBucket::available(
    Clock::time_point now) noexcept {
  refill(now);
  return tokens_ >= 1.0;
}

std::size_t BackpressureController::AccountKeyHash::operator()(
    const AccountKey& key) const noexcept {
  if (key.is_client) {
    return std::hash<std::uint64_t>{}(key.client_id) ^
           (static_cast<std::size_t>(0x9e3779b9U) +
            (std::hash<std::uint64_t>{}(key.client_id) << 6U) +
            (std::hash<std::uint64_t>{}(key.client_id) >> 2U));
  }
  return std::hash<std::string>{}(key.account);
}

void BackpressureController::validate(const Config& config) {
  if (!std::isfinite(config.global_rate) || config.global_rate < 0.0 ||
      !std::isfinite(config.global_burst) || config.global_burst <= 0.0 ||
      !std::isfinite(config.account_rate) || config.account_rate < 0.0 ||
      !std::isfinite(config.account_burst) || config.account_burst <= 0.0 ||
      config.max_pending == 0U) {
    throw std::invalid_argument("invalid backpressure configuration");
  }
}

BackpressureController::BackpressureController(Config config)
    : config_(std::move(config)),
      global_bucket_(config_.global_rate, config_.global_burst) {
  validate(config_);
}

BackpressureController::BackpressureController(double global_rate,
                                               double global_burst,
                                               double account_rate,
                                               double account_burst,
                                               std::size_t max_pending)
    : BackpressureController(
          Config{global_rate, global_burst, account_rate, account_burst,
                 max_pending}) {}

AdmissionResult BackpressureController::admit(std::string_view account) {
  AccountKey key;
  key.account.assign(account.data(), account.size());
  return admit_key(std::move(key));
}

AdmissionResult BackpressureController::admit(std::uint64_t client_id) {
  AccountKey key;
  key.is_client = true;
  key.client_id = client_id;
  return admit_key(std::move(key));
}

bool BackpressureController::forget_client(std::uint64_t client_id) noexcept {
  AccountKey key;
  key.is_client = true;
  key.client_id = client_id;

  std::scoped_lock lock(mutex_);
  return account_buckets_.erase(key) != 0U;
}

AdmissionResult BackpressureController::admit_key(AccountKey key) {
  std::scoped_lock lock(mutex_);

  // Queue capacity is checked before touching either bucket. This makes a
  // full queue fail closed without consuming a token from any rate limiter.
  if (pending_ >= config_.max_pending) return AdmissionResult::queue_full;

  const auto now = Clock::now();
  if (!global_bucket_.available(now)) {
    return AdmissionResult::global_rate_limited;
  }

  auto [it, inserted] = account_buckets_.try_emplace(
      std::move(key), TokenBucket(config_.account_rate, config_.account_burst));
  (void)inserted;
  if (!it->second.available(now)) {
    return AdmissionResult::account_rate_limited;
  }

  // Both availability checks happened under the same mutex. Taking both
  // tokens and increasing pending is therefore one atomic admission.
  global_bucket_.take();
  it->second.take();
  ++pending_;
  return AdmissionResult::accepted;
}

bool BackpressureController::release() noexcept {
  std::scoped_lock lock(mutex_);
  if (pending_ == 0U) return false;
  --pending_;
  return true;
}

std::size_t BackpressureController::pending_size() const noexcept {
  std::scoped_lock lock(mutex_);
  return pending_;
}

std::size_t BackpressureController::bucket_size() const noexcept {
  std::scoped_lock lock(mutex_);
  return account_buckets_.size();
}

}  // namespace central
