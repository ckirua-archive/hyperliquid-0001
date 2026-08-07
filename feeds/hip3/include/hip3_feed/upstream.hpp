#pragma once

#include "hip3_feed/serve.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace hip3_feed {

struct UpstreamConfig {
  std::string info_url;
  std::string ws_url;
  std::string dex;
};

/// Public info discovery + public WS ingest. No keys, no orders.
[[nodiscard]] bool run_upstream(const UpstreamConfig& config, ServeHub& hub,
                                std::shared_ptr<std::atomic<bool>> ready,
                                const std::atomic<bool>& stop);

}  // namespace hip3_feed
