#pragma once

#include <cstdint>
#include <string>

namespace hip3_feed {

struct Config {
  std::string info_url{"https://api.hyperliquid-testnet.xyz/info"};
  std::string ws_url{"wss://api.hyperliquid-testnet.xyz/ws"};
  std::string dex{};
  std::string serve_host{"127.0.0.1"};
  std::uint16_t serve_port{9100};
  std::string health_host{"127.0.0.1"};
  std::uint16_t health_port{9101};
  bool offline{false};
};

[[nodiscard]] Config parse_config(int argc, char** argv);

}  // namespace hip3_feed
