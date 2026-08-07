#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace hip3_feed {

class HealthServer final {
 public:
  HealthServer(boost::asio::io_context& io, std::string host, std::uint16_t port,
               std::shared_ptr<std::atomic<bool>> ready);

  void start();
  void stop();

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace hip3_feed
