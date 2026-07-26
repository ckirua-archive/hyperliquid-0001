#include "hyperliquid_ws.hpp"

#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/post.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>

#include <openssl/ssl.h>

#include <charconv>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hyperliquid {
namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using WsStream = websocket::stream<asio::ssl::stream<tcp::socket>>;

[[nodiscard]] Error transport_error(std::string message) {
  return Error{ErrorCode::gateway_unavailable, std::move(message)};
}

[[nodiscard]] bool json_string_member(std::string_view text, std::string_view key,
                                      std::string_view expected) noexcept {
  const std::string needle = std::string{"\""} + std::string{key} + "\"";
  std::size_t at = text.find(needle);
  while (at != std::string_view::npos) {
    std::size_t cursor = at + needle.size();
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                    text[cursor] == '\n' || text[cursor] == '\r')) {
      ++cursor;
    }
    if (cursor >= text.size() || text[cursor] != ':') {
      at = text.find(needle, at + 1U);
      continue;
    }
    ++cursor;
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                    text[cursor] == '\n' || text[cursor] == '\r')) {
      ++cursor;
    }
    if (cursor >= text.size() || text[cursor] != '"') return false;
    ++cursor;
    std::string value;
    value.reserve(expected.size());
    bool escaped = false;
    for (; cursor < text.size(); ++cursor) {
      const char character = text[cursor];
      if (escaped) {
        value.push_back(character);
        escaped = false;
      } else if (character == '\\') {
        escaped = true;
      } else if (character == '"') {
        return value == expected;
      } else {
        value.push_back(character);
      }
    }
    return false;
  }
  return false;
}

[[nodiscard]] std::optional<std::uint64_t> json_number_member(
    std::string_view text, std::string_view key) noexcept {
  const std::string needle = std::string{"\""} + std::string{key} + "\"";
  std::size_t at = text.find(needle);
  while (at != std::string_view::npos) {
    std::size_t cursor = at + needle.size();
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                    text[cursor] == '\n' || text[cursor] == '\r')) {
      ++cursor;
    }
    if (cursor >= text.size() || text[cursor] != ':') {
      at = text.find(needle, at + 1U);
      continue;
    }
    ++cursor;
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                    text[cursor] == '\n' || text[cursor] == '\r')) {
      ++cursor;
    }
    const std::size_t begin = cursor;
    while (cursor < text.size() && text[cursor] >= '0' && text[cursor] <= '9') ++cursor;
    if (begin == cursor) return std::nullopt;
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data() + begin, text.data() + cursor,
                                        value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + cursor) {
      return std::nullopt;
    }
    return value;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::string> json_string_member_value(
    std::string_view text, std::string_view key) {
  const std::string needle = std::string{"\""} + std::string{key} + "\"";
  const std::size_t at = text.find(needle);
  if (at == std::string_view::npos) return std::nullopt;
  std::size_t cursor = at + needle.size();
  while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                  text[cursor] == '\n' || text[cursor] == '\r')) {
    ++cursor;
  }
  if (cursor >= text.size() || text[cursor] != ':') return std::nullopt;
  ++cursor;
  while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                  text[cursor] == '\n' || text[cursor] == '\r')) {
    ++cursor;
  }
  if (cursor >= text.size() || text[cursor] != '"') return std::nullopt;
  ++cursor;
  std::string value;
  bool escaped = false;
  for (; cursor < text.size(); ++cursor) {
    const char character = text[cursor];
    if (escaped) {
      value.push_back(character);
      escaped = false;
    } else if (character == '\\') {
      escaped = true;
    } else if (character == '"') {
      return value;
    } else {
      value.push_back(character);
    }
  }
  return std::nullopt;
}

}  // namespace

WebSocketEndpoint websocket_endpoint(HyperliquidNetwork network) {
  if (network == HyperliquidNetwork::testnet) {
    return WebSocketEndpoint{"api.hyperliquid-testnet.xyz", "443", "/ws"};
  }
  return WebSocketEndpoint{"api.hyperliquid.xyz", "443", "/ws"};
}

std::string make_post_envelope(std::uint64_t id, std::string_view payload,
                               std::string_view signature) {
  std::string envelope;
  envelope.reserve(64U + payload.size() + signature.size());
  envelope += R"({"method":"post","id":)";
  envelope += std::to_string(id);
  envelope += R"(,"request":{"type":"action","payload":)";
  envelope += payload;
  envelope += R"(,"signature":")";
  envelope += escape_json_string(signature);
  envelope += R"("}})";
  return envelope;
}

struct HyperliquidWebSocketGateway::Impl {
  enum class State { idle, resolving, connecting, tls_handshake, open, closing };

  struct Pending {
    SubmitCallback callback;
  };

  asio::io_context& io;
  WebSocketConfig config;
  asio::ssl::context* tls{nullptr};
  std::unique_ptr<asio::ssl::context> owned_tls;
  tcp::resolver resolver;
  std::unique_ptr<WsStream> ws;
  beast::flat_buffer read_buffer;
  std::unordered_map<std::uint64_t, Pending> pending;
  std::unordered_map<std::uint64_t, std::shared_ptr<std::string>> outgoing;
  std::deque<std::uint64_t> write_queue;
  std::deque<std::uint64_t> completed_order;
  std::unordered_set<std::uint64_t> completed;
  std::uint64_t next_id;
  State state{State::idle};
  bool write_active{false};

  Impl(asio::io_context& context, WebSocketConfig cfg)
      : io(context), config(std::move(cfg)),
        owned_tls(std::make_unique<asio::ssl::context>(asio::ssl::context::tls_client)),
        resolver(context), next_id(config.first_request_id) {
    tls = owned_tls.get();
    tls->set_default_verify_paths();
    tls->set_verify_mode(asio::ssl::verify_peer);
    normalize();
  }

  Impl(asio::io_context& context, asio::ssl::context& context_tls,
       WebSocketConfig cfg)
      : io(context), config(std::move(cfg)), tls(&context_tls), resolver(context),
        next_id(config.first_request_id) {
    normalize();
  }

  void normalize() {
    if (config.max_pending_requests == 0U) config.max_pending_requests = 1U;
  }

  [[nodiscard]] std::optional<std::uint64_t> allocate_id() {
    const std::uint64_t first = next_id;
    do {
      const std::uint64_t candidate = next_id;
      next_id = candidate == UINT64_MAX ? 1U : candidate + 1U;
      if (pending.find(candidate) == pending.end() && completed.find(candidate) == completed.end()) {
        return candidate;
      }
    } while (next_id != first);
    return std::nullopt;
  }

  void remember_completed(std::uint64_t id) {
    completed.insert(id);
    completed_order.push_back(id);
    while (completed_order.size() > config.max_pending_requests) {
      completed.erase(completed_order.front());
      completed_order.pop_front();
    }
  }

  void invoke_failure(SubmitCallback callback, std::string message) {
    if (callback) callback(SubmitResult{false, transport_error(std::move(message))});
  }

  void fail_all(std::string message) {
    state = State::idle;
    write_active = false;
    resolver.cancel();
    if (ws) {
      boost::system::error_code ignored;
      ws->next_layer().next_layer().close(ignored);
      ws.reset();
    }
    write_queue.clear();
    outgoing.clear();
    std::vector<SubmitCallback> callbacks;
    callbacks.reserve(pending.size());
    for (auto& entry : pending) callbacks.push_back(std::move(entry.second.callback));
    pending.clear();
    for (auto& callback : callbacks) invoke_failure(std::move(callback), message);
  }

  void start_read() {
    if (state != State::open || !ws) return;
    ws->async_read(read_buffer, [this](boost::system::error_code error,
                                       std::size_t) {
      if (error) {
        if (state != State::closing) fail_all("websocket read failed: " + error.message());
        return;
      }
      const std::string text = beast::buffers_to_string(read_buffer.data());
      read_buffer.consume(read_buffer.size());
      (void)handle_response(text);
      start_read();
    });
  }

  void start_write() {
    if (state != State::open || write_active || !ws) return;
    while (!write_queue.empty()) {
      const std::uint64_t id = write_queue.front();
      write_queue.pop_front();
      const auto found = outgoing.find(id);
      if (found == outgoing.end()) continue;
      write_active = true;
      auto message = found->second;
      ws->async_write(asio::buffer(*message), [this, id, message](
          boost::system::error_code error, std::size_t) {
        outgoing.erase(id);
        write_active = false;
        if (error) {
          if (state != State::closing) fail_all("websocket write failed: " + error.message());
          return;
        }
        start_write();
      });
      return;
    }
  }

  void on_open() {
    state = State::open;
    start_read();
    start_write();
  }

  void start_resolution() {
    if (state != State::idle) return;
    state = State::resolving;
    resolver.async_resolve(config.endpoint.host, config.endpoint.port,
                           [this](boost::system::error_code error,
                                  tcp::resolver::results_type results) {
      if (error) {
        fail_all("websocket resolve failed: " + error.message());
        return;
      }
      ws = std::make_unique<WsStream>(io, *tls);
      state = State::connecting;
      asio::async_connect(ws->next_layer().next_layer(), results,
                          [this](boost::system::error_code connect_error,
                                 const tcp::endpoint&) {
        if (connect_error) {
          fail_all("websocket connect failed: " + connect_error.message());
          return;
        }
        if (SSL_set_tlsext_host_name(ws->next_layer().native_handle(),
                                     config.endpoint.host.c_str()) != 1) {
          fail_all("websocket TLS server-name setup failed");
          return;
        }
        state = State::tls_handshake;
        ws->next_layer().async_handshake(asio::ssl::stream_base::client,
                                         [this](boost::system::error_code tls_error) {
          if (tls_error) {
            fail_all("websocket TLS handshake failed: " + tls_error.message());
            return;
          }
          ws->set_option(websocket::stream_base::timeout::suggested(
              beast::role_type::client));
          state = State::open;
          ws->async_handshake(config.endpoint.host, config.endpoint.target,
                              [this](boost::system::error_code ws_error) {
            if (ws_error) {
              fail_all("websocket handshake failed: " + ws_error.message());
              return;
            }
            on_open();
          });
        });
      });
    });
  }

  void connect() { start_resolution(); }

  WebSocketResponseHandling handle_response(std::string_view text) {
    WebSocketResponseHandling handling;
    const auto response_id = json_number_member(text, "id");
    if (!response_id.has_value()) return handling;
    handling.id = *response_id;
    const auto found = pending.find(*response_id);
    if (found == pending.end()) {
      handling.status = completed.contains(*response_id)
                            ? WebSocketResponseStatus::duplicate_id
                            : WebSocketResponseStatus::unknown_id;
      return handling;
    }

    SubmitCallback callback = std::move(found->second.callback);
    pending.erase(found);
    remember_completed(*response_id);
    const bool failed = json_string_member(text, "type", "error") ||
                        json_string_member(text, "status", "err") ||
                        json_string_member(text, "status", "error");
    if (!failed && json_string_member(text, "status", "ok")) {
      handling.result = SubmitResult{true, std::nullopt};
    } else if (failed) {
      handling.result = SubmitResult{false, transport_error("Hyperliquid rejected post request")};
    } else {
      handling.result = SubmitResult{false, transport_error("unrecognized Hyperliquid post response")};
    }
    handling.status = WebSocketResponseStatus::delivered;
    if (callback) callback(handling.result);
    return handling;
  }
};

HyperliquidWebSocketGateway::HyperliquidWebSocketGateway(asio::io_context& io,
                                                         WebSocketConfig config)
    : impl_(std::make_unique<Impl>(io, std::move(config))) {}

HyperliquidWebSocketGateway::HyperliquidWebSocketGateway(
    asio::io_context& io, asio::ssl::context& tls_context, WebSocketConfig config)
    : impl_(std::make_unique<Impl>(io, tls_context, std::move(config))) {}

HyperliquidWebSocketGateway::~HyperliquidWebSocketGateway() { close(); }

void HyperliquidWebSocketGateway::submit(std::string payload, std::string signature,
                                         SubmitCallback callback) {
  if (!callback) return;
  if (impl_->pending.size() >= impl_->config.max_pending_requests) {
    callback(SubmitResult{false, transport_error("pending websocket request limit reached")});
    return;
  }
  const auto id = impl_->allocate_id();
  if (!id.has_value()) {
    callback(SubmitResult{false, transport_error("websocket request id space exhausted")});
    return;
  }
  impl_->pending.emplace(*id, Impl::Pending{std::move(callback)});
  impl_->outgoing.emplace(*id, std::make_shared<std::string>(
                                  make_post_envelope(*id, payload, signature)));
  impl_->write_queue.push_back(*id);
  impl_->connect();
  impl_->start_write();
}

void HyperliquidWebSocketGateway::connect() { impl_->connect(); }

void HyperliquidWebSocketGateway::close() {
  if (!impl_ || impl_->state == Impl::State::closing) return;
  impl_->state = Impl::State::closing;
  impl_->fail_all("websocket gateway closed");
}

WebSocketResponseHandling HyperliquidWebSocketGateway::handle_response(
    std::string_view text) {
  return impl_->handle_response(text);
}

std::size_t HyperliquidWebSocketGateway::pending_size() const noexcept {
  return impl_->pending.size();
}

const WebSocketConfig& HyperliquidWebSocketGateway::config() const noexcept {
  return impl_->config;
}

}  // namespace hyperliquid
