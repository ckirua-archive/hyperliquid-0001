#include "hyperliquid_ws.hpp"

#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>

#include <openssl/ssl.h>
#include <cmath>
#include <atomic>


#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <limits>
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

[[nodiscard]] Error transport_error(FailureCategory category,
                                     std::string message) {
  return Error{ErrorCode::gateway_unavailable, std::move(message), category};
}

[[nodiscard]] SubmitResult failure_result(FailureCategory category,
                                           std::string message) {
  SubmitResult result;
  result.error = transport_error(category, std::move(message));
  result.category = category;
  return result;
}

constexpr std::size_t kMaxResponseStringLength = 256U;
constexpr std::size_t kMaxResponseNumberLength = 64U;

void skip_json_whitespace(std::string_view text, std::size_t& cursor) noexcept {
  while (cursor < text.size() &&
         (text[cursor] == ' ' || text[cursor] == '\t' || text[cursor] == '\n' ||
          text[cursor] == '\r')) {
    ++cursor;
  }
}

bool skip_json_string(std::string_view text, std::size_t& cursor) noexcept {
  if (cursor >= text.size() || text[cursor] != '"') return false;
  ++cursor;
  bool escaped = false;
  for (; cursor < text.size(); ++cursor) {
    const char character = text[cursor];
    if (escaped) {
      escaped = false;
    } else if (character == '\\') {
      escaped = true;
    } else if (character == '"') {
      ++cursor;
      return true;
    }
  }
  return false;
}

bool skip_json_value(std::string_view text, std::size_t& cursor) noexcept {
  if (cursor >= text.size()) return false;
  if (text[cursor] == '"') return skip_json_string(text, cursor);
  if (text[cursor] == '{' || text[cursor] == '[') {
    std::size_t depth = 0U;
    for (; cursor < text.size(); ++cursor) {
      if (text[cursor] == '"') {
        if (!skip_json_string(text, cursor)) return false;
        --cursor;
      } else if (text[cursor] == '{' || text[cursor] == '[') {
        ++depth;
      } else if (text[cursor] == '}' || text[cursor] == ']') {
        if (depth == 0U) return false;
        --depth;
        ++cursor;
        if (depth == 0U) return true;
      }
    }
    return false;
  }
  const std::size_t begin = cursor;
  while (cursor < text.size() && text[cursor] != ',' && text[cursor] != '}' &&
         text[cursor] != ']' && text[cursor] != ' ' && text[cursor] != '\t' &&
         text[cursor] != '\n' && text[cursor] != '\r') {
    ++cursor;
  }
  return begin != cursor;
}

std::optional<std::size_t> json_top_level_value(std::string_view text,
                                                std::string_view key) noexcept {
  std::size_t cursor = 0U;
  skip_json_whitespace(text, cursor);
  if (cursor >= text.size() || text[cursor] != '{') return std::nullopt;
  ++cursor;
  for (;;) {
    skip_json_whitespace(text, cursor);
    if (cursor >= text.size()) return std::nullopt;
    if (text[cursor] == '}') return std::nullopt;
    ++cursor;
    bool escaped = false;
    bool key_matches = true;
    std::size_t key_offset = 0U;
    for (; cursor < text.size(); ++cursor) {
      const char character = text[cursor];
      if (escaped) {
        escaped = false;
        key_matches = false;
      } else if (character == '\\') {
        escaped = true;
        key_matches = false;
      } else if (character == '"') {
        break;
      } else {
        if (key_offset >= key.size() || character != key[key_offset]) {
          key_matches = false;
        }
        ++key_offset;
      }
    }
    if (cursor >= text.size() || escaped) return std::nullopt;
    const bool exact_key = key_matches && key_offset == key.size();
    ++cursor;
    skip_json_whitespace(text, cursor);
    if (cursor >= text.size() || text[cursor] != ':') return std::nullopt;
    ++cursor;
    skip_json_whitespace(text, cursor);
    if (cursor >= text.size()) return std::nullopt;
    if (exact_key) return cursor;
    if (!skip_json_value(text, cursor)) return std::nullopt;
    skip_json_whitespace(text, cursor);
    if (cursor >= text.size() || text[cursor] == '}') return std::nullopt;
    if (text[cursor] != ',') return std::nullopt;
    ++cursor;
  }
}

std::optional<std::string> json_string_at(std::string_view text,
                                          std::size_t cursor) {
  if (cursor >= text.size() || text[cursor] != '"') return std::nullopt;
  ++cursor;
  std::string value;
  value.reserve(kMaxResponseStringLength);
  bool escaped = false;
  for (; cursor < text.size(); ++cursor) {
    const char character = text[cursor];
    if (escaped) {
      if (value.size() == kMaxResponseStringLength) return std::nullopt;
      value.push_back(character);
      escaped = false;
    } else if (character == '\\') {
      escaped = true;
    } else if (character == '"') {
      return value;
    } else {
      if (value.size() == kMaxResponseStringLength) return std::nullopt;
      value.push_back(character);
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::string> json_string_member(
    std::string_view text, std::string_view key) {
  const auto value = json_top_level_value(text, key);
  if (!value.has_value()) return std::nullopt;
  return json_string_at(text, *value);
}

[[nodiscard]] bool json_string_member(std::string_view text, std::string_view key,
                                      std::string_view expected) {
  const auto value = json_string_member(text, key);
  return value.has_value() && *value == expected;
}

std::optional<std::string_view> json_number_at(std::string_view text,
                                               std::size_t cursor) noexcept {
  if (cursor >= text.size()) return std::nullopt;
  const std::size_t begin = cursor;
  while (cursor < text.size() && text[cursor] != ',' && text[cursor] != '}' &&
         text[cursor] != ']' && text[cursor] != ' ' && text[cursor] != '\t' &&
         text[cursor] != '\n' && text[cursor] != '\r') {
    ++cursor;
  }
  if (begin == cursor || cursor - begin > kMaxResponseNumberLength) {
    return std::nullopt;
  }
  return text.substr(begin, cursor - begin);
}

[[nodiscard]] std::optional<std::uint64_t> json_number_member(
    std::string_view text, std::string_view key) noexcept {
  const auto value_at = json_top_level_value(text, key);
  if (!value_at.has_value()) return std::nullopt;
  std::size_t cursor = *value_at;
  if (cursor < text.size() && text[cursor] == '"') {
    const auto string = json_string_at(text, cursor);
    if (!string.has_value() || string->size() > kMaxResponseNumberLength) {
      return std::nullopt;
    }
    std::uint64_t result = 0U;
    const auto parsed = std::from_chars(string->data(),
                                        string->data() + string->size(), result);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != string->data() + string->size()) {
      return std::nullopt;
    }
    return result;
  }
  const auto number = json_number_at(text, cursor);
  if (!number.has_value()) return std::nullopt;
  std::uint64_t result = 0U;
  const auto parsed = std::from_chars(number->data(),
                                      number->data() + number->size(), result);
  if (parsed.ec != std::errc{} || parsed.ptr != number->data() + number->size()) {
    return std::nullopt;
  }
  return result;
}

[[nodiscard]] std::optional<long double> json_decimal_member(
    std::string_view text, std::string_view key) noexcept {
  const auto value_at = json_top_level_value(text, key);
  if (!value_at.has_value()) return std::nullopt;
  std::size_t cursor = *value_at;
  std::string owned;
  std::string_view number;
  if (cursor < text.size() && text[cursor] == '"') {
    const auto string = json_string_at(text, cursor);
    if (!string.has_value() || string->size() > kMaxResponseNumberLength) {
      return std::nullopt;
    }
    owned = *string;
    number = owned;
  } else {
    const auto raw = json_number_at(text, cursor);
    if (!raw.has_value()) return std::nullopt;
    number = *raw;
  }
  long double result = 0.0L;
  const auto parsed = std::from_chars(number.data(), number.data() + number.size(),
                                      result, std::chars_format::general);
  if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() ||
      !std::isfinite(result)) {
    return std::nullopt;
  }
  return result;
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
    std::shared_ptr<std::string> message;
    ReconnectPendingRequest metadata;
    std::shared_ptr<asio::steady_timer> deadline;
  };

  struct Lifetime {
    std::atomic<bool> alive{true};
  };

  std::shared_ptr<Lifetime> lifetime{std::make_shared<Lifetime>()};

  asio::io_context& io;
  WebSocketConfig config;
  asio::ssl::context* tls{nullptr};
  std::unique_ptr<asio::ssl::context> owned_tls;
  tcp::resolver resolver;
  asio::steady_timer reconnect_timer;
  std::unique_ptr<WsStream> ws;
  beast::flat_buffer read_buffer;
  std::unordered_map<std::uint64_t, Pending> pending;
  std::deque<std::uint64_t> write_queue;
  std::deque<std::uint64_t> completed_order;
  std::unordered_set<std::uint64_t> completed;
  std::uint64_t next_id;
  std::uint64_t transport_generation{0};
  std::size_t reconnect_attempts{0};
  State state{State::idle};
  bool write_active{false};
  bool reconnect_scheduled{false};
  bool connection_established{false};
  bool closed{false};

  Impl(asio::io_context& context, WebSocketConfig cfg)
      : io(context), config(std::move(cfg)),
        owned_tls(std::make_unique<asio::ssl::context>(asio::ssl::context::tls_client)),
        resolver(context), reconnect_timer(context), next_id(config.first_request_id) {
    tls = owned_tls.get();
    tls->set_default_verify_paths();
    tls->set_verify_mode(asio::ssl::verify_peer);
    normalize();
  }

  Impl(asio::io_context& context, asio::ssl::context& context_tls,
       WebSocketConfig cfg)
      : io(context), config(std::move(cfg)), tls(&context_tls), resolver(context),
        reconnect_timer(context), next_id(config.first_request_id) {
    normalize();
  }

  ~Impl() { lifetime->alive.store(false, std::memory_order_release); }

  void normalize() {
    if (config.max_pending_requests == 0U) config.max_pending_requests = 1U;
    if (config.request_timeout <= std::chrono::milliseconds::zero()) {
      config.request_timeout = std::chrono::milliseconds{1};
    }
    if (config.reconnect_initial_backoff <= std::chrono::milliseconds::zero()) {
      config.reconnect_initial_backoff = std::chrono::milliseconds{1};
    }
    if (config.reconnect_max_backoff < config.reconnect_initial_backoff) {
      config.reconnect_max_backoff = config.reconnect_initial_backoff;
    }
  }

  [[nodiscard]] std::optional<std::uint64_t> allocate_id() {
    const std::uint64_t first = next_id;
    do {
      const std::uint64_t candidate = next_id;
      next_id = candidate == UINT64_MAX ? 1U : candidate + 1U;
      if (pending.find(candidate) == pending.end() &&
          completed.find(candidate) == completed.end()) {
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

  void invoke_failure(SubmitCallback callback, FailureCategory category,
                      std::string message) {
    if (callback) callback(failure_result(category, std::move(message)));
  }

  void clear_transport() {
    ++transport_generation;
    resolver.cancel();
    if (ws) {
      boost::system::error_code ignored;
      ws->next_layer().next_layer().cancel(ignored);
      ws->next_layer().next_layer().close(ignored);
      ws.reset();
    }
    read_buffer.consume(read_buffer.size());
    write_active = false;
    write_queue.clear();
  }

  void fail_pending(FailureCategory category, std::string message) {
    write_queue.clear();
    std::vector<std::pair<SubmitCallback, std::shared_ptr<asio::steady_timer>>>
        callbacks;
    callbacks.reserve(pending.size());
    for (auto& entry : pending) {
      if (entry.second.deadline) entry.second.deadline->cancel();
      callbacks.emplace_back(std::move(entry.second.callback),
                             std::move(entry.second.deadline));
      remember_completed(entry.first);
    }
    pending.clear();
    for (auto& callback : callbacks) {
      invoke_failure(std::move(callback.first), category, message);
    }
  }

  void timeout_pending(std::uint64_t id) {
    const auto found = pending.find(id);
    if (found == pending.end()) return;
    SubmitCallback callback = std::move(found->second.callback);
    if (found->second.deadline) found->second.deadline->cancel();
    pending.erase(found);
    write_queue.erase(std::remove(write_queue.begin(), write_queue.end(), id),
                      write_queue.end());
    remember_completed(id);
    if (pending.empty() && reconnect_scheduled) {
      reconnect_timer.cancel();
      reconnect_scheduled = false;
    }
    invoke_failure(std::move(callback), FailureCategory::timeout,
                   "websocket request timeout");
  }

  void on_transport_failure(FailureCategory category, std::string message) {
    if (closed || state == State::closing) return;
    clear_transport();
    state = State::idle;
    reconnect_scheduled = false;
    if (!config.automatic_reconnect || pending.empty() ||
        reconnect_attempts >= config.max_reconnect_attempts) {
      fail_pending(category, std::move(message));
      return;
    }

    ++reconnect_attempts;
    auto delay = config.reconnect_initial_backoff;
    for (std::size_t i = 1; i < reconnect_attempts; ++i) {
      if (delay >= config.reconnect_max_backoff - delay) {
        delay = config.reconnect_max_backoff;
        break;
      }
      delay *= 2;
      if (delay >= config.reconnect_max_backoff) {
        delay = config.reconnect_max_backoff;
        break;
      }
    }
    reconnect_scheduled = true;
    reconnect_timer.expires_after(delay);
    const auto lifetime_guard = lifetime;
    reconnect_timer.async_wait([this, lifetime_guard](boost::system::error_code error) {
      if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
      reconnect_scheduled = false;
      if (error || closed || state != State::idle) return;
      start_resolution();
    });
  }

  void start_read() {
    if (state != State::open || !ws) return;
    const auto generation = transport_generation;
    const auto lifetime_guard = lifetime;
    ws->async_read(read_buffer, [this, generation, lifetime_guard](
                                    boost::system::error_code error, std::size_t) {
      if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
      if (generation != transport_generation || closed) return;
      if (error) {
        on_transport_failure(FailureCategory::websocket,
                             "websocket read failed: " + error.message());
        return;
      }
      const std::string text = beast::buffers_to_string(read_buffer.data());
      read_buffer.consume(read_buffer.size());
      (void)handle_response(text);
      start_read();
    });
  }

  void start_write() {
    if (state != State::open || write_active) return;
    if (!config.write_observer && !ws) return;
    while (!write_queue.empty()) {
      const std::uint64_t id = write_queue.front();
      write_queue.pop_front();
      const auto found = pending.find(id);
      if (found == pending.end()) continue;
      write_active = true;
      auto message = found->second.message;
      const auto generation = transport_generation;
      const auto lifetime_guard = lifetime;
      if (config.write_observer) {
        asio::post(io, [this, id, message, generation, lifetime_guard] {
          if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
          if (generation != transport_generation || closed) return;
          try {
            config.write_observer(id, *message);
          } catch (...) {
            write_active = false;
            on_transport_failure(FailureCategory::websocket,
                                 "websocket write observer failed");
            return;
          }
          write_active = false;
          start_write();
        });
        return;
      }
      ws->async_write(asio::buffer(*message), [this, id, message, generation,
                                               lifetime_guard](
                                                  boost::system::error_code error,
                                                  std::size_t) {
        if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
        if (generation != transport_generation || closed) return;
        write_active = false;
        if (error) {
          on_transport_failure(FailureCategory::websocket,
                               "websocket write failed: " + error.message());
          return;
        }
        start_write();
      });
      return;
    }
  }
  void on_open() {
    const bool reconnect = connection_established;
    connection_established = true;
    reconnect_attempts = 0;
    state = State::open;
    start_read();
    write_queue.clear();

    std::vector<std::uint64_t> ids;
    ids.reserve(pending.size());
    for (const auto& entry : pending) ids.push_back(entry.first);
    std::sort(ids.begin(), ids.end());

    std::unordered_set<std::uint64_t> suppressed;
    if (reconnect && config.reconnect_reconciler) {
      std::vector<ReconnectPendingRequest> descriptors;
      descriptors.reserve(ids.size());
      for (const auto id : ids) {
        const auto found = pending.find(id);
        if (found != pending.end()) descriptors.push_back(found->second.metadata);
      }
      try {
        const auto dropped = config.reconnect_reconciler(
            std::span<const ReconnectPendingRequest>(descriptors));
        suppressed.reserve(dropped.size());
        for (const auto id : dropped) {
          if (pending.contains(id)) suppressed.insert(id);
        }
      } catch (...) {
        suppressed.clear();
      }
    }

    for (const auto id : ids) {
      if (!suppressed.contains(id)) write_queue.push_back(id);
    }
    start_write();
  }

  void start_resolution() {
    if (closed || state != State::idle) return;
    if (config.write_observer) {
      on_open();
      return;
    }
    state = State::resolving;
    const auto generation = transport_generation;
    const auto lifetime_guard = lifetime;
    resolver.async_resolve(
        config.endpoint.host, config.endpoint.port,
        [this, generation, lifetime_guard](boost::system::error_code error,
                                           tcp::resolver::results_type results) {
      if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
      if (generation != transport_generation || closed) return;
      if (error) {
        on_transport_failure(FailureCategory::dns,
                             "websocket resolve failed: " + error.message());
        return;
      }
      ws = std::make_unique<WsStream>(io, *tls);
      state = State::connecting;
      asio::async_connect(
          ws->next_layer().next_layer(), results,
          [this, generation, lifetime_guard](boost::system::error_code connect_error,
                                             const tcp::endpoint&) {
        if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
        if (generation != transport_generation || closed) return;
        if (connect_error) {
          on_transport_failure(FailureCategory::tcp,
                               "websocket connect failed: " + connect_error.message());
          return;
        }
        if (SSL_set_tlsext_host_name(ws->next_layer().native_handle(),
                                     config.endpoint.host.c_str()) != 1) {
          on_transport_failure(FailureCategory::tls,
                               "websocket TLS server-name setup failed");
          return;
        }
        state = State::tls_handshake;
        ws->next_layer().async_handshake(
            asio::ssl::stream_base::client,
            [this, generation, lifetime_guard](boost::system::error_code tls_error) {
              if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
              if (generation != transport_generation || closed) return;
              if (tls_error) {
                on_transport_failure(FailureCategory::tls,
                                     "websocket TLS handshake failed: " +
                                         tls_error.message());
                return;
              }
              ws->set_option(websocket::stream_base::timeout::suggested(
                  beast::role_type::client));
              ws->async_handshake(
                  config.endpoint.host, config.endpoint.target,
                  [this, generation, lifetime_guard](
                      boost::system::error_code ws_error) {
                    if (!lifetime_guard->alive.load(std::memory_order_acquire)) return;
                    if (generation != transport_generation || closed) return;
                    if (ws_error) {
                      on_transport_failure(FailureCategory::websocket,
                                           "websocket handshake failed: " +
                                               ws_error.message());
                      return;
                    }
                    on_open();
                  });
            });
      });
    });
  }

  void connect() {
    if (closed) return;
    if (reconnect_scheduled) {
      reconnect_timer.cancel();
      reconnect_scheduled = false;
    }
    start_resolution();
  }

  WebSocketLifecycleSnapshot lifecycle_snapshot() const noexcept {
    WebSocketLifecycleSnapshot snapshot;
    snapshot.status = closed
                          ? WebSocketLifecycle::closing
                          : state == State::open
                                ? WebSocketLifecycle::open
                                : (state == State::idle && !reconnect_scheduled
                                       ? WebSocketLifecycle::idle
                                       : WebSocketLifecycle::reconnecting);
    snapshot.reconnect_attempts = reconnect_attempts;
    snapshot.retry_scheduled = reconnect_scheduled;
    return snapshot;
  }

  bool process_scheduled_retry() {
    if (closed || !reconnect_scheduled || state != State::idle) return false;
    reconnect_timer.cancel();
    reconnect_scheduled = false;
    start_resolution();
    return true;
  }


  WebSocketResponseHandling handle_response(std::string_view text) {
    WebSocketResponseHandling handling;
    const auto response_id = json_number_member(text, "id");
    if (!response_id.has_value()) {
      handling.result.error =
          transport_error(FailureCategory::malformed_response,
                          "malformed websocket response");
      handling.result.category = FailureCategory::malformed_response;
      return handling;
    }
    handling.id = *response_id;
    const auto found = pending.find(*response_id);
    if (found == pending.end()) {
      handling.status = completed.contains(*response_id)
                            ? WebSocketResponseStatus::duplicate_id
                            : WebSocketResponseStatus::unknown_id;
      return handling;
    }

    SubmitCallback callback = std::move(found->second.callback);
    if (found->second.deadline) found->second.deadline->cancel();
    pending.erase(found);
    remember_completed(*response_id);

    const auto status = json_string_member(text, "status");
    const bool failed = json_string_member(text, "type", "error") ||
                        json_string_member(text, "status", "err") ||
                        json_string_member(text, "status", "error");
    SubmitResult result{false, std::nullopt};
    if (status.has_value()) result.status = *status;
    if (const auto value = json_string_member(text, "request_id"); value.has_value()) {
      result.request_id = *value;
    } else if (const auto value = json_string_member(text, "correlation_id");
               value.has_value()) {
      result.request_id = *value;
    }
    if (const auto value = json_string_member(text, "exchange_order_id");
        value.has_value()) {
      result.exchange_order_id = *value;
    }
    if (const auto value = json_string_member(text, "client_order_id");
        value.has_value()) {
      result.client_order_id = *value;
    }
    if (const auto value = json_string_member(text, "reason"); value.has_value()) {
      result.reason = *value;
    } else if (const auto value = json_string_member(text, "category");
               value.has_value()) {
      result.reason = *value;
    }
    if (const auto value = json_decimal_member(text, "quantity"); value.has_value()) {
      result.quantity = *value;
    }
    if (const auto value = json_decimal_member(text, "filled_quantity");
        value.has_value()) {
      result.filled_quantity = *value;
    }
    if (const auto value = json_decimal_member(text, "remaining_quantity");
        value.has_value()) {
      result.remaining_quantity = *value;
    }
    if (const auto value = json_number_member(text, "sequence"); value.has_value()) {
      result.sequence = *value;
    }

    if (!failed && status.has_value() && *status == "ok") {
      result.accepted = true;
      result.error.reset();
    } else if (failed) {
      if (!status.has_value()) result.status = "rejected";
      result.category = FailureCategory::exchange_rejection;
      result.error = transport_error(FailureCategory::exchange_rejection,
                                     "Hyperliquid rejected post request");
    } else {
      result.category = FailureCategory::malformed_response;
      result.error = transport_error(FailureCategory::malformed_response,
                                     "unrecognized Hyperliquid post response");
    }
    handling.result = std::move(result);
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
  submit(std::move(payload), std::move(signature), ReconnectPendingRequest{},
         std::move(callback));
}

void HyperliquidWebSocketGateway::submit(
    std::string payload, std::string signature, ReconnectPendingRequest metadata,
    SubmitCallback callback) {
  if (!callback) return;
  if (impl_->closed) {
    callback(failure_result(FailureCategory::shutdown,
                            "websocket gateway closed"));
    return;
  }
  if (impl_->pending.size() >= impl_->config.max_pending_requests) {
    callback(failure_result(FailureCategory::capacity,
                            "pending websocket request limit reached"));
    return;
  }
  const auto id = impl_->allocate_id();
  if (!id.has_value()) {
    callback(failure_result(FailureCategory::capacity,
                            "websocket request id space exhausted"));
    return;
  }
  metadata.id = *id;
  auto message = std::make_shared<std::string>(
      make_post_envelope(*id, payload, signature));
  auto deadline = std::make_shared<asio::steady_timer>(impl_->io);
  deadline->expires_after(impl_->config.request_timeout);
  impl_->pending.emplace(
      *id, Impl::Pending{std::move(callback), std::move(message),
                         std::move(metadata), deadline});
  const auto lifetime_guard = impl_->lifetime;
  deadline->async_wait([impl = impl_.get(), id = *id, lifetime_guard](
                           boost::system::error_code error) {
    if (error || !lifetime_guard->alive.load(std::memory_order_acquire)) return;
    impl->timeout_pending(id);
  });
  impl_->write_queue.push_back(*id);
  impl_->connect();
  impl_->start_write();
}

void HyperliquidWebSocketGateway::connect() { impl_->connect(); }

void HyperliquidWebSocketGateway::close() {
  if (!impl_ || impl_->closed) return;
  impl_->closed = true;
  impl_->state = Impl::State::closing;
  impl_->reconnect_timer.cancel();
  impl_->reconnect_scheduled = false;
  impl_->clear_transport();
  impl_->fail_pending(FailureCategory::shutdown, "websocket gateway closed");
}

WebSocketResponseHandling HyperliquidWebSocketGateway::handle_response(
    std::string_view text) {
  return impl_->handle_response(text);
}
WebSocketLifecycleSnapshot HyperliquidWebSocketGateway::lifecycle_snapshot() const noexcept {
  return impl_->lifecycle_snapshot();
}

std::size_t HyperliquidWebSocketGateway::reconnect_attempts() const noexcept {
  return impl_->reconnect_attempts;
}

bool HyperliquidWebSocketGateway::process_scheduled_retry() {
  return impl_->process_scheduled_retry();
}

std::size_t HyperliquidWebSocketGateway::pending_size() const noexcept {
  return impl_->pending.size();
}

std::size_t HyperliquidWebSocketGateway::pending_write_size() const noexcept {
  return impl_->write_queue.size() + (impl_->write_active ? 1U : 0U);
}

const WebSocketConfig& HyperliquidWebSocketGateway::config() const noexcept {
  return impl_->config;
}

}  // namespace hyperliquid
