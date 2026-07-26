#include "engine.hpp"
#include "client_queries.hpp"
#include "command_router.hpp"
#include "hyperliquid_http.hpp"
#include "order_state.hpp"
#include "reconciliation.hpp"
#include "hyperliquid_ws.hpp"
#include "evm_signer.hpp"
#include "signed_action.hpp"
#include "runtime.hpp"
#include "request_deduplicator.hpp"
#include "client_order_registry.hpp"
#include <span>
#include "metrics.hpp"
#include "observability.hpp"
#include "health_http.hpp"
#include "health.hpp"
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <chrono>
#include <functional>
#include <deque>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using Engine = central::Engine<std::function<void(central::ClientId, std::string_view)>>;
namespace {
bool equal_hex_case_insensitive(std::string_view lhs,
                                 std::string_view rhs) noexcept {
  const auto without_prefix = [](std::string_view value) noexcept {
    if (value.size() >= 2 && value[0] == '0' &&
        (value[1] == 'x' || value[1] == 'X'))
      return value.substr(2);
    return value;
  };
  lhs = without_prefix(lhs);
  rhs = without_prefix(rhs);
  if (lhs.size() != rhs.size()) return false;
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    unsigned char left = static_cast<unsigned char>(lhs[i]);
    unsigned char right = static_cast<unsigned char>(rhs[i]);
    if (left >= 'A' && left <= 'F') left =
        static_cast<unsigned char>(left + ('a' - 'A'));
    if (right >= 'A' && right <= 'F') right =
        static_cast<unsigned char>(right + ('a' - 'A'));
    if (left != right) return false;
  }
  return true;
}

void skip_json_space(std::string_view text, std::size_t& position) noexcept {
  while (position < text.size()) {
    const char c = text[position];
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return;
    ++position;
  }
}

bool skip_json_string(std::string_view text, std::size_t& position) noexcept {
  if (position >= text.size() || text[position] != '"') return false;
  ++position;
  while (position < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[position++]);
    if (c == '"') return true;
    if (c < 0x20U) return false;
    if (c == '\\') {
      if (position >= text.size()) return false;
      if (text[position++] == 'u') {
        if (position + 4 > text.size()) return false;
        position += 4;
      }
    }
  }
  return false;
}

bool skip_json_value(std::string_view text, std::size_t& position) noexcept {
  skip_json_space(text, position);
  if (position >= text.size()) return false;
  if (text[position] == '"') return skip_json_string(text, position);
  if (text[position] == '{' || text[position] == '[') {
    const char opening = text[position++];
    const char closing = opening == '{' ? '}' : ']';
    skip_json_space(text, position);
    if (position < text.size() && text[position] == closing) {
      ++position;
      return true;
    }
    for (;;) {
      if (opening == '{') {
        if (!skip_json_string(text, position)) return false;
        skip_json_space(text, position);
        if (position >= text.size() || text[position++] != ':') return false;
      }
      if (!skip_json_value(text, position)) return false;
      skip_json_space(text, position);
      if (position >= text.size()) return false;
      if (text[position] == closing) {
        ++position;
        return true;
      }
      if (text[position++] != ',') return false;
      skip_json_space(text, position);
    }
  }
  const std::size_t begin = position;
  while (position < text.size() && text[position] != ',' &&
         text[position] != '}' && text[position] != ']') {
    ++position;
  }
  return position != begin;
}

std::optional<std::string_view> json_member(std::string_view text,
                                            std::string_view wanted) noexcept {
  std::size_t position = 0;
  skip_json_space(text, position);
  if (position >= text.size() || text[position++] != '{') return std::nullopt;
  skip_json_space(text, position);
  if (position < text.size() && text[position] == '}') return std::nullopt;
  for (;;) {
    const std::size_t key_begin = position;
    if (!skip_json_string(text, position)) return std::nullopt;
    const std::size_t key_end = position;
    skip_json_space(text, position);
    if (position >= text.size() || text[position++] != ':') return std::nullopt;
    skip_json_space(text, position);
    const std::size_t value_begin = position;
    if (!skip_json_value(text, position)) return std::nullopt;
    if (key_end >= key_begin + 2 &&
        text.substr(key_begin + 1, key_end - key_begin - 2) == wanted)
      return text.substr(value_begin, position - value_begin);
    skip_json_space(text, position);
    if (position >= text.size()) return std::nullopt;
    if (text[position] == '}') return std::nullopt;
    if (text[position++] != ',') return std::nullopt;
    skip_json_space(text, position);
  }
}

std::string json_string_value(std::string_view value) {
  std::size_t position = 0;
  if (!skip_json_string(value, position) || position != value.size() ||
      value.size() < 2)
    return {};
  return std::string(value.substr(1, value.size() - 2));
}

void append_private_fields(std::string& result, std::string_view request) {
  constexpr std::string_view fields[] = {
      "asset", "is_buy", "price", "size", "reduce_only", "time_in_force",
      "order_id", "request_id", "client_order_id"};
  for (const std::string_view field : fields) {
    const auto value = json_member(request, field);
    if (!value.has_value()) continue;
    result += ",\"";
    result += field;
    result += "\":";
    result += *value;
  }
}

void append_identity_fields(std::string& result, std::string_view request) {
  for (const std::string_view field : {"request_id", "client_order_id"}) {
    const auto value = json_member(request, field);
    if (!value.has_value()) continue;
    result += ",\"";
    result += field;
    result += "\":";
    result += *value;
  }
}

std::string action_response(bool ok, std::string_view error,
                            std::string_view request_id,
                            std::string_view client_order_id,
                            std::string_view field = {}) {
  std::string response = "{\"ok\":";
  response += ok ? "true" : "false";
  if (!error.empty()) {
    response += ",\"error\":\"";
    response += error;
    response += '"';
  } else if (ok) {
    response += ",\"accepted\":true";
  }
  if (!field.empty()) {
    response += ",\"field\":\"";
    response += hyperliquid::escape_json_string(field);
    response += '"';
  }
  if (!request_id.empty()) {
    response += ",\"request_id\":\"";
    response += hyperliquid::escape_json_string(request_id);
    response += '"';
  }
  if (!client_order_id.empty()) {
    response += ",\"client_order_id\":\"";
    response += hyperliquid::escape_json_string(client_order_id);
    response += '"';
  }
  response += '}';
  return response;
}

std::string dry_run_response(std::string_view envelope,
                             std::string_view request_id,
                             std::string_view client_order_id) {
  std::string response =
      "{\"ok\":true,\"dry_run\":true,\"request_id\":\"";
  response += hyperliquid::escape_json_string(request_id);
  response += "\",\"client_order_id\":\"";
  response += hyperliquid::escape_json_string(client_order_id);
  response += "\",\"envelope\":";
  response += envelope;
  response += '}';
  return response;
}

std::string private_command(std::string_view request) {
  for (const std::string_view key : {"command", "request", "query"}) {
    const auto value = json_member(request, key);
    if (!value.has_value()) continue;
    std::size_t begin = 0;
    skip_json_space(*value, begin);
    if (begin < value->size() && (*value)[begin] == '{') {
      std::string result(value->substr(begin));
      std::size_t end = result.size();
      while (end > 0 &&
             (result[end - 1] == ' ' || result[end - 1] == '\t' ||
              result[end - 1] == '\r' || result[end - 1] == '\n'))
        --end;
      if (end > 0 && result[end - 1] == '}') {

        std::string fields;
        append_identity_fields(fields, request);
        if (!fields.empty()) {
          const bool has_members = end > 2;
          result.insert(end - 1,
                        has_members ? fields : fields.substr(1));
        }
      }
      return result;
    }
    const std::string operation = json_string_value(*value);
    if (operation.empty()) continue;
    std::string result = "{\"op\":";
    result += *value;
    append_private_fields(result, request);
    result += '}';
    return result;
  }
  if (const auto operation = json_member(request, "operation");
      operation.has_value()) {
    const std::string value = json_string_value(*operation);
    if (!value.empty()) {
      std::string result = "{\"op\":\"" + value + "\"";
      append_private_fields(result, request);
      result += '}';
      return result;
    }
  }
  return {};
}
std::string decorate_action_error(std::string response,
                                  std::string_view command) {
  const auto operation = json_member(command, "op");
  if (!operation.has_value()) return response;
  const std::string operation_name = json_string_value(*operation);
  if (operation_name != "place_order" && operation_name != "cancel_order")
    return response;
  const auto request_id_value = json_member(command, "request_id");
  const auto client_order_id_value = json_member(command, "client_order_id");
  const std::string request_id =
      request_id_value.has_value() ? json_string_value(*request_id_value) : "";
  const std::string client_order_id =
      client_order_id_value.has_value()
          ? json_string_value(*client_order_id_value)
          : "";
  if (request_id.empty() && client_order_id.empty()) return response;
  if (response.empty() || response.back() != '}') return response;
  response.pop_back();
  if (response.size() > 1) response += ',';
  if (!request_id.empty()) {
    response += "\"request_id\":\"";
    response += hyperliquid::escape_json_string(request_id);
    response += '"';
  }
  if (!client_order_id.empty()) {
    if (!request_id.empty()) response += ',';
    response += "\"client_order_id\":\"";
    response += hyperliquid::escape_json_string(client_order_id);
    response += '"';
  }
  response += '}';
  return response;
}

std::uint16_t health_port_from_env() noexcept {
  const char* raw = std::getenv("HL_HEALTH_PORT");
  if (raw == nullptr || *raw == '\0') return 0;
  std::uint32_t value = 0;
  for (const char* cursor = raw; *cursor != '\0'; ++cursor) {
    if (*cursor < '0' || *cursor > '9') return 0;
    const auto digit = static_cast<std::uint32_t>(*cursor - '0');
    if (value > (65535U - digit) / 10U) return 0;
    value = value * 10U + digit;
  }
  return static_cast<std::uint16_t>(value);
}

class StdoutEventSink final : public central::EventSink {
 public:
  void write(std::string_view json) noexcept override {
    std::cout << json << '\n';
  }
};

}  // namespace


class Session : public std::enable_shared_from_this<Session> {
 public:
  Session(tcp::socket socket, asio::io_context::executor_type executor,
          Engine& engine, central::ClientId id,
          std::shared_ptr<central::HealthState> health,
          central::Metrics* metrics)
      : ws_(std::move(socket)),
        strand_(std::move(executor)),
        engine_(engine),
        health_(std::move(health)),
        metrics_(metrics),
        id_(id) {}

  void run() {
    asio::dispatch(strand_, [self = shared_from_this()] {
      self->ws_.set_option(
          websocket::stream_base::timeout::suggested(beast::role_type::server));
      self->ws_.read_message_max(kMaxInboundMessage);
      self->accept_in_progress_ = true;
      self->ws_.async_accept(asio::bind_executor(
          self->strand_,
          beast::bind_front_handler(&Session::on_accept, self)));
    });
  }

  void send(std::string_view message) {
    auto payload = std::make_shared<std::string>(message);
    asio::post(strand_, [self = shared_from_this(), payload] {
      if (self->closing_) return;
      if (payload->size() > kMaxOutboundBytes ||
          self->outgoing_.size() >= kMaxOutboundMessages ||
          self->outgoing_bytes_ >
              kMaxOutboundBytes - payload->size()) {
        self->close(websocket::close_reason(
            websocket::close_code::policy_error, "outbound queue full"));
        return;
      }
      self->outgoing_bytes_ += payload->size();
      self->outgoing_.push_back(payload);
      self->write_next();
    });
  }

  void stop() {
    asio::post(strand_, [self = shared_from_this()] { self->close(); });
  }

 private:
  static constexpr std::size_t kMaxInboundMessage = 64 * 1024;
  static constexpr std::size_t kMaxOutboundMessages = 256;
  static constexpr std::size_t kMaxOutboundBytes = 4 * 1024 * 1024;

  void on_accept(beast::error_code ec) {
    accept_in_progress_ = false;
    if (ec) {
      close();
      return;
    }
    if (closing_) return;
    engine_.attach(id_, [weak = weak_from_this()](central::ClientId,
                                                   std::string_view message) {
      if (auto self = weak.lock()) self->send(message);
    });
    attached_ = true;
    health_->client_connected();
    if (metrics_ != nullptr) metrics_->client_connected();
    start_read();
  }

  void start_read() {
    if (closing_ || read_in_progress_) return;
    read_in_progress_ = true;
    ws_.async_read(
        buffer_, asio::bind_executor(
                     strand_,
                     beast::bind_front_handler(&Session::on_read,
                                               shared_from_this())));
  }

  void on_read(beast::error_code ec, std::size_t) {
    read_in_progress_ = false;
    if (ec) {
      if (ec == websocket::error::message_too_big) {
        close(websocket::close_reason(websocket::close_code::too_big,
                                      "message too large"));
      } else {
        close();
      }
      return;
    }

    const bool text = ws_.got_text();
    const auto message = beast::buffers_to_string(buffer_.data());
    buffer_.consume(buffer_.size());
    if (!text) {
      close(websocket::close_reason(websocket::close_code::protocol_error,
                                    "text messages only"));
      return;
    }
    if (closing_) return;
    engine_.receive(id_, message);
    start_read();
  }

  void write_next() {
    if (closing_ || writing_ || outgoing_.empty()) return;
    writing_ = true;
    ws_.text(true);
    ws_.async_write(
        asio::buffer(*outgoing_.front()),
        asio::bind_executor(
            strand_,
            beast::bind_front_handler(&Session::on_write,
                                      shared_from_this())));
  }

  void on_write(beast::error_code ec, std::size_t) {
    writing_ = false;
    if (!outgoing_.empty()) {
      outgoing_bytes_ -= outgoing_.front()->size();
      outgoing_.pop_front();
    }
    if (ec) {
      close();
      return;
    }
    if (closing_) {
      begin_close();
      return;
    }
    write_next();
  }

  void close(websocket::close_reason reason = {}) {
    if (closing_) {
      if (!writing_ && !read_in_progress_ && !accept_in_progress_)
        begin_close();
      return;
    }
    closing_ = true;
    if (attached_) {
      attached_ = false;
      engine_.detach(id_);
      health_->client_disconnected();
      if (metrics_ != nullptr) metrics_->client_disconnected();
    }
    if (writing_ || read_in_progress_ || accept_in_progress_) {
      if (read_in_progress_ || accept_in_progress_) {
        beast::error_code ignored;
        ws_.next_layer().cancel(ignored);
      }
      return;
    }
    begin_close();
  }

  void begin_close() {
    if (close_started_ || writing_ || read_in_progress_ ||
        accept_in_progress_)
      return;
    close_started_ = true;
    outgoing_.clear();
    outgoing_bytes_ = 0;
    if (!ws_.is_open()) {
      shutdown_socket();
      return;
    }
    ws_.async_close(
        close_reason_,
        asio::bind_executor(
            strand_,
            beast::bind_front_handler(&Session::on_close,
                                      shared_from_this())));
  }
  void on_close(beast::error_code) { shutdown_socket(); }

  void shutdown_socket() {
    if (socket_shutdown_) return;
    socket_shutdown_ = true;
    beast::error_code ignored;
    ws_.next_layer().shutdown(tcp::socket::shutdown_both, ignored);
    ws_.next_layer().close(ignored);
  }

  websocket::stream<tcp::socket> ws_;
  asio::strand<asio::io_context::executor_type> strand_;
  beast::flat_buffer buffer_;
  std::deque<std::shared_ptr<std::string>> outgoing_;
  std::size_t outgoing_bytes_{0};
  Engine& engine_;
  std::shared_ptr<central::HealthState> health_;
  central::Metrics* metrics_;
  central::ClientId id_;
  websocket::close_reason close_reason_;
  bool attached_{false};
  bool accept_in_progress_{false};
  bool read_in_progress_{false};
  bool writing_{false};
  bool closing_{false};
  bool close_started_{false};
  bool socket_shutdown_{false};
};

class Listener : public std::enable_shared_from_this<Listener> {
 public:
  Listener(asio::io_context& io, tcp::endpoint endpoint, Engine& engine,
           std::shared_ptr<central::HealthState> health,
           central::Metrics* metrics)
      : acceptor_(io),
        executor_(io.get_executor()),
        engine_(engine),
        health_(std::move(health)),
        metrics_(metrics) {
    beast::error_code ec;
    acceptor_.open(endpoint.protocol(), ec);
    if (ec) throw beast::system_error(ec);
    acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
    acceptor_.bind(endpoint, ec);
    if (ec) throw beast::system_error(ec);
    acceptor_.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) throw beast::system_error(ec);
  }

  void run() {
    if (stopping_) return;
    acceptor_.async_accept(
        beast::bind_front_handler(&Listener::on_accept, shared_from_this()));
  }

  void stop() {
    if (stopping_) return;
    stopping_ = true;
    beast::error_code ec;
    acceptor_.cancel(ec);
    acceptor_.close(ec);
    for (const auto& weak_session : sessions_) {
      if (auto session = weak_session.lock()) session->stop();
    }
    sessions_.clear();
  }

 private:
  void on_accept(beast::error_code ec, tcp::socket socket) {
    if (!ec && !stopping_) {
      sessions_.erase(
          std::remove_if(sessions_.begin(), sessions_.end(),
                         [](const auto& session) { return session.expired(); }),
          sessions_.end());
      auto session = std::make_shared<Session>(
          std::move(socket), executor_, engine_, next_id_++, health_, metrics_);
      sessions_.push_back(session);
      session->run();
    } else if (!ec) {
      beast::error_code ignored;
      socket.close(ignored);
    }
    if (!stopping_) {
      acceptor_.async_accept(
          beast::bind_front_handler(&Listener::on_accept, shared_from_this()));
    }
  }

  tcp::acceptor acceptor_;
  asio::io_context::executor_type executor_;
  Engine& engine_;
  std::shared_ptr<central::HealthState> health_;
  central::Metrics* metrics_;
  central::ClientId next_id_{1};
  std::vector<std::weak_ptr<Session>> sessions_;
  bool stopping_{false};
};
int main(int argc, char** argv) {
  const auto port =
      static_cast<unsigned short>(argc > 1 ? std::atoi(argv[1]) : 8080);
  asio::io_context io;
  const char* client_token_env = std::getenv("HL_CLIENT_TOKEN");
  const std::string client_token =
      client_token_env != nullptr ? client_token_env : std::string{};

  const auto runtime_config = hyperliquid::runtime::load_config();
  const bool configured = runtime_config.has_value();
  const std::string configured_user =
      configured ? runtime_config->user : std::string{};

  std::shared_ptr<hyperliquid::HttpTransport> transport;
  std::shared_ptr<hyperliquid::HyperliquidWebSocketGateway>
      websocket_gateway;
  std::shared_ptr<hyperliquid::Secp256k1ActionSigner> signer;
  std::shared_ptr<hyperliquid::runtime::NonceAllocator> nonce_allocator;
  hyperliquid::ClientQueryHandlers::InfoPost info_post;
  bool signer_available = false;
  if (configured) {
    hyperliquid::HttpConfig http_config;
    http_config.network =
        runtime_config->network == hyperliquid::runtime::Network::mainnet
            ? hyperliquid::Network::mainnet
            : hyperliquid::Network::testnet;
    transport = std::make_shared<hyperliquid::HttpTransport>(http_config);


    try {
      const auto signer_network =
          runtime_config->network == hyperliquid::runtime::Network::mainnet
              ? hyperliquid::Secp256k1Network::mainnet
              : hyperliquid::Secp256k1Network::testnet;
      signer = std::make_shared<hyperliquid::Secp256k1ActionSigner>(
          runtime_config->agent_key, signer_network);
      if (!equal_hex_case_insensitive(runtime_config->agent_address,
                                       signer->address())) {
        signer.reset();
      } else {
        nonce_allocator =
            std::make_shared<hyperliquid::runtime::NonceAllocator>();
        signer_available = true;
      }
    } catch (...) {
      signer.reset();
      nonce_allocator.reset();
    }
    info_post = [transport](std::string request) {
      const hyperliquid::HttpResult result = transport->info(request);
      if (!result.ok())
        return std::string{R"({"status":"err","error":"upstream_error"})"};
      return result.body;
    };
  } else {
    info_post = [](std::string) {
      return std::string{
          R"({"status":"err","error":"configuration_unavailable"})"};
    };
  }
  const bool live_orders_enabled =
      configured && runtime_config->live_orders_enabled;

  auto reconciliation_info_post = info_post;
  auto queries = std::make_shared<hyperliquid::ClientQueryHandlers>(
      std::move(info_post));
  auto router = std::make_shared<hyperliquid::CommandRouter>(
      hyperliquid::ReadOnlyHandler{
          [queries, configured, configured_user](
              std::string_view operation, std::string_view) {
            if (!configured)
              return std::string{
                  R"({"ok":false,"error":"configuration_unavailable"})"};
            if (operation == "balances")
              return queries->balances(configured_user);
            if (operation == "positions")
              return queries->positions(configured_user);
            if (operation == "open_orders")
              return queries->open_orders(configured_user);
            return std::string{
                R"({"ok":false,"error":"unsupported_command"})"};
          }});
  auto order_state = std::make_shared<hyperliquid::OrderStateModel>();
  auto request_deduplicator =
      std::make_shared<hyperliquid::RequestDeduplicator>(
          hyperliquid::RequestDeduplicator::Config{
              4096, std::chrono::minutes{5}});
  auto client_order_registry =
      std::make_shared<hyperliquid::ClientOrderRegistry>(
          hyperliquid::ClientOrderRegistry::Config{
              4096, std::chrono::minutes{5}});
  auto reconciliation_coordinator =
      std::make_shared<hyperliquid::ReconciliationCoordinator>(
          reconciliation_info_post, *order_state);
  if (configured) {
    hyperliquid::WebSocketConfig websocket_config;
    websocket_config.endpoint = hyperliquid::websocket_endpoint(
        runtime_config->network == hyperliquid::runtime::Network::mainnet
            ? hyperliquid::HyperliquidNetwork::mainnet
            : hyperliquid::HyperliquidNetwork::testnet);
    websocket_config.automatic_reconnect = true;
    websocket_config.max_reconnect_attempts = 5;
    websocket_config.reconnect_initial_backoff = std::chrono::milliseconds{100};
    websocket_config.reconnect_max_backoff = std::chrono::seconds{5};
    websocket_config.reconnect_reconciler =
        [reconciliation_coordinator, order_state, configured_user](
            std::span<const hyperliquid::ReconnectPendingRequest> pending) {
          std::vector<std::uint64_t> dropped;
          try {
            if (!reconciliation_coordinator->reconcile(configured_user).has_value())
              return dropped;
            const auto snapshot = order_state->snapshot(configured_user);
            for (const auto& request : pending) {
              if (request.client_order_id.empty() &&
                  request.exchange_order_id.empty())
                continue;
              const auto found = std::any_of(
                  snapshot.begin(), snapshot.end(),
                  [&request](const hyperliquid::OrderRecord& record) {
                    return (!request.client_order_id.empty() &&
                            record.client_order_id == request.client_order_id) ||
                           (!request.exchange_order_id.empty() &&
                            record.exchange_order_id ==
                                request.exchange_order_id);
                  });
              if (found) dropped.push_back(request.id);
            }
          } catch (...) {
            dropped.clear();
          }
          return dropped;
        };
    websocket_gateway = std::make_shared<
        hyperliquid::HyperliquidWebSocketGateway>(io, websocket_config);
    websocket_gateway->connect();
  }
  auto private_async_handler =
      [router, websocket_gateway, signer, nonce_allocator, order_state,
       request_deduplicator, client_order_registry, configured, configured_user,
       signer_available, live_orders_enabled](
          central::ClientId client_id, std::string_view request,
          central::EngineConfig::PrivateCompletion completion) {
        const auto respond = [&completion](std::string response) {
          completion(std::move(response));
        };
        const std::string command = private_command(request);
        if (command.empty()) {
          respond(hyperliquid::CommandRouter::error_json(
              hyperliquid::CommandError{
                  hyperliquid::CommandErrorCode::missing_command,
                  "missing private command", "command", "private"}));
          return;
        }
        const auto routed = router->route(command);
        if (!routed.has_value()) {
          respond(decorate_action_error(routed.error().json(), command));
          return;
        }

        const bool is_place =
            routed->kind == hyperliquid::RoutedCommand::Kind::place_order;
        const bool is_cancel =
            routed->kind == hyperliquid::RoutedCommand::Kind::cancel_order;
        if (!is_place && !is_cancel) {
          respond(routed->response);
          return;
        }
        const auto& request_id = routed->request_id;
        const auto& client_order_id = routed->client_order_id;
        if (request_id.empty()) {
          respond(action_response(false, "missing_field", request_id,
                                  client_order_id, "request_id"));
          return;
        }
        if (client_order_id.empty()) {
          respond(action_response(false, "missing_field", request_id,
                                  client_order_id, "client_order_id"));
          return;
        }
        if (!configured) {
          respond(action_response(false, "configuration_unavailable",
                                  request_id, client_order_id));
          return;
        }
        if (!signer_available || !signer || !nonce_allocator) {
          respond(action_response(false, "signer_unavailable", request_id,
                                  client_order_id));
          return;
        }

        const hyperliquid::RequestKey request_key{client_id, request_id};
        const auto request_reservation =
            request_deduplicator->reserve(request_key);
        if (request_reservation == hyperliquid::Reservation::in_flight) {
          respond(action_response(false, "duplicate_request", request_id,
                                  client_order_id));
          return;
        }
        if (request_reservation == hyperliquid::Reservation::completed) {
          if (const auto cached =
                  request_deduplicator->cached_response(request_key);
              cached.has_value()) {
            respond(*cached);
          } else {
            respond(action_response(false, "duplicate_request", request_id,
                                    client_order_id));
          }
          return;
        }
        if (request_reservation ==
            hyperliquid::Reservation::capacity_exhausted) {
          respond(action_response(false, "capacity_exhausted", request_id,
                                  client_order_id));
          return;
        }

        const auto order_reservation =
            client_order_registry->reserve(client_id, client_order_id);
        if (order_reservation ==
            hyperliquid::ClientOrderRegistry::Reservation::capacity_exhausted) {
          request_deduplicator->release(request_key);
          respond(action_response(false, "capacity_exhausted", request_id,
                                  client_order_id));
          return;
        }
        if (order_reservation ==
            hyperliquid::ClientOrderRegistry::Reservation::invalid_identifier) {
          request_deduplicator->release(request_key);
          respond(action_response(false, "invalid_field", request_id,
                                  client_order_id, "client_order_id"));
          return;
        }
        if (order_reservation ==
            hyperliquid::ClientOrderRegistry::Reservation::ownership_conflict) {
          request_deduplicator->release(request_key);
          respond(action_response(false, "ownership_conflict", request_id,
                                  client_order_id));
          return;
        }
        if (order_reservation ==
                hyperliquid::ClientOrderRegistry::Reservation::in_flight ||
            order_reservation ==
                hyperliquid::ClientOrderRegistry::Reservation::completed) {
          request_deduplicator->release(request_key);
          respond(action_response(false, "duplicate_client_order_id",
                                  request_id, client_order_id));
          return;
        }

        auto completion_holder =
            std::make_shared<central::EngineConfig::PrivateCompletion>(
                std::move(completion));
        const auto fail = [completion_holder, request_deduplicator,
                           client_order_registry, request_key, client_id,
                           client_order_id](std::string response) {
          request_deduplicator->release(request_key);
          client_order_registry->release(client_id, client_order_id);
          (*completion_holder)(std::move(response));
        };

        std::string action_payload;
        if (is_place) {
          const auto* order = routed->order();
          if (order == nullptr ||
              hyperliquid::order_payload(*order, action_payload).has_value()) {
            fail(action_response(false, "invalid_action", request_id,
                                 client_order_id));
            return;
          }
        } else {
          const auto* cancel = routed->cancel();
          if (cancel == nullptr ||
              hyperliquid::cancel_payload(*cancel, action_payload).has_value()) {
            fail(action_response(false, "invalid_action", request_id,
                                 client_order_id));
            return;
          }
        }

        try {
          hyperliquid::SignedActionBuilder builder(*nonce_allocator, *signer);
          auto signed_action = builder.build(action_payload);
          if (!signed_action.has_value()) {
            std::string error = "signing_failed";
            switch (signed_action.error().code) {
              case hyperliquid::SignedActionErrorCode::nonce_allocator_unavailable:
                error = "nonce_allocator_unavailable";
                break;
              case hyperliquid::SignedActionErrorCode::signer_unavailable:
                error = "signer_unavailable";
                break;
              default:
                break;
            }
            fail(action_response(false, error, request_id, client_order_id));
            return;
          }
          if (!live_orders_enabled) {
            const std::string response = dry_run_response(
                signed_action->serialize_http(), request_id, client_order_id);
            const std::string cached =
                action_response(true, {}, request_id, client_order_id);
            request_deduplicator->complete(request_key, cached);
            client_order_registry->complete(client_id, client_order_id, cached);
            (*completion_holder)(response);
            return;
          }
          if (!websocket_gateway) {
            fail(action_response(false, "upstream_unavailable", request_id,
                                 client_order_id));
            return;
          }

          const auto* cancel_request = routed->cancel();
          hyperliquid::ReconnectPendingRequest request_metadata{
              0U,
              configured_user,
              client_order_id,
              (is_cancel && cancel_request != nullptr)
                  ? std::to_string(cancel_request->order_id)
                  : std::string{}};
          try {
            websocket_gateway->submit(
                std::string(signed_action->action_json()),
                std::string(signed_action->signature_json()),
                request_metadata,
                [completion_holder, request_deduplicator,
                 client_order_registry, request_key, order_state,
                 configured_user, client_id, request_id, client_order_id,
                 is_cancel](hyperliquid::SubmitResult result) {
                  const bool definitive =
                      result.ok() || !result.status.empty();
                  std::string response;
                  if (result.ok()) {
                    response = action_response(true, {}, request_id,
                                               client_order_id);
                    hyperliquid::OrderEvent event{
                        configured_user, client_order_id,
                        is_cancel ? hyperliquid::OrderStatus::canceled
                                  : hyperliquid::OrderStatus::open,
                        "runtime:" + request_id};
                    event.exchange_order_id = result.exchange_order_id;
                    event.quantity = result.quantity;
                    event.filled_quantity = result.filled_quantity;
                    event.remaining_quantity = result.remaining_quantity;
                    event.sequence =
                        result.sequence != 0U ? result.sequence : 1U;
                    (void)order_state->apply_event(event);
                  } else {
                    response = action_response(false, "upstream_error",
                                               request_id, client_order_id);
                  }
                  if (definitive) {
                    request_deduplicator->complete(request_key, response);
                    client_order_registry->complete(client_id, client_order_id,
                                                    response);
                  } else {
                    request_deduplicator->release(request_key);
                    client_order_registry->release(client_id, client_order_id);
                  }
                  (*completion_holder)(std::move(response));
                });
          } catch (...) {
            fail(action_response(false, "upstream_unavailable", request_id,
                                 client_order_id));
          }
        } catch (...) {
          fail(action_response(false, "upstream_error", request_id,
                               client_order_id));
        }
      };
  central::Metrics metrics;
  central::EngineConfig engine_config;
  engine_config.messages_per_second = 1000.0;
  engine_config.burst = 100.0;
  engine_config.shared_token = client_token;
  engine_config.metrics = &metrics;
  engine_config.private_async_handler = private_async_handler;
  Engine engine(engine_config);
  auto health = std::make_shared<central::HealthState>();
  auto listener = std::make_shared<Listener>(
      io, tcp::endpoint(tcp::v4(), port), engine, health, &metrics);
  asio::signal_set signals(io, SIGINT, SIGTERM);
  StdoutEventSink event_sink;
  central::EventLogger event_logger(event_sink);
  central::HealthHttpConfig health_http_config;
  health_http_config.host = "127.0.0.1";
  health_http_config.port = health_port_from_env();
  central::HealthHttpProviders health_http_providers;
  health_http_providers.live_json = [health] { return health->live_json(); };
  health_http_providers.ready_json =
      [health] { return health->readiness_json(); };
  health_http_providers.metrics_json =
      [&metrics] { return metrics.metrics_json(); };
  health_http_providers.lifecycle_status =
      [health](std::string_view route) {
        if (route == "/ready") return health->is_ready() ? 200 : 503;
        return health->is_live() ? 200 : 503;
      };
  central::HealthHttpServer health_http(
      io, std::move(health_http_config), std::move(health_http_providers));
  if (health_http.start()) {
    event_logger.log(central::Severity::info, "health_http_started",
                     {{"transport", "loopback"},
                      {"port", std::to_string(health_http.bound_port())}});
  } else {
    event_logger.log(central::Severity::error, "health_http_start_failed",
                     {{"transport", "loopback"}});
  }
  listener->run();
  event_logger.log(central::Severity::info, "websocket_listener_started",
                   {{"transport", "websocket"}});
  health->mark_ready();
  event_logger.log(central::Severity::info, "lifecycle_ready",
                   {{"state", "ready"}});
  signals.async_wait(
      [listener, health, websocket_gateway, &signals, &health_http,
       &event_logger](beast::error_code ec, int) {
        if (ec == asio::error::operation_aborted) return;
        if (ec) return;
        health->start_draining();
        event_logger.log(central::Severity::info, "lifecycle_draining",
                         {{"state", "draining"}});
        listener->stop();
        event_logger.log(central::Severity::info, "websocket_listener_stopped",
                         {{"transport", "websocket"}});
        health_http.stop();
        event_logger.log(central::Severity::info, "health_http_stopped",
                         {{"transport", "loopback"}});
        if (websocket_gateway) websocket_gateway->close();
        beast::error_code ignored;
        signals.cancel(ignored);
      });
  std::cout << "central-engine listening on " << port << '\n';
  io.run();
  health->mark_stopped();
  event_logger.log(central::Severity::info, "lifecycle_stopped",
                   {{"state", "stopped"}});
}
