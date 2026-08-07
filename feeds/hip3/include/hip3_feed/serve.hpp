#pragma once

#include <boost/asio/io_context.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace hip3_feed {

/// Local JSON-lines TCP fanout. Each publish appends a newline.
class ServeHub final {
 public:
  ServeHub(boost::asio::io_context& io, std::string host, std::uint16_t port);
  ~ServeHub();

  ServeHub(const ServeHub&) = delete;
  ServeHub& operator=(const ServeHub&) = delete;

  void start();
  void stop();
  void publish(std::string line);

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace hip3_feed
