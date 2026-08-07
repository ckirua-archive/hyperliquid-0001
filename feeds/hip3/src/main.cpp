#include "hip3_feed/config.hpp"
#include "hip3_feed/health.hpp"
#include "hip3_feed/normalize.hpp"
#include "hip3_feed/serve.hpp"
#include "hip3_feed/upstream.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <thread>

int main(int argc, char** argv) {
  try {
    const auto config = hip3_feed::parse_config(argc, argv);
    auto ready = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> stop{false};

    boost::asio::io_context io;
    hip3_feed::HealthServer health(io, config.health_host, config.health_port,
                                   ready);
    hip3_feed::ServeHub hub(io, config.serve_host, config.serve_port);
    health.start();
    hub.start();

    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const boost::system::error_code&, int) {
      stop.store(true, std::memory_order_relaxed);
      hub.stop();
      health.stop();
      io.stop();
    });

    std::thread io_thread([&] { io.run(); });

    if (config.offline) {
      std::cerr << "offline mode: marking ready without upstream\n";
      ready->store(true, std::memory_order_seq_cst);
      while (!stop.load(std::memory_order_relaxed)) {
        hub.publish(hip3_feed::normalized_event(
            "feed.status", nlohmann::json{{"state", "offline"}}));
        std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    } else {
      std::cerr << "starting public HIP-3 ingest info=" << config.info_url
                << " ws=" << config.ws_url << '\n';
      hip3_feed::UpstreamConfig upstream_config{
          .info_url = config.info_url,
          .ws_url = config.ws_url,
          .dex = config.dex,
      };
      const bool ok =
          hip3_feed::run_upstream(upstream_config, hub, ready, stop);
      if (!ok && !stop.load(std::memory_order_relaxed)) {
        std::cerr << "upstream ended; keeping process alive for health\n";
        ready->store(false, std::memory_order_seq_cst);
        while (!stop.load(std::memory_order_relaxed)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
      }
    }

    stop.store(true, std::memory_order_relaxed);
    hub.stop();
    health.stop();
    io.stop();
    if (io_thread.joinable()) io_thread.join();
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "hip3-feed fatal: " << ex.what() << '\n';
    return 1;
  }
}
