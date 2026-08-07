#include <algorithm>
#include "health_http.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <atomic>
#include <mutex>
#include <vector>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace central {
namespace {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;

constexpr std::size_t kDefaultRequestLimit = 8192U;

std::string error_body(std::string_view code) {
  std::string body;
  body.reserve(code.size() + 13U);
  body += "{\"error\":\"";
  body += code;
  body += "\"}";
  return body;
}

std::string_view reason_phrase(int status) noexcept {
  switch (status) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 413:
      return "Payload Too Large";
    case 500:
      return "Internal Server Error";
    case 503:
      return "Service Unavailable";
    default:
      return "Internal Server Error";
  }
}

int valid_status(int status, int fallback) noexcept {
  return status >= 100 && status <= 599 ? status : fallback;
}

}  // namespace

struct HealthHttpServer::Impl final
    : std::enable_shared_from_this<HealthHttpServer::Impl> {
  struct Session final : std::enable_shared_from_this<Session> {
    Session(tcp::socket socket, std::size_t request_limit,
            HealthHttpProviders providers, std::function<void(Session*)> on_close)
        : socket_(std::move(socket)),
          request_limit_(request_limit),
          providers_(std::move(providers)),
          on_close_(std::move(on_close)) {
      request_.reserve(request_limit_ < 4096U ? request_limit_ : 4096U);
    }

    void start() {
      read_more();
    }

   private:
    void read_more() {
      const auto self = shared_from_this();
      socket_.async_read_some(
          asio::buffer(read_buffer_),
          [self](const boost::system::error_code& error, std::size_t count) {
            self->on_read(error, count);
          });
    }

    void on_read(const boost::system::error_code& error, std::size_t count) {
      if (error) {
        close();
        return;
      }
      if (count == 0U) {
        read_more();
        return;
      }
      if (count > request_limit_ || request_.size() > request_limit_ - count) {
        send_error(413, "request_too_large");
        return;
      }

      request_.append(read_buffer_.data(), count);
      const std::size_t header_end = request_.find("\r\n\r\n");
      if (header_end == std::string::npos) {
        if (request_.size() >= request_limit_) {
          send_error(413, "request_too_large");
        } else {
          read_more();
        }
        return;
      }
      handle_request(std::string_view(request_).substr(0, header_end));
    }


    void handle_request(std::string_view headers) {
      const std::size_t line_end = headers.find("\r\n");
      if (line_end == std::string::npos) {
        send_error(400, "bad_request");
        return;
      }
      const std::string_view line = headers.substr(0, line_end);
      const std::size_t first_space = line.find(' ');
      const std::size_t second_space =
          first_space == std::string_view::npos
              ? std::string_view::npos
              : line.find(' ', first_space + 1U);
      if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
          first_space == 0U || second_space == first_space + 1U ||
          second_space + 1U >= line.size()) {
        send_error(400, "bad_request");
        return;
      }

      const std::string_view method = line.substr(0, first_space);
      const std::string_view target =
          line.substr(first_space + 1U, second_space - first_space - 1U);
      const std::string_view version = line.substr(second_space + 1U);
      if (version != "HTTP/1.0" && version != "HTTP/1.1") {
        send_error(400, "bad_request");
        return;
      }
      if (method != "GET") {
        send_error(405, "method_not_allowed", true);
        return;
      }

      if (target == "/live") {
        respond_json(target, providers_.live_json, live_status());
      } else if (target == "/ready") {
        respond_json(target, providers_.ready_json, ready_status());
      } else if (target == "/metrics") {
        respond_json(target, providers_.metrics_json, 200);
      } else {
        send_error(404, "not_found");
      }
    }

    int live_status() const {
      try {
        if (providers_.live_status) {
          return valid_status(providers_.live_status("/live"), 200);
        }
        if (providers_.lifecycle_status) {
          return valid_status(providers_.lifecycle_status("/live"), 200);
        }
      } catch (...) {
        return 500;
      }
      return 0;
    }

    int ready_status() const {
      try {
        if (providers_.ready_status) {
          return valid_status(providers_.ready_status("/ready"), 503);
        }
        if (providers_.lifecycle_status) {
          return valid_status(providers_.lifecycle_status("/ready"), 503);
        }
      } catch (...) {
        return 500;
      }
      return 0;
    }

    static int infer_status(std::string_view route, std::string_view body,
                            int fallback) noexcept {
      if (route == "/live" && body.find("\"state\":\"stopped\"") !=
                                  std::string_view::npos) {
        return 503;
      }
      if (route == "/ready") {
        return body.find("\"state\":\"ready\"") != std::string_view::npos
                   ? 200
                   : fallback;
      }
      return fallback;
    }

    void respond_json(std::string_view route, const HealthJsonProvider& provider,
                      int status) {
      std::string body;
      try {
        body = provider ? provider() : std::string("{}");
      } catch (...) {
        send_error(500, "internal_error");
        return;
      }
      if (status == 0) {
        status = infer_status(route, body, route == "/ready" ? 503 : 200);
      }
      send_response(status, std::move(body), false);
    }

    void send_error(int status, std::string_view code, bool allow_get = false) {
      send_response(status, error_body(code), allow_get);
    }

    void send_response(int status, std::string body, bool allow_get) {
      if (response_started_) return;
      response_started_ = true;
      request_.clear();
      status = valid_status(status, 500);
      response_.reserve(body.size() + 192U);
      response_ += "HTTP/1.1 ";
      response_ += std::to_string(status);
      response_ += " ";
      response_ += reason_phrase(status);
      response_ += "\r\nContent-Type: application/json\r\nContent-Length: ";
      response_ += std::to_string(body.size());
      response_ += "\r\nConnection: close\r\n";
      if (allow_get) response_ += "Allow: GET\r\n";
      response_ += "\r\n";
      response_ += body;

      write_pending_ = true;
      const auto self = shared_from_this();
      asio::async_write(
          socket_, asio::buffer(response_),
          [self](const boost::system::error_code&, std::size_t) {
            self->write_pending_ = false;
            self->response_.clear();
            self->response_.shrink_to_fit();
            self->close();
          });
    }

   public:
    void close() noexcept {
      if (closed_) return;
      closed_ = true;
      boost::system::error_code ignored;
      socket_.shutdown(tcp::socket::shutdown_both, ignored);
      socket_.close(ignored);
      // Keep an in-flight write buffer alive until Asio invokes its
      // completion handler, including when stop() cancels the socket.
      if (!write_pending_) {
        response_.clear();
        response_.shrink_to_fit();
      }
      if (on_close_) on_close_(this);
    }
   private:

    tcp::socket socket_;
    const std::size_t request_limit_;
    HealthHttpProviders providers_;
    std::function<void(Session*)> on_close_;
    std::array<char, 4096> read_buffer_{};
    std::string request_{};
    std::string response_{};
    bool response_started_{false};
    bool write_pending_{false};
    bool closed_{false};
  };

  Impl(asio::io_context& io, HealthHttpConfig config,
       HealthHttpProviders providers)
      : io_(io),
        config_(std::move(config)),
        providers_(std::move(providers)),
        acceptor_(io) {
    request_limit_ = config_.max_request_size != 0U
                         ? config_.max_request_size
                         : config_.max_request_bytes;
    if (request_limit_ == 0U) request_limit_ = kDefaultRequestLimit;
  }

  bool start() noexcept {
    if (closed_.load(std::memory_order_acquire) ||
        running_.load(std::memory_order_acquire)) {
      return running_.load(std::memory_order_acquire);
    }

    boost::system::error_code error;
    asio::ip::address address;
    if (config_.host.empty() || config_.host == "localhost") {
      address = asio::ip::make_address("127.0.0.1", error);
    } else {
      address = asio::ip::make_address(config_.host, error);
    }
    // This API is intentionally local-only.  Refuse a non-loopback address
    // rather than accidentally exposing health data to a network interface.
    if (error || !address.is_loopback()) return false;

    const tcp::endpoint endpoint(address, config_.port);
    acceptor_.open(endpoint.protocol(), error);
    if (error) return false;
    acceptor_.set_option(tcp::acceptor::reuse_address(true), error);
    if (error) {
      close_acceptor();
      return false;
    }
    acceptor_.bind(endpoint, error);
    if (error) {
      close_acceptor();
      return false;
    }
    acceptor_.listen(asio::socket_base::max_listen_connections, error);
    if (error) {
      close_acceptor();
      return false;
    }

    bound_port_.store(acceptor_.local_endpoint(error).port(),
                      std::memory_order_release);
    if (error) {
      close_acceptor();
      bound_port_.store(0U, std::memory_order_release);
      return false;
    }
    running_.store(true, std::memory_order_release);
    do_accept();
    return true;
  }

  void stop() noexcept {
    closed_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    close_acceptor();
    bound_port_.store(0U, std::memory_order_release);
    std::vector<std::shared_ptr<Session>> sessions;
    {
      std::lock_guard lock(sessions_mutex_);
      sessions = std::move(sessions_);
    }
    for (const auto& session : sessions) {
      if (session) session->close();
    }
  }

  [[nodiscard]] bool running() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint16_t bound_port() const noexcept {
    return bound_port_.load(std::memory_order_acquire);
  }

  void remove_session(Session* closed_session) noexcept {
    std::lock_guard lock(sessions_mutex_);
    const auto found = std::find_if(
        sessions_.begin(), sessions_.end(),
        [closed_session](const auto& session) {
          return session.get() == closed_session;
        });
    if (found != sessions_.end()) sessions_.erase(found);
  }

 private:
  void close_acceptor() noexcept {
    boost::system::error_code ignored;
    acceptor_.cancel(ignored);
    acceptor_.close(ignored);
  }

  void do_accept() {
    const auto self = shared_from_this();
    acceptor_.async_accept(
        [self](const boost::system::error_code& error, tcp::socket socket) {
          if (!error && self->running()) {
            const auto session = std::make_shared<Session>(
                std::move(socket), self->request_limit_, self->providers_,
                [weak = self->weak_from_this()](Session* closed_session) {
                  if (const auto owner = weak.lock()) {
                    owner->remove_session(closed_session);
                  }
                });
            {
              std::lock_guard lock(self->sessions_mutex_);
              self->sessions_.push_back(session);
            }
            session->start();
          }
          if (self->running()) self->do_accept();
        });
  }

  asio::io_context& io_;
  HealthHttpConfig config_;
  HealthHttpProviders providers_;
  tcp::acceptor acceptor_;
  std::size_t request_limit_{kDefaultRequestLimit};
  std::vector<std::shared_ptr<Session>> sessions_{};
  mutable std::mutex sessions_mutex_;
  std::atomic<std::uint16_t> bound_port_{0U};
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
};

HealthHttpServer::HealthHttpServer(boost::asio::io_context& io,
                                   HealthHttpConfig config,
                                   HealthHttpProviders providers)
    : io_(io),
      config_(std::move(config)),
      providers_(std::move(providers)),
      impl_(std::make_shared<Impl>(io_, config_, providers_)) {}

HealthHttpServer::HealthHttpServer(boost::asio::io_context& io,
                                   HealthHttpConfig config,
                                   HealthJsonProvider live_json,
                                   HealthJsonProvider ready_json,
                                   HealthJsonProvider metrics_json,
                                   HealthHttpStatusProvider lifecycle_status)
    : HealthHttpServer(
          io, std::move(config),
          HealthHttpProviders{std::move(live_json), std::move(ready_json),
                              std::move(metrics_json),
                              std::move(lifecycle_status), {}, {}}) {}

HealthHttpServer::HealthHttpServer(boost::asio::io_context& io,
                                   HealthJsonProvider live_json,
                                   HealthJsonProvider ready_json,
                                   HealthJsonProvider metrics_json,
                                   HealthHttpConfig config,
                                   HealthHttpStatusProvider lifecycle_status)
    : HealthHttpServer(io, std::move(config), std::move(live_json),
                       std::move(ready_json), std::move(metrics_json),
                       std::move(lifecycle_status)) {}

HealthHttpServer::~HealthHttpServer() {
  if (impl_) impl_->stop();
}

bool HealthHttpServer::start() noexcept {
  return impl_ && impl_->start();
}

void HealthHttpServer::stop() noexcept {
  if (impl_) impl_->stop();
}

bool HealthHttpServer::running() const noexcept {
  return impl_ && impl_->running();
}

std::uint16_t HealthHttpServer::bound_port() const noexcept {
  return impl_ ? impl_->bound_port() : 0U;
}

}  // namespace central
