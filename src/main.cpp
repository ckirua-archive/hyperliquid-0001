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
#include <span>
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
      "order_id"};
  for (const std::string_view field : fields) {
    const auto value = json_member(request, field);
    if (!value.has_value()) continue;
    result += ",\"";
    result += field;
    result += "\":";
    result += *value;
  }
}

std::string private_command(std::string_view request) {
  for (const std::string_view key : {"command", "request", "query"}) {
    const auto value = json_member(request, key);
    if (!value.has_value()) continue;
    std::size_t begin = 0;
    skip_json_space(*value, begin);
    if (begin < value->size() && (*value)[begin] == '{')
      return std::string(value->substr(begin));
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

}  // namespace


class Session : public std::enable_shared_from_this<Session> {
 public:
  Session(tcp::socket socket, asio::io_context::executor_type executor,
          Engine& engine, central::ClientId id,
          std::shared_ptr<central::HealthState> health)
      : ws_(std::move(socket)),
        strand_(std::move(executor)),
        engine_(engine),
        health_(std::move(health)),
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
    close_reason_ = reason;
    if (attached_) {
      attached_ = false;
      engine_.detach(id_);
      health_->client_disconnected();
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
           std::shared_ptr<central::HealthState> health)
      : acceptor_(io),
        executor_(io.get_executor()),
        engine_(engine),
        health_(std::move(health)) {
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
          std::move(socket), executor_, engine_, next_id_++, health_);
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
       configured, configured_user, signer_available, live_orders_enabled](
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
          respond(routed.error().json());
          return;
        }
        if (routed->kind == hyperliquid::RoutedCommand::Kind::read_only) {
          respond(routed->response);
          return;
        }
        if (!configured) {
          respond(R"({"ok":false,"error":"configuration_unavailable"})");
          return;
        }
        if (!signer_available || !signer || !nonce_allocator) {
          respond(R"({"ok":false,"error":"signer_unavailable"})");
          return;
        }

        std::string action_payload;
        if (routed->kind == hyperliquid::RoutedCommand::Kind::place_order) {
          const auto* order = routed->order();
          if (order == nullptr ||
              hyperliquid::order_payload(*order, action_payload).has_value()) {
            respond(R"({"ok":false,"error":"invalid_action"})");
            return;
          }
        } else if (routed->kind ==
                   hyperliquid::RoutedCommand::Kind::cancel_order) {
          const auto* cancel = routed->cancel();
          if (cancel == nullptr ||
              hyperliquid::cancel_payload(*cancel, action_payload).has_value()) {
            respond(R"({"ok":false,"error":"invalid_action"})");
            return;
          }
        } else {
          respond(routed->response);
          return;
        }

        try {
          hyperliquid::SignedActionBuilder builder(*nonce_allocator, *signer);
          auto signed_action = builder.build(action_payload);
          if (!signed_action.has_value()) {
            switch (signed_action.error().code) {
              case hyperliquid::SignedActionErrorCode::nonce_allocator_unavailable:
                respond(R"({"ok":false,"error":"nonce_allocator_unavailable"})");
                return;
              case hyperliquid::SignedActionErrorCode::signer_unavailable:
                respond(R"({"ok":false,"error":"signer_unavailable"})");
                return;
              default:
                respond(R"({"ok":false,"error":"signing_failed"})");
                return;
            }
          }
          if (!live_orders_enabled) {
            std::string response =
                R"({"ok":true,"dry_run":true,"envelope":)";
            response += signed_action->serialize_http();
            response += '}';
            respond(std::move(response));
            return;
          }
          if (!websocket_gateway) {
            respond(R"({"ok":false,"error":"upstream_unavailable"})");
            return;
          }
          const bool is_cancel =
              routed->kind == hyperliquid::RoutedCommand::Kind::cancel_order;
          auto completion_holder =
              std::make_shared<central::EngineConfig::PrivateCompletion>(
                  std::move(completion));
          const auto* cancel_request = routed->cancel();
          hyperliquid::ReconnectPendingRequest request_metadata{
              0U,
              configured_user,
              {},
              (is_cancel && cancel_request != nullptr)
                  ? std::to_string(cancel_request->order_id)
                  : std::string{}};
          try {
            websocket_gateway->submit(
                std::string(signed_action->action_json()),
                std::string(signed_action->signature_json()),
                request_metadata,
                [completion_holder, order_state, configured_user, client_id,
                 is_cancel](hyperliquid::SubmitResult result) {
                  if (result.ok()) {
                    hyperliquid::OrderEvent event{
                        configured_user, std::to_string(client_id),
                        is_cancel ? hyperliquid::OrderStatus::canceled
                                  : hyperliquid::OrderStatus::open,
                        "runtime:" + std::to_string(client_id) +
                            (is_cancel ? ":cancel:1" : ":placement:1")};
                    event.sequence = 1U;
                    (void)order_state->apply_event(event);
                  }
                  (*completion_holder)(
                      result.ok()
                          ? std::string{R"({"ok":true,"accepted":true})"}
                          : std::string{
                                R"({"ok":false,"error":"upstream_error"})"});
                });
          } catch (...) {
            (*completion_holder)(R"({"ok":false,"error":"upstream_error"})");
          }
          return;
        } catch (...) {
          respond(R"({"ok":false,"error":"upstream_error"})");
        }
      };

  auto backpressure = std::make_shared<central::BackpressureController>(
      central::BackpressureConfig{100.0, 20.0, 100.0, 20.0, 1024});
  Engine engine({.messages_per_second = 100.0,
                 .burst = 20.0,
                 .shared_token = client_token,
                 .backpressure = std::move(backpressure),
                 .private_async_handler = std::move(private_async_handler)});
  auto health = std::make_shared<central::HealthState>();
  auto listener = std::make_shared<Listener>(
      io, tcp::endpoint(tcp::v4(), port), engine, health);
  asio::signal_set signals(io, SIGINT, SIGTERM);
  listener->run();
  health->mark_ready();
  signals.async_wait(
      [listener, health, websocket_gateway, &signals](beast::error_code ec,
                                                       int) {
        if (ec == asio::error::operation_aborted) return;
        if (ec) return;
        health->start_draining();
        listener->stop();
        if (websocket_gateway) websocket_gateway->close();
        beast::error_code ignored;
        signals.cancel(ignored);
      });
  std::cout << "central-engine listening on " << port << '\n';
  io.run();
  health->mark_stopped();
}
