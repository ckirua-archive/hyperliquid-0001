#include "hip3_feed/serve.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include <deque>
#include <iostream>
#include <list>
#include <memory>
#include <utility>

namespace hip3_feed {
namespace {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;
}  // namespace

struct ServeHub::Impl : std::enable_shared_from_this<Impl> {
  struct Client : std::enable_shared_from_this<Client> {
    explicit Client(tcp::socket socket) : socket_(std::move(socket)) {}

    tcp::socket socket_;
    std::deque<std::shared_ptr<const std::string>> queue_;
    bool writing_{false};
    bool closed_{false};
  };

  Impl(asio::io_context& io, std::string host, std::uint16_t port)
      : io_(io),
        host_(std::move(host)),
        port_(port),
        strand_(asio::make_strand(io)),
        acceptor_(io) {}

  void start() {
    const auto address = asio::ip::make_address(host_);
    tcp::endpoint endpoint(address, port_);
    acceptor_.open(endpoint.protocol());
    acceptor_.set_option(asio::socket_base::reuse_address(true));
    acceptor_.bind(endpoint);
    acceptor_.listen();
    std::cerr << "JSON-lines serve listening on " << host_ << ':' << port_
              << '\n';
    accept_next();
  }

  void stop() {
    boost::system::error_code ec;
    acceptor_.close(ec);
    asio::dispatch(strand_, [self = shared_from_this()] {
      for (auto& client : self->clients_) {
        self->close_client(client);
      }
      self->clients_.clear();
    });
  }

  void publish(std::string line) {
    if (line.empty() || line.back() != '\n') line.push_back('\n');
    auto payload = std::make_shared<const std::string>(std::move(line));
    asio::dispatch(strand_, [self = shared_from_this(), payload] {
      for (auto it = self->clients_.begin(); it != self->clients_.end();) {
        auto client = *it;
        if (client->closed_) {
          it = self->clients_.erase(it);
          continue;
        }
        client->queue_.push_back(payload);
        self->pump_write(client);
        ++it;
      }
    });
  }

  void accept_next() {
    auto self = shared_from_this();
    acceptor_.async_accept(
        [self](const boost::system::error_code& error, tcp::socket socket) {
          if (error) return;
          auto client = std::make_shared<Client>(std::move(socket));
          asio::dispatch(self->strand_, [self, client] {
            self->clients_.push_back(client);
            std::cerr << "client connected (" << self->clients_.size()
                      << " total)\n";
          });
          self->accept_next();
        });
  }

  void pump_write(const std::shared_ptr<Client>& client) {
    if (client->writing_ || client->closed_ || client->queue_.empty()) return;
    client->writing_ = true;
    auto payload = client->queue_.front();
    auto self = shared_from_this();
    asio::async_write(
        client->socket_, asio::buffer(*payload),
        asio::bind_executor(
            strand_,
            [self, client, payload](const boost::system::error_code& error,
                                    std::size_t) {
              client->writing_ = false;
              if (!client->queue_.empty() && client->queue_.front() == payload) {
                client->queue_.pop_front();
              }
              if (error) {
                self->close_client(client);
                return;
              }
              self->pump_write(client);
            }));
  }

  void close_client(const std::shared_ptr<Client>& client) {
    if (client->closed_) return;
    client->closed_ = true;
    boost::system::error_code ec;
    client->socket_.shutdown(tcp::socket::shutdown_both, ec);
    client->socket_.close(ec);
    client->queue_.clear();
  }

  asio::io_context& io_;
  std::string host_;
  std::uint16_t port_;
  asio::strand<asio::io_context::executor_type> strand_;
  tcp::acceptor acceptor_;
  std::list<std::shared_ptr<Client>> clients_;
};

ServeHub::ServeHub(asio::io_context& io, std::string host, std::uint16_t port)
    : impl_(std::make_shared<Impl>(io, std::move(host), port)) {}

ServeHub::~ServeHub() { stop(); }

void ServeHub::start() { impl_->start(); }
void ServeHub::stop() { impl_->stop(); }
void ServeHub::publish(std::string line) { impl_->publish(std::move(line)); }

}  // namespace hip3_feed
