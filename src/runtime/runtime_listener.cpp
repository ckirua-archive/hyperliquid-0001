#include "runtime_listener.hpp"

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <sys/un.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace hyperliquid::runtime {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using LocalSocket = asio::local::stream_protocol::socket;
using Sender =
    std::function<void(central::ClientId, std::string_view)>;
using ListenerEngine = central::Engine<Sender>;

constexpr std::string_view kPrincipalHeader{"X-Central-Principal"};
constexpr std::string_view kOrdersTarget{"/v1/orders"};
constexpr std::size_t kMaximumBacklog = 4096U;
constexpr std::size_t kMaximumOutboundBytes = 16U * 1024U * 1024U;
constexpr std::size_t kMaximumOutboundMessages = 4096U;
constexpr std::size_t kMaximumSessions = 65'536U;

[[nodiscard]] bool valid_duration(std::chrono::milliseconds value) noexcept {
  return value > std::chrono::milliseconds::zero() &&
         value <= std::chrono::hours{24};
}

[[nodiscard]] bool valid_config(const RuntimeListenerConfig& config) noexcept {
  const std::filesystem::path path{config.socket_path};
  return path.is_absolute() && config.socket_path.size() <
                                   sizeof(sockaddr_un::sun_path) &&
         config.credential_registry && config.private_request_validator &&
         config.engine.private_async_handler &&
         config.max_request_bytes > 0U &&
         config.max_request_bytes <= 1024U * 1024U &&
         config.max_outbound_bytes > 0U &&
         config.max_outbound_bytes <= kMaximumOutboundBytes &&
         config.max_outbound_messages > 0U &&
         config.max_outbound_messages <= kMaximumOutboundMessages &&
         config.listen_backlog > 0U &&
         config.listen_backlog <= kMaximumBacklog &&
         config.max_concurrent_sessions > 0U &&
         config.max_concurrent_sessions <= kMaximumSessions &&
         valid_duration(config.handshake_timeout) &&
         valid_duration(config.idle_timeout) &&
         valid_duration(config.maximum_session);
}

[[nodiscard]] bool exact_allowed_origin(
    const std::vector<std::string>& allowed,
    std::optional<std::string_view> supplied) noexcept {
  if (!supplied) return true;
  if (allowed.empty()) return false;
  return std::ranges::any_of(allowed, [&](const std::string& configured) {
    return std::string_view{configured} == *supplied;
  });
}

[[nodiscard]] bool stale_socket_owned_by_process(
    const std::string& path) noexcept {
  struct stat status {};
  if (::lstat(path.c_str(), &status) != 0) return errno == ENOENT;
  return S_ISSOCK(status.st_mode) && status.st_uid == ::geteuid() &&
         status.st_gid == ::getegid();
}

[[nodiscard]] bool secure_socket_parent(const std::string& path) noexcept {
  const auto parent = std::filesystem::path{path}.parent_path();
  struct stat status {};
  return !parent.empty() && ::lstat(parent.c_str(), &status) == 0 &&
         S_ISDIR(status.st_mode) && status.st_uid == ::geteuid() &&
         (status.st_mode & 0022) == 0;
}

[[nodiscard]] constexpr std::string_view validation_error_body(
    PrivateRequestValidation validation) noexcept {
  switch (validation) {
    case PrivateRequestValidation::malformed:
      return R"({"error":"invalid_request"})";
    case PrivateRequestValidation::unsupported:
      return R"({"error":"unsupported_command"})";
    case PrivateRequestValidation::invalid_identity:
      return R"({"error":"invalid_identity"})";
    case PrivateRequestValidation::valid:
      break;
  }
  return R"({"error":"invalid_request"})";
}

class Session final : public std::enable_shared_from_this<Session> {
 public:
  Session(LocalSocket socket, central::ClientId connection_id,
          std::shared_ptr<central::ClientAuthenticator> authenticator,
          std::shared_ptr<ListenerEngine> engine,
          std::vector<std::string> allowed_origins,
          const RuntimeListenerConfig& config,
          std::function<void(central::ClientId)> on_stopped)
      : websocket_(std::move(socket)),
        connection_id_(connection_id),
        authenticator_(std::move(authenticator)),
        engine_(std::move(engine)),
        allowed_origins_(std::move(allowed_origins)),
        private_request_validator_(config.private_request_validator),
        max_request_bytes_(config.max_request_bytes),
        max_outbound_bytes_(config.max_outbound_bytes),
        max_outbound_messages_(config.max_outbound_messages),
        handshake_timeout_(config.handshake_timeout),
        idle_timeout_(config.idle_timeout),
        maximum_session_(config.maximum_session),
        handshake_timer_(websocket_.get_executor()),
        idle_timer_(websocket_.get_executor()),
        session_timer_(websocket_.get_executor()),
        on_stopped_(std::move(on_stopped)) {
    parser_.body_limit(0U);
    parser_.header_limit(central::UpgradeRequest::max_header_bytes);
  }

  void run() {
    handshake_timer_.expires_after(handshake_timeout_);
    handshake_timer_.async_wait(
        [self = shared_from_this()](const boost::system::error_code& error) {
          if (!error) self->close();
        });
    http::async_read(
        websocket_.next_layer(), input_, parser_,
        [self = shared_from_this()](const boost::system::error_code& error,
                                    std::size_t) { self->on_http(error); });
  }

  void stop() noexcept {
    asio::post(websocket_.get_executor(),
               [self = shared_from_this()] { self->close(); });
  }

 private:
  using Request = http::request<http::empty_body>;

  [[nodiscard]] static std::optional<std::string_view> header(
      const Request& request, http::field name) noexcept {
    const auto found = request.find(name);
    if (found == request.end()) return std::nullopt;
    return std::string_view{found->value().data(), found->value().size()};
  }

  [[nodiscard]] static std::optional<std::string_view> header(
      const Request& request, std::string_view name) noexcept {
    const auto found = request.find(name);
    if (found == request.end()) return std::nullopt;
    return std::string_view{found->value().data(), found->value().size()};
  }

  void on_http(const boost::system::error_code& error) {
    handshake_timer_.cancel();
    if (error) return close();

    Request request = parser_.release();
    if (request.method() != http::verb::get ||
        std::string_view{request.target().data(), request.target().size()} !=
            kOrdersTarget ||
        request.count(http::field::authorization) > 1U ||
        request.count(kPrincipalHeader) > 1U) {
      return reject(http::status::bad_request,
                    R"({"error":"invalid_upgrade"})");
    }

    std::size_t header_bytes = 0U;
    std::size_t header_fields = 0U;
    for (const auto& field : request) {
      if (header_bytes > central::UpgradeRequest::max_header_bytes -
                             std::min(central::UpgradeRequest::max_header_bytes,
                                      field.name_string().size() +
                                          field.value().size())) {
        return reject(http::status::request_header_fields_too_large,
                      R"({"error":"headers_too_large"})");
      }
      header_bytes += field.name_string().size() + field.value().size();
      ++header_fields;
    }

    const auto supplied_origin = header(request, http::field::origin);
    if (!exact_allowed_origin(allowed_origins_, supplied_origin)) {
      return reject(http::status::forbidden, R"({"error":"forbidden"})");
    }

    ucred peer{};
    socklen_t peer_size = sizeof(peer);
    if (::getsockopt(websocket_.next_layer().native_handle(), SOL_SOCKET,
                     SO_PEERCRED, &peer, &peer_size) != 0 ||
        peer_size != sizeof(peer) || peer.pid <= 0) {
      return reject(http::status::unauthorized,
                    R"({"error":"unauthorized"})");
    }

    const auto target = std::string_view{request.target().data(),
                                         request.target().size()};
    const auto host = header(request, http::field::host).value_or(
        std::string_view{});
    central::UpgradeRequest upgrade{
        .target = target,
        .host = host,
        .origin = supplied_origin,
        .authorization = header(request, http::field::authorization),
        .forwarded_principal = header(request, kPrincipalHeader),
        .peer = central::PeerCredentials::unix_peer(
            static_cast<std::uint32_t>(peer.uid),
            static_cast<std::uint32_t>(peer.pid),
            static_cast<std::uint32_t>(peer.gid)),
        .header_bytes = header_bytes,
        .header_fields = header_fields,
        .authorization_headers = request.count(http::field::authorization),
        .forwarded_principal_headers = request.count(kPrincipalHeader)};
    auto authentication =
        authenticator_->authenticate(connection_id_, upgrade);
    if (!authentication) {
      const auto status = static_cast<http::status>(authentication.error().http_status);
      return reject(status, central::auth_failure_body(authentication.error()));
    }

    authentication_.emplace(*authentication);
    websocket_.read_message_max(max_request_bytes_);
    engine_->attach(
        std::move(*authentication),
        [weak = weak_from_this()](central::ClientId,
                                  std::string_view response) {
          if (auto self = weak.lock()) self->send(response);
        });
    attached_ = true;
    websocket_.async_accept(
        request,
        [self = shared_from_this()](const boost::system::error_code& accepted) {
          self->on_accept(accepted);
        });
  }

  void reject(http::status status, std::string_view body) {
    auto response = std::make_shared<http::response<http::string_body>>(
        status, 11);
    response->set(http::field::content_type, "application/json");
    response->set(http::field::connection, "close");
    response->body() = body;
    response->prepare_payload();
    http::async_write(
        websocket_.next_layer(), *response,
        [self = shared_from_this(), response](
            const boost::system::error_code&, std::size_t) { self->close(); });
  }

  void on_accept(const boost::system::error_code& error) {
    if (error) return close();
    session_timer_.expires_after(maximum_session_);
    session_timer_.async_wait(
        [self = shared_from_this()](const boost::system::error_code& timer_error) {
          if (!timer_error) self->close();
        });
    arm_idle_timeout();
    read();
  }

  void arm_idle_timeout() {
    idle_timer_.expires_after(idle_timeout_);
    idle_timer_.async_wait(
        [self = shared_from_this()](const boost::system::error_code& error) {
          if (!error) self->close();
        });
  }

  void read() {
    if (closed_) return;
    websocket_.async_read(
        input_, [self = shared_from_this()](
                    const boost::system::error_code& error, std::size_t) {
          if (error || !self->websocket_.got_text()) return self->close();
          self->idle_timer_.cancel();
          const std::string request =
              beast::buffers_to_string(self->input_.data());
          self->input_.consume(self->input_.size());
          PrivateRequestValidation validation;
          try {
            validation = self->private_request_validator_(
                *self->authentication_, request);
          } catch (...) {
            return self->close();
          }
          if (validation == PrivateRequestValidation::valid) {
            self->engine_->receive(self->connection_id_, request);
          } else {
            self->send(validation_error_body(validation));
          }
          self->arm_idle_timeout();
          self->read();
        });
  }

  void send(std::string_view message) {
    std::shared_ptr<std::string> payload;
    try {
      payload = std::make_shared<std::string>(message);
    } catch (...) {
      close();
      return;
    }
    asio::post(websocket_.get_executor(),
               [self = shared_from_this(), payload = std::move(payload)] {
      if (self->closed_ ||
          payload->size() > self->max_outbound_bytes_ ||
          self->outgoing_.size() >= self->max_outbound_messages_ ||
          self->outgoing_bytes_ >
              self->max_outbound_bytes_ - payload->size()) {
        self->close();
        return;
      }
      self->outgoing_bytes_ += payload->size();
      self->outgoing_.push_back(std::move(payload));
      self->write();
    });
  }

  void write() {
    if (closed_ || write_in_progress_ || outgoing_.empty()) return;
    write_in_progress_ = true;
    websocket_.text(true);
    websocket_.async_write(
        asio::buffer(*outgoing_.front()),
        [self = shared_from_this()](const boost::system::error_code& error,
                                    std::size_t) {
          self->write_in_progress_ = false;
          if (error) return self->close();
          self->outgoing_bytes_ -= self->outgoing_.front()->size();
          self->outgoing_.pop_front();
          self->write();
        });
  }

  void close() noexcept {
    if (closed_) return;
    closed_ = true;
    if (attached_) {
      attached_ = false;
      engine_->detach(connection_id_);
    }
    boost::system::error_code ignored;
    handshake_timer_.cancel();
    idle_timer_.cancel();
    session_timer_.cancel();
    websocket_.next_layer().cancel(ignored);
    websocket_.next_layer().close(ignored);
    if (on_stopped_) on_stopped_(connection_id_);
  }

  websocket::stream<LocalSocket> websocket_;
  central::ClientId connection_id_;
  std::shared_ptr<central::ClientAuthenticator> authenticator_;
  std::shared_ptr<ListenerEngine> engine_;
  std::vector<std::string> allowed_origins_;
  PrivateRequestValidator private_request_validator_;
  std::optional<central::AuthenticatedConnection> authentication_;
  std::size_t max_request_bytes_;
  std::size_t max_outbound_bytes_;
  std::size_t max_outbound_messages_;
  std::chrono::milliseconds handshake_timeout_;
  std::chrono::milliseconds idle_timeout_;
  std::chrono::milliseconds maximum_session_;
  http::request_parser<http::empty_body> parser_;
  beast::flat_buffer input_;
  asio::steady_timer handshake_timer_;
  asio::steady_timer idle_timer_;
  asio::steady_timer session_timer_;
  std::deque<std::shared_ptr<std::string>> outgoing_;
  std::size_t outgoing_bytes_{0U};
  std::function<void(central::ClientId)> on_stopped_;
  bool attached_{false};
  bool write_in_progress_{false};
  bool closed_{false};
};

}  // namespace

struct RuntimePrivateListener::Impl final
    : public std::enable_shared_from_this<RuntimePrivateListener::Impl> {
  Impl(asio::io_context& supplied_io, RuntimeListenerConfig supplied_config,
       std::shared_ptr<central::ClientAuthenticator> supplied_authenticator)
      : io(supplied_io),
        config(std::move(supplied_config)),
        authenticator(std::move(supplied_authenticator)),
        engine(std::make_shared<ListenerEngine>(config.engine)),
        acceptor(io) {}

  [[nodiscard]] std::expected<void, RuntimeListenerError> start() noexcept {
    std::lock_guard lock{mutex};
    if (is_running) return {};

    if (!secure_socket_parent(config.socket_path))
      return std::unexpected(RuntimeListenerError::unsafe_socket_path);
    struct stat status {};
    if (::lstat(config.socket_path.c_str(), &status) == 0) {
      if (!stale_socket_owned_by_process(config.socket_path) ||
          ::unlink(config.socket_path.c_str()) != 0) {
        return std::unexpected(RuntimeListenerError::unsafe_socket_path);
      }
    } else if (errno != ENOENT) {
      return std::unexpected(RuntimeListenerError::unsafe_socket_path);
    }

    boost::system::error_code error;
    acceptor.open(asio::local::stream_protocol{}, error);
    if (error)
      return std::unexpected(RuntimeListenerError::bind_failed);
    acceptor.bind(
        asio::local::stream_protocol::endpoint{config.socket_path}, error);
    if (error) {
      acceptor.close(error);
      return std::unexpected(RuntimeListenerError::bind_failed);
    }
    if (::chmod(config.socket_path.c_str(), 0660) != 0) {
      acceptor.close(error);
      (void)::unlink(config.socket_path.c_str());
      return std::unexpected(RuntimeListenerError::permission_failed);
    }
    acceptor.listen(static_cast<int>(config.listen_backlog), error);
    if (error) {
      acceptor.close(error);
      (void)::unlink(config.socket_path.c_str());
      return std::unexpected(RuntimeListenerError::listen_failed);
    }
    is_running = true;
    accept_next();
    return {};
  }

  void accept_next() {
    acceptor.async_accept(
        [self = shared_from_this()](const boost::system::error_code& error,
                                    LocalSocket socket) {
          self->accepted(error, std::move(socket));
        });
  }

  void accepted(const boost::system::error_code& error, LocalSocket socket) {
    std::shared_ptr<Session> session;
    {
      std::lock_guard lock{mutex};
      if (!is_running) {
        boost::system::error_code ignored;
        socket.close(ignored);
        return;
      }
      if (!error && sessions.size() < config.max_concurrent_sessions) {
        const auto id = next_connection.fetch_add(1U, std::memory_order_relaxed);
        const std::weak_ptr<Impl> weak = weak_from_this();
        session = std::make_shared<Session>(
            std::move(socket), id, authenticator, engine,
            config.allowed_origins, config,
            [weak](central::ClientId stopped) {
              if (const auto self = weak.lock()) {
                std::lock_guard session_lock{self->mutex};
                self->sessions.erase(stopped);
              }
            });
        sessions.emplace(id, session);
      } else if (!error) {
        boost::system::error_code ignored;
        socket.close(ignored);
      }
    }
    if (session) session->run();
    std::lock_guard lock{mutex};
    if (is_running) accept_next();
  }

  void stop() noexcept {
    std::vector<std::shared_ptr<Session>> active;
    {
      std::lock_guard lock{mutex};
      if (!is_running) return;
      is_running = false;
      boost::system::error_code ignored;
      acceptor.cancel(ignored);
      acceptor.close(ignored);
      for (auto iterator = sessions.begin(); iterator != sessions.end();) {
        if (auto session = iterator->second.lock()) {
          active.push_back(std::move(session));
          ++iterator;
        } else {
          iterator = sessions.erase(iterator);
        }
      }
      sessions.clear();
    }
    for (const auto& session : active) session->stop();
    struct stat status {};
    if (::lstat(config.socket_path.c_str(), &status) == 0 &&
        stale_socket_owned_by_process(config.socket_path)) {
      (void)::unlink(config.socket_path.c_str());
    }
  }

  asio::io_context& io;
  RuntimeListenerConfig config;
  std::shared_ptr<central::ClientAuthenticator> authenticator;
  std::shared_ptr<ListenerEngine> engine;
  asio::local::stream_protocol::acceptor acceptor;
  mutable std::mutex mutex;
  std::unordered_map<central::ClientId, std::weak_ptr<Session>> sessions;
  std::atomic_uint64_t next_connection{1U};
  bool is_running{false};
};

RuntimePrivateListener::RuntimePrivateListener(
    std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

RuntimePrivateListener::~RuntimePrivateListener() { stop(); }

std::expected<void, RuntimeListenerError> RuntimePrivateListener::start()
    noexcept {
  return impl_->start();
}

void RuntimePrivateListener::stop() noexcept { impl_->stop(); }

bool RuntimePrivateListener::running() const noexcept {
  std::lock_guard lock{impl_->mutex};
  return impl_->is_running;
}

const std::string& RuntimePrivateListener::socket_path() const noexcept {
  return impl_->config.socket_path;
}

std::expected<std::unique_ptr<RuntimePrivateListener>, RuntimeListenerError>
make_runtime_private_listener(asio::io_context& io,
                              RuntimeListenerConfig config) {
  if (!valid_config(config))
    return std::unexpected(RuntimeListenerError::invalid_configuration);
  auto authentication = central::ClientAuthenticator::create(
      config.authentication, config.credential_registry);
  if (!authentication)
    return std::unexpected(RuntimeListenerError::authentication_unavailable);
  try {
    auto shared_authenticator =
        std::shared_ptr<central::ClientAuthenticator>(std::move(*authentication));
    auto impl = std::make_shared<RuntimePrivateListener::Impl>(
        io, std::move(config), std::move(shared_authenticator));
    return std::unique_ptr<RuntimePrivateListener>{
        new RuntimePrivateListener{std::move(impl)}};
  } catch (...) {
    return std::unexpected(RuntimeListenerError::invalid_configuration);
  }
}

}  // namespace hyperliquid::runtime
