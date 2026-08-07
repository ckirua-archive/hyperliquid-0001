#pragma once

#include "client_auth.hpp"
#include "engine.hpp"

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hyperliquid::runtime {

enum class RuntimeListenerError : std::uint8_t {
  invalid_configuration,
  authentication_unavailable,
  unsafe_socket_path,
  bind_failed,
  permission_failed,
  listen_failed,
};

enum class PrivateRequestValidation : std::uint8_t {
  valid,
  malformed,
  unsupported,
  invalid_identity,
};
using PrivateRequestValidator = std::function<PrivateRequestValidation(
    const central::AuthenticatedConnection&, std::string_view)>;

struct RuntimeListenerConfig final {
  // Absolute filesystem path without the "unix:" configuration prefix.
  std::string socket_path;
  central::ClientAuthConfig authentication;
  central::CredentialRegistryLoader credential_registry;
  central::EngineConfig engine;
  std::vector<std::string> allowed_origins;
  PrivateRequestValidator private_request_validator;

  std::size_t max_request_bytes{64U * 1024U};
  std::size_t max_outbound_bytes{4U * 1024U * 1024U};
  std::size_t max_outbound_messages{256U};
  std::size_t listen_backlog{128U};
  std::size_t max_concurrent_sessions{1024U};
  std::chrono::milliseconds handshake_timeout{std::chrono::seconds{5}};
  std::chrono::milliseconds idle_timeout{std::chrono::minutes{1}};
  std::chrono::milliseconds maximum_session{std::chrono::hours{24}};
};

class RuntimePrivateListener final {
 public:
  RuntimePrivateListener(const RuntimePrivateListener&) = delete;
  RuntimePrivateListener& operator=(const RuntimePrivateListener&) = delete;
  RuntimePrivateListener(RuntimePrivateListener&&) = delete;
  RuntimePrivateListener& operator=(RuntimePrivateListener&&) = delete;
  ~RuntimePrivateListener();

  [[nodiscard]] std::expected<void, RuntimeListenerError> start() noexcept;
  void stop() noexcept;
  [[nodiscard]] bool running() const noexcept;
  [[nodiscard]] const std::string& socket_path() const noexcept;

 private:
  struct Impl;
  explicit RuntimePrivateListener(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;

  friend std::expected<std::unique_ptr<RuntimePrivateListener>,
                       RuntimeListenerError>
  make_runtime_private_listener(boost::asio::io_context&,
                                RuntimeListenerConfig);
};

// Constructs the bounded authenticated listener but does not bind until start().
// Every accepted request is authenticated before Engine::attach and application
// JSON parsing. The factory has no TCP or unauthenticated fallback.
[[nodiscard]] std::expected<std::unique_ptr<RuntimePrivateListener>,
                            RuntimeListenerError>
make_runtime_private_listener(boost::asio::io_context& io,
                              RuntimeListenerConfig config);

}  // namespace hyperliquid::runtime
