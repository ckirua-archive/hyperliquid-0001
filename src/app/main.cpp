#include "runtime.hpp"
#include "runtime_wiring.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <functional>
#include <memory>
#include <utility>

int main() {
  namespace asio = boost::asio;
  namespace wiring = hyperliquid::runtime_wiring;

  const auto config = hyperliquid::runtime::load_config();
  if (!config.has_value()) {
    std::cerr << "runtime configuration unavailable\n";
    return EXIT_FAILURE;
  }

  asio::io_context io;
  auto dependencies =
      wiring::build_canonical_runtime_dependencies(io, *config);
  if (!dependencies.has_value()) {
    std::cerr << "canonical runtime dependencies unavailable\n";
    return EXIT_FAILURE;
  }

  auto built = wiring::build_production_runtime(
      *config, std::move(*dependencies));
  if (!built.has_value()) {
    std::cerr << "canonical runtime construction failed\n";
    return EXIT_FAILURE;
  }
  std::unique_ptr<wiring::ProductionRuntime> application =
      std::move(*built);

  const auto started = application->start();
  if (!started.has_value()) {
    application->begin_shutdown();
    (void)application->finish_shutdown();
    std::cerr << "canonical runtime startup failed\n";
    return EXIT_FAILURE;
  }

  int exit_status = EXIT_SUCCESS;
  auto drain_timer = std::make_shared<asio::steady_timer>(io);
  auto continue_shutdown = std::make_shared<std::function<void()>>();
  std::chrono::steady_clock::time_point shutdown_deadline{};
  std::weak_ptr<std::function<void()>> weak_continuation = continue_shutdown;
  *continue_shutdown =
      [&application, &exit_status, &io, drain_timer, &shutdown_deadline,
       weak_continuation] {
        if (application->finish_shutdown()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now >= shutdown_deadline) {
          exit_status = EXIT_FAILURE;
          io.stop();
          return;
        }
        drain_timer->expires_at(
            std::min(shutdown_deadline, now + std::chrono::milliseconds{10}));
        drain_timer->async_wait(
            [weak_continuation](const boost::system::error_code& error) {
              if (error) return;
              if (const auto continuation = weak_continuation.lock())
                (*continuation)();
            });
      };

  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait(
      [&application, &config, &exit_status, &shutdown_deadline,
       continue_shutdown](const boost::system::error_code& error, int) {
        if (error == asio::error::operation_aborted) return;
        if (error) exit_status = EXIT_FAILURE;
        application->begin_shutdown();
        shutdown_deadline =
            std::chrono::steady_clock::now() + config->drain_grace;
        (*continue_shutdown)();
      });

  io.run();
  if (!application->shutdown_snapshot().clean()) {
    application->begin_shutdown();
    if (!application->finish_shutdown()) exit_status = EXIT_FAILURE;
  }
  return exit_status;
}
