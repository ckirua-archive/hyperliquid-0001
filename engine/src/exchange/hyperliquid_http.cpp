#include "hyperliquid_http.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/ssl.h>

#include <cctype>
#include <limits>
#include <string>
#include <utility>

namespace hyperliquid {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

struct Endpoint {
  std::string host;
  std::string port;
  std::string prefix;
};

[[nodiscard]] HttpResult failure(HttpErrorCode code, std::string message) {
  HttpResult result;
  result.error_code = code;
  result.error = std::move(message);
  return result;
}

[[nodiscard]] bool starts_with(std::string_view value,
                               std::string_view prefix) noexcept {
  return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

[[nodiscard]] bool parse_endpoint(const HttpConfig& config,
                                  std::string_view suffix,
                                  Endpoint& endpoint,
                                  HttpResult& error) {
  const std::string_view base = config.base_url.empty()
                                    ? (config.network == Network::mainnet
                                           ? mainnet_base_url
                                           : testnet_base_url)
                                    : std::string_view(config.base_url);
  if (!starts_with(base, "https://")) {
    error = failure(HttpErrorCode::invalid_url,
                    "base URL must use the https scheme");
    return false;
  }

  const std::string_view authority_and_path = base.substr(8);
  const std::size_t slash = authority_and_path.find('/');
  const std::string_view authority = authority_and_path.substr(0, slash);
  if (authority.empty() || authority.find_first_of("?#") != std::string_view::npos) {
    error = failure(HttpErrorCode::invalid_url, "base URL has no valid host");
    return false;
  }

  std::string_view host = authority;
  std::string_view port = "443";
  if (authority.front() == '[') {
    const std::size_t closing = authority.find(']');
    if (closing == std::string_view::npos || closing == 1) {
      error = failure(HttpErrorCode::invalid_url, "base URL has an invalid IPv6 host");
      return false;
    }
    host = authority.substr(1, closing - 1);
    if (closing + 1 < authority.size()) {
      if (authority[closing + 1] != ':' || closing + 2 == authority.size()) {
        error = failure(HttpErrorCode::invalid_url, "base URL has an invalid port");
        return false;
      }
      port = authority.substr(closing + 2);
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      if (colon == 0 || colon + 1 == authority.size()) {
        error = failure(HttpErrorCode::invalid_url, "base URL has an invalid host or port");
        return false;
      }
      host = authority.substr(0, colon);
      port = authority.substr(colon + 1);
    }
  }

  if (host.empty() || port.empty() ||
      port.find_first_not_of("0123456789") != std::string_view::npos) {
    error = failure(HttpErrorCode::invalid_url, "base URL has an invalid host or port");
    return false;
  }
  unsigned long port_number = 0;
  try {
    port_number = std::stoul(std::string(port));
  } catch (...) {
    error = failure(HttpErrorCode::invalid_url, "base URL has an invalid port");
    return false;
  }
  if (port_number > std::numeric_limits<unsigned short>::max()) {
    error = failure(HttpErrorCode::invalid_url, "base URL port is out of range");
    return false;
  }

  std::string path;
  if (slash != std::string_view::npos) {
    const std::string_view raw_path = authority_and_path.substr(slash);
    if (raw_path.find_first_of("?#") != std::string_view::npos) {
      error = failure(HttpErrorCode::invalid_url,
                      "base URL must not contain a query or fragment");
      return false;
    }
    path.assign(raw_path);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path == "/") path.clear();
  }
  endpoint.host.assign(host);
  endpoint.port.assign(port);
  endpoint.prefix = std::move(path);
  endpoint.prefix.append(suffix);
  return true;
}

[[nodiscard]] bool is_timeout(const boost::system::error_code& ec) noexcept {
  return ec == beast::error::timeout || ec == asio::error::timed_out;
}

[[nodiscard]] HttpResult operation_error(HttpErrorCode code, std::string_view operation,
                                         const boost::system::error_code& ec) {
  std::string message(operation);
  message.append(": ");
  message.append(ec.message());
  return failure(is_timeout(ec) ? HttpErrorCode::timeout : code, std::move(message));
}

// A small structural JSON walker is sufficient for the exchange guard and
// deliberately does not copy the payload or normalize it.  It verifies that a
// top-level signature value is an object, preventing accidental unsigned POSTs.
class JsonWalker {
 public:
  explicit JsonWalker(std::string_view text) : text_(text) {}

  [[nodiscard]] bool has_signature_object() {
    skip_space();
    if (!consume('{')) return false;
    skip_space();
    if (consume('}')) return false;
    bool found = false;
    while (position_ < text_.size()) {
      const std::size_t key_start = position_;
      if (!parse_string()) return false;
      const std::size_t key_end = position_;
      skip_space();
      if (!consume(':')) return false;
      skip_space();
      const bool is_signature = text_.substr(key_start, key_end - key_start) ==
                                "\"signature\"";
      const bool object_value = position_ < text_.size() && text_[position_] == '{';
      if (is_signature && object_value) found = true;
      if (!skip_value()) return false;
      skip_space();
      if (consume('}')) {
        skip_space();
        return found && position_ == text_.size();
      }
      if (!consume(',')) return false;
      skip_space();
    }
    return false;
  }

 private:
  void skip_space() noexcept {
    while (position_ < text_.size() &&
           std::isspace(static_cast<unsigned char>(text_[position_])) != 0) {
      ++position_;
    }
  }

  [[nodiscard]] bool consume(char character) noexcept {
    if (position_ >= text_.size() || text_[position_] != character) return false;
    ++position_;
    return true;
  }

  [[nodiscard]] bool parse_string() noexcept {
    if (!consume('"')) return false;
    while (position_ < text_.size()) {
      const unsigned char character = static_cast<unsigned char>(text_[position_++]);
      if (character == '"') return true;
      if (character == '\\') {
        if (position_ >= text_.size()) return false;
        const unsigned char escaped = static_cast<unsigned char>(text_[position_++]);
        if (escaped == 'u') {
          if (text_.size() - position_ < 4) return false;
          for (int i = 0; i < 4; ++i) {
            const unsigned char hex = static_cast<unsigned char>(text_[position_++]);
            if (!std::isxdigit(hex)) return false;
          }
        }
      } else if (character < 0x20U) {
        return false;
      }
    }
    return false;
  }

  [[nodiscard]] bool skip_value() {
    if (position_ >= text_.size()) return false;
    if (text_[position_] == '"') return parse_string();
    if (text_[position_] == '{') {
      ++position_;
      skip_space();
      if (consume('}')) return true;
      while (position_ < text_.size()) {
        if (!parse_string()) return false;
        skip_space();
        if (!consume(':')) return false;
        skip_space();
        if (!skip_value()) return false;
        skip_space();
        if (consume('}')) return true;
        if (!consume(',')) return false;
        skip_space();
      }
      return false;
    }
    if (text_[position_] == '[') {
      ++position_;
      skip_space();
      if (consume(']')) return true;
      while (position_ < text_.size()) {
        if (!skip_value()) return false;
        skip_space();
        if (consume(']')) return true;
        if (!consume(',')) return false;
        skip_space();
      }
      return false;
    }
    const std::size_t start = position_;
    while (position_ < text_.size() && text_[position_] != ',' &&
           text_[position_] != '}' && text_[position_] != ']' &&
           std::isspace(static_cast<unsigned char>(text_[position_])) == 0) {
      ++position_;
    }
    return position_ != start;
  }

  std::string_view text_;
  std::size_t position_{0};
};

[[nodiscard]] bool signed_payload(std::string_view payload) {
  return !payload.empty() && JsonWalker(payload).has_signature_object();
}

[[nodiscard]] HttpResult post_json(const HttpConfig& config, std::string_view suffix,
                                   std::string_view payload) {
  if (payload.empty()) {
    return failure(HttpErrorCode::invalid_request, "request JSON must not be empty");
  }
  if (config.timeout <= std::chrono::milliseconds::zero()) {
    return failure(HttpErrorCode::invalid_request, "timeout must be positive");
  }

  Endpoint endpoint;
  HttpResult endpoint_error;
  if (!parse_endpoint(config, suffix, endpoint, endpoint_error)) return endpoint_error;

  try {
    asio::io_context io_context;
    asio::ssl::context ssl_context(asio::ssl::context::tls_client);
    boost::system::error_code ec;
    ssl_context.set_default_verify_paths(ec);
    if (ec) return operation_error(HttpErrorCode::tls_setup, "TLS setup", ec);
    ssl_context.set_verify_mode(asio::ssl::verify_peer);

    beast::ssl_stream<beast::tcp_stream> stream(io_context, ssl_context);
    if (!SSL_set_tlsext_host_name(stream.native_handle(), endpoint.host.c_str())) {
      return failure(HttpErrorCode::tls_setup, "TLS setup: unable to set server name");
    }
    stream.set_verify_callback(asio::ssl::host_name_verification(endpoint.host));

    tcp::resolver resolver(io_context);
    beast::get_lowest_layer(stream).expires_after(config.timeout);
    const auto addresses = resolver.resolve(endpoint.host, endpoint.port, ec);
    if (ec) return operation_error(HttpErrorCode::resolve, "resolve", ec);
    beast::get_lowest_layer(stream).connect(addresses, ec);
    if (ec) return operation_error(HttpErrorCode::connect, "connect", ec);

    stream.handshake(asio::ssl::stream_base::client, ec);
    if (ec) return operation_error(HttpErrorCode::tls_handshake, "TLS handshake", ec);

    http::request<http::string_body> request{http::verb::post, endpoint.prefix, 11};
    request.set(http::field::host, endpoint.host);
    request.set(http::field::content_type, "application/json");
    request.set(http::field::accept, "application/json");
    request.body() = payload;
    request.prepare_payload();
    http::write(stream, request, ec);
    if (ec) return operation_error(HttpErrorCode::write, "write", ec);

    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response, ec);
    if (ec) return operation_error(HttpErrorCode::read, "read", ec);

    HttpResult result;
    result.status = response.result_int();
    result.body = std::move(response.body());
    if (result.status < 200 || result.status >= 300) {
      result.error_code = HttpErrorCode::http_status;
      result.error = "HTTP status " + std::to_string(result.status);
    }

    stream.shutdown(ec);
    // A TLS peer commonly reports close_notify as EOF; either shutdown outcome
    // follows a complete HTTP response and must not replace that response.
    return result;
  } catch (const std::exception& exception) {
    return failure(HttpErrorCode::tls_setup,
                   std::string("HTTPS transport: ") + exception.what());
  }
}

}  // namespace

HttpTransport::HttpTransport(HttpConfig config) : config_(std::move(config)) {}

HttpResult HttpTransport::info(std::string_view request_json) const {
  return post_json(config_, "/info", request_json);
}

void HttpTransport::info(std::string request_json, HttpCallback callback) const {
  if (callback) callback(info(std::string_view(request_json)));
}

HttpResult HttpTransport::exchange(std::string_view signed_request_json) const {
  if (!signed_payload(signed_request_json)) {
    return failure(HttpErrorCode::invalid_request,
                   "exchange payload must contain a top-level signature object");
  }
  return post_json(config_, "/exchange", signed_request_json);
}

void HttpTransport::exchange(std::string signed_request_json,
                             HttpCallback callback) const {
  if (callback) callback(exchange(std::string_view(signed_request_json)));
}

}  // namespace hyperliquid
