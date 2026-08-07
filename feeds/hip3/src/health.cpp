#include "hip3_feed/health.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hip3_feed {
namespace {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

std::string http_response(int status, std::string_view reason,
                          std::string_view body) {
  std::string out;
  out.reserve(body.size() + 128);
  out += "HTTP/1.1 ";
  out += std::to_string(status);
  out += ' ';
  out += reason;
  out += "\r\nContent-Type: application/json\r\nConnection: close\r\n";
  out += "Content-Length: ";
  out += std::to_string(body.size());
  out += "\r\n\r\n";
  out += body;
  return out;
}

}  // namespace

struct HealthServer::Impl : std::enable_shared_from_this<Impl> {
  Impl(asio::io_context& io, std::string host, std::uint16_t port,
       std::shared_ptr<std::atomic<bool>> ready)
      : io_(io),
        host_(std::move(host)),
        port_(port),
        ready_(std::move(ready)),
        acceptor_(io) {}

  void start() {
    const auto address = asio::ip::make_address(host_);
    tcp::endpoint endpoint(address, port_);
    acceptor_.open(endpoint.protocol());
    acceptor_.set_option(asio::socket_base::reuse_address(true));
    acceptor_.bind(endpoint);
    acceptor_.listen();
    std::cerr << "health listening on " << host_ << ':' << port_ << '\n';
    accept_next();
  }

  void stop() {
    boost::system::error_code ec;
    acceptor_.close(ec);
  }

  void accept_next() {
    auto self = shared_from_this();
    acceptor_.async_accept(
        [self](const boost::system::error_code& error, tcp::socket socket) {
          if (error) return;
          self->handle_client(std::move(socket));
          self->accept_next();
        });
  }

  void handle_client(tcp::socket socket) {
    auto buffer = std::make_shared<std::array<char, 2048>>();
    auto sock = std::make_shared<tcp::socket>(std::move(socket));
    auto self = shared_from_this();
    sock->async_read_some(
        asio::buffer(*buffer),
        [self, sock, buffer](const boost::system::error_code& error,
                             std::size_t n) {
          if (error || n == 0) return;
          const std::string_view request(buffer->data(), n);
          const auto line_end = request.find("\r\n");
          const auto request_line =
              line_end == std::string_view::npos ? request : request.substr(0, line_end);

          std::string body;
          int status = 200;
          std::string_view reason = "OK";
          if (request_line.find("GET /live") != std::string_view::npos) {
            body = R"({"live":true})";
          } else if (request_line.find("GET /ready") != std::string_view::npos) {
            const bool ready = self->ready_->load(std::memory_order_seq_cst);
            body = ready ? R"({"ready":true})" : R"({"ready":false})";
            if (!ready) {
              status = 503;
              reason = "Service Unavailable";
            }
          } else {
            status = 404;
            reason = "Not Found";
            body = R"({"error":"not_found"})";
          }

          auto response =
              std::make_shared<std::string>(http_response(status, reason, body));
          asio::async_write(
              *sock, asio::buffer(*response),
              [sock, response](const boost::system::error_code&, std::size_t) {
                boost::system::error_code ignore;
                sock->shutdown(tcp::socket::shutdown_both, ignore);
                sock->close(ignore);
              });
        });
  }

  asio::io_context& io_;
  std::string host_;
  std::uint16_t port_;
  std::shared_ptr<std::atomic<bool>> ready_;
  tcp::acceptor acceptor_;
};

HealthServer::HealthServer(asio::io_context& io, std::string host,
                           std::uint16_t port,
                           std::shared_ptr<std::atomic<bool>> ready)
    : impl_(std::make_shared<Impl>(io, std::move(host), port, std::move(ready))) {}

void HealthServer::start() { impl_->start(); }
void HealthServer::stop() { impl_->stop(); }

}  // namespace hip3_feed
