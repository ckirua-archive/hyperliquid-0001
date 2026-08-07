#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace hyperliquid {

// The two official Hyperliquid REST hosts.  A caller may provide an explicit
// HTTPS base URL in HttpConfig for a compatible deployment or a test fixture.
enum class Network { mainnet, testnet };

inline constexpr std::string_view mainnet_base_url =
    "https://api.hyperliquid.xyz";
inline constexpr std::string_view testnet_base_url =
    "https://api.hyperliquid-testnet.xyz";

struct HttpConfig {
  Network network{Network::mainnet};
  std::string base_url{};
  std::chrono::milliseconds timeout{std::chrono::seconds(10)};
};

enum class HttpErrorCode {
  none,
  invalid_request,
  invalid_url,
  tls_setup,
  resolve,
  connect,
  tls_handshake,
  write,
  read,
  timeout,
  http_status,
};

struct HttpResult {
  int status{0};
  std::string body{};
  HttpErrorCode error_code{HttpErrorCode::none};
  std::string error{};

  [[nodiscard]] bool ok() const noexcept {
    return error_code == HttpErrorCode::none && status >= 200 && status < 300;
  }
};

using HttpCallback = std::function<void(HttpResult)>;
using InfoCallback = HttpCallback;
using ExchangeCallback = HttpCallback;

// A synchronous HTTPS client for Hyperliquid's POST /info and /exchange
// endpoints.  The callback overloads invoke their callback exactly once before
// returning.  No signing is performed here: exchange() accepts only a payload
// which already contains a top-level signature object.
class HttpTransport {
 public:
  explicit HttpTransport(HttpConfig config = {});

  [[nodiscard]] const HttpConfig& config() const noexcept { return config_; }

  // The request string is sent byte-for-byte as the HTTP message body.  The
  // info endpoint is read-only and accepts arbitrary JSON supplied by caller.
  [[nodiscard]] HttpResult info(std::string_view request_json) const;
  void info(std::string request_json, HttpCallback callback) const;

  // The exchange endpoint is intentionally guarded against unsigned actions;
  // request_json must be a JSON object with a top-level "signature" member.
  [[nodiscard]] HttpResult exchange(std::string_view signed_request_json) const;
  void exchange(std::string signed_request_json, HttpCallback callback) const;

 private:
  HttpConfig config_;
};

// Descriptive alias for callers that prefer the protocol-specific name.
using HyperliquidHttpTransport = HttpTransport;

}  // namespace hyperliquid
