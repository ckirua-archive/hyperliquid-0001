#include "hip3_feed/upstream.hpp"

#include "hip3_feed/normalize.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>
#include <nlohmann/json.hpp>
#include <openssl/ssl.h>

#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hip3_feed {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using json = nlohmann::json;

struct UrlParts {
  bool tls{true};
  std::string host;
  std::string port{"443"};
  std::string target{"/"};
};

[[nodiscard]] bool starts_with(std::string_view value,
                               std::string_view prefix) noexcept {
  return value.size() >= prefix.size() &&
         value.substr(0, prefix.size()) == prefix;
}

[[nodiscard]] bool parse_url(std::string_view url, UrlParts& out,
                             std::string& error) {
  std::string_view rest;
  if (starts_with(url, "https://") || starts_with(url, "wss://")) {
    out.tls = true;
    out.port = "443";
    rest = url.substr(url.find("://") + 3);
  } else if (starts_with(url, "http://") || starts_with(url, "ws://")) {
    out.tls = false;
    out.port = "80";
    rest = url.substr(url.find("://") + 3);
  } else {
    error = "URL must use http(s) or ws(s)";
    return false;
  }

  const auto slash = rest.find('/');
  const auto authority = rest.substr(0, slash);
  if (authority.empty()) {
    error = "URL missing host";
    return false;
  }
  const auto colon = authority.rfind(':');
  if (colon != std::string_view::npos && authority.find(']') == std::string_view::npos) {
    out.host.assign(authority.substr(0, colon));
    out.port.assign(authority.substr(colon + 1));
  } else {
    out.host.assign(authority);
  }
  if (slash == std::string_view::npos) {
    out.target = "/";
  } else {
    out.target.assign(rest.substr(slash));
  }
  return true;
}

[[nodiscard]] std::vector<std::string> extract_coins(const json& value) {
  std::vector<std::string> coins;
  if (!value.is_array() || value.empty()) return coins;
  const auto& meta = value.front();
  if (!meta.is_object() || !meta.contains("universe") ||
      !meta["universe"].is_array()) {
    return coins;
  }
  for (const auto& item : meta["universe"]) {
    if (item.is_object() && item.contains("name") && item["name"].is_string()) {
      coins.push_back(item["name"].get<std::string>());
    }
  }
  return coins;
}

[[nodiscard]] std::vector<std::string> discover_coins(
    const std::string& info_url, const std::string& dex_filter) {
  UrlParts url;
  std::string error;
  if (!parse_url(info_url, url, error) || !url.tls) {
    std::cerr << "info discovery URL invalid: " << error << '\n';
    return {};
  }

  json body = {{"type", "metaAndAssetCtxs"}};
  if (!dex_filter.empty()) body["dex"] = dex_filter;

  try {
    asio::io_context io;
    asio::ssl::context ssl(asio::ssl::context::tls_client);
    boost::system::error_code ec;
    ssl.set_default_verify_paths(ec);
    if (ec) {
      std::cerr << "TLS setup failed: " << ec.message() << '\n';
      return {};
    }
    ssl.set_verify_mode(asio::ssl::verify_peer);

    beast::ssl_stream<beast::tcp_stream> stream(io, ssl);
    if (!SSL_set_tlsext_host_name(stream.native_handle(), url.host.c_str())) {
      std::cerr << "unable to set SNI\n";
      return {};
    }
    stream.set_verify_callback(asio::ssl::host_name_verification(url.host));

    tcp::resolver resolver(io);
    beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(15));
    const auto addresses = resolver.resolve(url.host, url.port, ec);
    if (ec) {
      std::cerr << "info resolve failed: " << ec.message() << '\n';
      return {};
    }
    beast::get_lowest_layer(stream).connect(addresses, ec);
    if (ec) {
      std::cerr << "info connect failed: " << ec.message() << '\n';
      return {};
    }
    stream.handshake(asio::ssl::stream_base::client, ec);
    if (ec) {
      std::cerr << "info TLS handshake failed: " << ec.message() << '\n';
      return {};
    }

    http::request<http::string_body> request{http::verb::post, url.target, 11};
    request.set(http::field::host, url.host);
    request.set(http::field::content_type, "application/json");
    request.set(http::field::accept, "application/json");
    request.body() = body.dump();
    request.prepare_payload();
    http::write(stream, request, ec);
    if (ec) {
      std::cerr << "info write failed: " << ec.message() << '\n';
      return {};
    }

    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response, ec);
    if (ec) {
      std::cerr << "info read failed: " << ec.message() << '\n';
      return {};
    }
    stream.shutdown(ec);

    if (response.result_int() < 200 || response.result_int() >= 300) {
      std::cerr << "info discovery HTTP error: " << response.result_int()
                << '\n';
      return {};
    }
    const auto parsed = json::parse(response.body(), nullptr, false);
    if (parsed.is_discarded()) {
      std::cerr << "info discovery returned non-JSON\n";
      return {};
    }
    return extract_coins(parsed);
  } catch (const std::exception& ex) {
    std::cerr << "info discovery failed: " << ex.what() << '\n';
    return {};
  }
}

bool run_public_ws(const std::string& ws_url,
                   const std::vector<std::string>& coins, ServeHub& hub,
                   const std::shared_ptr<std::atomic<bool>>& ready,
                   const std::atomic<bool>& stop) {
  UrlParts url;
  std::string error;
  if (!parse_url(ws_url, url, error) || !url.tls) {
    std::cerr << "ws URL invalid: " << error << '\n';
    return false;
  }

  try {
    asio::io_context io;
    asio::ssl::context ssl(asio::ssl::context::tls_client);
    boost::system::error_code ec;
    ssl.set_default_verify_paths(ec);
    if (ec) {
      std::cerr << "ws TLS setup failed: " << ec.message() << '\n';
      return false;
    }
    ssl.set_verify_mode(asio::ssl::verify_peer);

    tcp::resolver resolver(io);
    const auto addresses = resolver.resolve(url.host, url.port, ec);
    if (ec) {
      std::cerr << "ws resolve failed: " << ec.message() << '\n';
      return false;
    }

    websocket::stream<beast::ssl_stream<tcp::socket>> ws(io, ssl);
    if (!SSL_set_tlsext_host_name(ws.next_layer().native_handle(),
                                  url.host.c_str())) {
      std::cerr << "ws SNI failed\n";
      return false;
    }
    ws.next_layer().set_verify_callback(
        asio::ssl::host_name_verification(url.host));

    auto ep = asio::connect(beast::get_lowest_layer(ws), addresses, ec);
    (void)ep;
    if (ec) {
      std::cerr << "ws connect failed: " << ec.message() << '\n';
      return false;
    }
    ws.next_layer().handshake(asio::ssl::stream_base::client, ec);
    if (ec) {
      std::cerr << "ws TLS handshake failed: " << ec.message() << '\n';
      return false;
    }
    ws.set_option(
        websocket::stream_base::timeout::suggested(beast::role_type::client));
    ws.set_option(websocket::stream_base::decorator(
        [](websocket::request_type& req) {
          req.set(http::field::user_agent, "hip3-feed/0.1");
        }));
    ws.handshake(url.host, url.target, ec);
    if (ec) {
      std::cerr << "ws handshake failed: " << ec.message() << '\n';
      return false;
    }

    const std::size_t limit = coins.size() < 8 ? coins.size() : 8;
    for (std::size_t i = 0; i < limit; ++i) {
      json sub = {{"method", "subscribe"},
                  {"subscription", {{"type", "trades"}, {"coin", coins[i]}}}};
      ws.write(asio::buffer(sub.dump()), ec);
      if (ec) {
        std::cerr << "subscribe failed: " << ec.message() << '\n';
        return false;
      }
    }

    ready->store(true, std::memory_order_seq_cst);
    std::cerr << "feed ready\n";

    beast::flat_buffer buffer;
    while (!stop.load(std::memory_order_relaxed)) {
      ws.read(buffer, ec);
      if (ec) {
        if (ec != websocket::error::closed) {
          std::cerr << "ws read error: " << ec.message() << '\n';
        }
        break;
      }
      const auto data = beast::buffers_to_string(buffer.data());
      buffer.consume(buffer.size());
      const auto parsed = json::parse(data, nullptr, false);
      if (parsed.is_discarded()) continue;
      std::string kind = "ws";
      if (parsed.contains("channel") && parsed["channel"].is_string()) {
        kind = parsed["channel"].get<std::string>();
      }
      hub.publish(normalized_event(kind, parsed));
    }

    ready->store(false, std::memory_order_seq_cst);
    ws.close(websocket::close_code::normal, ec);
    return false;
  } catch (const std::exception& ex) {
    std::cerr << "public websocket failed: " << ex.what() << '\n';
    ready->store(false, std::memory_order_seq_cst);
    return false;
  }
}

}  // namespace

bool run_upstream(const UpstreamConfig& config, ServeHub& hub,
                  std::shared_ptr<std::atomic<bool>> ready,
                  const std::atomic<bool>& stop) {
  auto coins = discover_coins(config.info_url, config.dex);
  std::cerr << "discovered HIP-3 markets: " << coins.size() << '\n';
  hub.publish(normalized_event(
      "universe", json{{"coins", coins}, {"dex", config.dex}}));

  if (coins.empty()) {
    ready->store(true, std::memory_order_seq_cst);
    while (!stop.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return true;
  }

  return run_public_ws(config.ws_url, coins, hub, ready, stop);
}

}  // namespace hip3_feed
