#pragma once

#include <cstdint>

namespace central {

struct FenceToken {
  std::uint64_t fence_epoch{};
  std::uint64_t fence_counter{};

  friend bool operator==(const FenceToken&, const FenceToken&) = default;
};

}  // namespace central
