#include "hip3_feed/config.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hip3_feed {
namespace {

[[nodiscard]] const char* env_or(const char* key, const char* fallback) {
  const char* value = std::getenv(key);
  return (value != nullptr && value[0] != '\0') ? value : fallback;
}

[[nodiscard]] bool env_truthy(const char* key) {
  const char* value = std::getenv(key);
  if (value == nullptr || value[0] == '\0') return false;
  return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
         std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "yes") == 0;
}

void parse_host_port(std::string_view addr, std::string& host,
                     std::uint16_t& port) {
  const auto colon = addr.rfind(':');
  if (colon == std::string_view::npos || colon == 0 ||
      colon + 1 >= addr.size()) {
    throw std::runtime_error("address must be host:port");
  }
  host.assign(addr.substr(0, colon));
  const auto port_text = std::string(addr.substr(colon + 1));
  const int parsed = std::stoi(port_text);
  if (parsed <= 0 || parsed > 65535) {
    throw std::runtime_error("port out of range");
  }
  port = static_cast<std::uint16_t>(parsed);
}

void print_help() {
  std::cerr
      << "hip3-feed — public-only Hyperliquid HIP-3 market data\n\n"
      << "Options:\n"
      << "  --info-url URL       HIP3_INFO_URL (default testnet /info)\n"
      << "  --ws-url URL         HIP3_WS_URL (default testnet /ws)\n"
      << "  --dex NAME           HIP3_DEX filter (empty = discovery default)\n"
      << "  --serve-addr HOST:PORT   HIP3_SERVE_ADDR (default 127.0.0.1:9100)\n"
      << "  --health-addr HOST:PORT  HIP3_HEALTH_ADDR (default 127.0.0.1:9101)\n"
      << "  --offline            HIP3_OFFLINE=1 (no upstream)\n"
      << "  -h, --help\n";
}

}  // namespace

Config parse_config(int argc, char** argv) {
  Config config;
  config.info_url = env_or("HIP3_INFO_URL", config.info_url.c_str());
  config.ws_url = env_or("HIP3_WS_URL", config.ws_url.c_str());
  config.dex = env_or("HIP3_DEX", "");
  parse_host_port(env_or("HIP3_SERVE_ADDR", "127.0.0.1:9100"), config.serve_host,
                  config.serve_port);
  parse_host_port(env_or("HIP3_HEALTH_ADDR", "127.0.0.1:9101"),
                  config.health_host, config.health_port);
  config.offline = env_truthy("HIP3_OFFLINE");

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto require_value = [&](const char* name) -> std::string_view {
      if (i + 1 >= argc) {
        throw std::runtime_error(std::string(name) + " requires a value");
      }
      return argv[++i];
    };

    if (arg == "-h" || arg == "--help") {
      print_help();
      std::exit(0);
    }
    if (arg == "--offline") {
      config.offline = true;
      continue;
    }
    if (arg == "--info-url") {
      config.info_url = std::string(require_value("--info-url"));
      continue;
    }
    if (arg == "--ws-url") {
      config.ws_url = std::string(require_value("--ws-url"));
      continue;
    }
    if (arg == "--dex") {
      config.dex = std::string(require_value("--dex"));
      continue;
    }
    if (arg == "--serve-addr") {
      parse_host_port(require_value("--serve-addr"), config.serve_host,
                      config.serve_port);
      continue;
    }
    if (arg == "--health-addr") {
      parse_host_port(require_value("--health-addr"), config.health_host,
                      config.health_port);
      continue;
    }
    throw std::runtime_error("unknown argument: " + std::string(arg));
  }
  return config;
}

}  // namespace hip3_feed
