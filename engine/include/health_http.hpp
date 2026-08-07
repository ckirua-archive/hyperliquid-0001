#pragma once

#include <boost/asio/io_context.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace central {

using HealthJsonProvider = std::function<std::string()>;

// A lifecycle status may be selected by route.  The templated constructor also
// accepts a no-argument callback for integrations whose status is shared by
// all lifecycle endpoints.
class HealthHttpStatusProvider final {
 public:
  HealthHttpStatusProvider() = default;
  HealthHttpStatusProvider(std::nullptr_t) noexcept {}
  HealthHttpStatusProvider(std::function<int(std::string_view)> provider)
      : provider_(std::move(provider)) {}
  HealthHttpStatusProvider(std::function<int()> provider) {
    if (provider) {
      provider_ = [provider = std::move(provider)](std::string_view) {
        return provider();
      };
    }
  }

  template <typename F>
    requires(!std::is_same_v<std::remove_cvref_t<F>, HealthHttpStatusProvider> &&
             !std::is_same_v<std::remove_cvref_t<F>, std::nullptr_t> &&
             (std::is_invocable_r_v<int, F&, std::string_view> ||
              std::is_invocable_r_v<int, F&>))
  HealthHttpStatusProvider(F&& provider) {
    if constexpr (std::is_invocable_r_v<int, F&, std::string_view>) {
      provider_ = std::forward<F>(provider);
    } else {
      provider_ = [provider = std::forward<F>(provider)](std::string_view) {
        return provider();
      };
    }
  }

  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(provider_);
  }

  [[nodiscard]] int operator()(std::string_view route) const {
    return provider_ ? provider_(route) : 0;
  }

 private:
  std::function<int(std::string_view)> provider_{};
};

using HealthLifecycleStatusProvider = HealthHttpStatusProvider;

struct HealthHttpConfig {
  std::string host{"127.0.0.1"};
  std::uint16_t port{0};
  std::size_t max_request_bytes{8192};
  // Compatibility alias.  A non-zero value takes precedence over
  // max_request_bytes; zero means use max_request_bytes.
  std::size_t max_request_size{0};
};

struct HealthHttpProviders {
  HealthJsonProvider live_json{};
  HealthJsonProvider ready_json{};
  HealthJsonProvider metrics_json{};
  HealthHttpStatusProvider lifecycle_status{};
  // Optional per-endpoint overrides.  lifecycle_status is used when an
  // override is absent.
  HealthHttpStatusProvider live_status{};
  HealthHttpStatusProvider ready_status{};
};

using HealthHttpCallbacks = HealthHttpProviders;
using HealthHttpServerConfig = HealthHttpConfig;

class HealthHttpServer final {
 public:
  using Config = HealthHttpConfig;
  using Providers = HealthHttpProviders;
  using Callbacks = HealthHttpProviders;

  HealthHttpServer(boost::asio::io_context& io, HealthHttpConfig config = {},
                   HealthHttpProviders providers = {});
  HealthHttpServer(boost::asio::io_context& io, HealthHttpConfig config,
                   HealthJsonProvider live_json, HealthJsonProvider ready_json,
                   HealthJsonProvider metrics_json,
                   HealthHttpStatusProvider lifecycle_status = {});
  HealthHttpServer(boost::asio::io_context& io, HealthJsonProvider live_json,
                   HealthJsonProvider ready_json, HealthJsonProvider metrics_json,
                   HealthHttpConfig config = {},
                   HealthHttpStatusProvider lifecycle_status = {});

  ~HealthHttpServer();

  HealthHttpServer(const HealthHttpServer&) = delete;
  HealthHttpServer& operator=(const HealthHttpServer&) = delete;
  HealthHttpServer(HealthHttpServer&&) = delete;
  HealthHttpServer& operator=(HealthHttpServer&&) = delete;

  // Binding is synchronous so bound_port() is available immediately.  All
  // connection operations after a successful start are asynchronous on io.
  [[nodiscard]] bool start() noexcept;
  void stop() noexcept;

  [[nodiscard]] bool running() const noexcept;
  [[nodiscard]] std::uint16_t bound_port() const noexcept;
  [[nodiscard]] std::uint16_t port() const noexcept { return bound_port(); }

  [[nodiscard]] const HealthHttpConfig& config() const noexcept { return config_; }

 private:
  struct Impl;
  boost::asio::io_context& io_;
  HealthHttpConfig config_;
  HealthHttpProviders providers_;
  std::shared_ptr<Impl> impl_;
};

}  // namespace central
