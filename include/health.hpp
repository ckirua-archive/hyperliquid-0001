#pragma once

#include "startup_lifecycle.hpp"

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <string>

namespace central {

enum class HealthRoute : std::uint8_t { live, ready };

// HTTP status and body are derived from one immutable coordinator publication.
// Keeping them together prevents a readiness transition between separate
// predicate and serialization calls.
struct HealthResponse {
  int status{503};
  std::string body;
};

class HealthState final {
 public:
  using ImmutableLifecycleSnapshot =
      std::shared_ptr<const LifecycleSnapshot>;

  static constexpr std::size_t max_json_size = 4096U;

  explicit HealthState(ImmutableLifecycleSnapshot snapshot) noexcept;
  HealthState(const HealthState&) = delete;
  HealthState& operator=(const HealthState&) = delete;
  HealthState(HealthState&&) = delete;
  HealthState& operator=(HealthState&&) = delete;

  // Installs one authoritative coordinator publication. Older lifecycle,
  // dependency, fence, or publication generations are rejected atomically.
  [[nodiscard]] bool publish_lifecycle_snapshot(
      ImmutableLifecycleSnapshot snapshot) noexcept;
  [[nodiscard]] ImmutableLifecycleSnapshot lifecycle_snapshot() const
      noexcept;

  // Both fields are computed from exactly one acquired snapshot. No account,
  // fence value, credential, request identity, raw response, or exception text
  // is exposed.
  [[nodiscard]] HealthResponse response(HealthRoute route) const;

 private:
  std::atomic<std::shared_ptr<const LifecycleSnapshot>> lifecycle_snapshot_;
};

}  // namespace central
