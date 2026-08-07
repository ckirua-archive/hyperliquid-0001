#pragma once

#include "authenticated_connection.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace central {

enum class AuthMode { proxy_mtls, transition, bearer };

enum class PeerTransport { unix_socket, non_unix };

struct PeerCredentials {
  PeerTransport transport{PeerTransport::non_unix};
  std::uint32_t pid{0};
  std::uint32_t uid{0};
  std::uint32_t gid{0};

  [[nodiscard]] static constexpr PeerCredentials unix_peer(
      std::uint32_t uid_value, std::uint32_t pid_value = 0,
      std::uint32_t gid_value = 0) noexcept {
    return PeerCredentials{PeerTransport::unix_socket, pid_value, uid_value,
                           gid_value};
  }

  [[nodiscard]] static constexpr PeerCredentials non_unix() noexcept {
    return {};
  }
};

struct UpgradeRequest {
  static constexpr std::size_t max_header_bytes = 8 * 1024;
  static constexpr std::size_t max_header_fields = 32;
  static constexpr std::size_t max_target_size = 2048;
  static constexpr std::size_t max_host_size = 255;
  static constexpr std::size_t max_origin_size = 2048;
  static constexpr std::size_t max_authorization_size = 1024;

  std::string_view target;
  std::string_view host;
  std::optional<std::string_view> origin;
  std::optional<std::string_view> authorization;
  std::optional<std::string_view> forwarded_principal;
  PeerCredentials peer;

  // Consumers set these from the bounded HTTP parser. Zero means that the
  // parser supplied only the normalized optional field above.
  std::size_t header_bytes{0};
  std::size_t header_fields{0};
  std::size_t authorization_headers{0};
  std::size_t forwarded_principal_headers{0};

  [[nodiscard]] bool within_bounds() const noexcept;
};

struct AuthFailure {
  enum class Code {
    unauthorized,
    forbidden,
    expired,
    revoked,
    invalid_principal,
    untrusted_forwarder,
    unavailable,
  };

  Code code;
  unsigned http_status;

  friend bool operator==(const AuthFailure&, const AuthFailure&) = default;
};

[[nodiscard]] std::string_view auth_failure_body(
    const AuthFailure& failure) noexcept;

using CredentialDigest = std::array<std::uint8_t, 32>;

[[nodiscard]] CredentialDigest sha256_token(std::string_view token) noexcept;

enum class CredentialStatus { active, disabled, revoked };

struct BearerCredential {
  std::string credential_id;
  PrincipalId principal_id;
  CredentialDigest token_digest;
  std::chrono::system_clock::time_point not_before;
  std::chrono::system_clock::time_point expires_at;
  CredentialStatus status{CredentialStatus::active};
  bool can_operate{false};
};

struct LegacyCredential {
  std::string credential_id;
  PrincipalId principal_id;
  CredentialDigest token_digest;
  std::chrono::system_clock::time_point not_before;
  std::chrono::system_clock::time_point expires_at;
  CredentialStatus status{CredentialStatus::active};
};

enum class ReloadFailureCode {
  source_unavailable,
  invalid_permissions,
  malformed_registry,
  registry_too_large,
  duplicate_credential_id,
  duplicate_token_digest,
  invalid_credential_id,
  invalid_time_range,
  no_current_credential,
  invalid_configuration,
};

struct ReloadFailure {
  ReloadFailureCode code;
  friend bool operator==(const ReloadFailure&, const ReloadFailure&) = default;
};

using CredentialRegistryLoad =
    std::expected<std::vector<BearerCredential>, ReloadFailure>;
using CredentialRegistryLoader = std::function<CredentialRegistryLoad()>;
using ReloadResult = std::expected<std::uint64_t, ReloadFailure>;
using AuthTimeSource =
    std::function<std::chrono::system_clock::time_point()>;

// The registry file is opened without following a final symlink. It must be a
// regular file owned by root or the effective user, must not be group- or
// world-writable, and is read through the same descriptor that was validated.
// Its bounded format contains exactly seven whitespace-separated fields per
// line: credential_id, principal_id, SHA-256 hex digest, not_before Unix
// seconds, expires_at Unix seconds, active|disabled|revoked, and true|false
// for the explicit risk-operator capability.
[[nodiscard]] CredentialRegistryLoad load_credential_registry_file(
    const std::filesystem::path& path) noexcept;

struct ClientAuthConfig {
  AuthMode mode{AuthMode::proxy_mtls};
  std::optional<std::uint32_t> trusted_proxy_uid;
  // Proxy-authenticated principals are non-operators unless explicitly listed.
  std::vector<PrincipalId> proxy_operator_principals;
  std::optional<LegacyCredential> legacy_credential;
  std::chrono::seconds max_session_lifetime{std::chrono::hours{24}};
};

class ClientAuthenticator {
 public:
  [[nodiscard]] static std::expected<std::unique_ptr<ClientAuthenticator>,
                                     ReloadFailure>
  create(ClientAuthConfig config, CredentialRegistryLoader loader,
         AuthTimeSource time_source = {});

  ~ClientAuthenticator();
  ClientAuthenticator(const ClientAuthenticator&) = delete;
  ClientAuthenticator& operator=(const ClientAuthenticator&) = delete;
  ClientAuthenticator(ClientAuthenticator&&) = delete;
  ClientAuthenticator& operator=(ClientAuthenticator&&) = delete;

  [[nodiscard]] std::expected<AuthenticatedConnection, AuthFailure>
  authenticate(ClientId connection_id,
               const UpgradeRequest& request) const noexcept;

  // A failed reload never modifies the currently published generation.
  [[nodiscard]] ReloadResult reload() noexcept;

  [[nodiscard]] std::uint64_t generation() const noexcept;

 private:
  struct Generation;

  ClientAuthenticator(ClientAuthConfig config, CredentialRegistryLoader loader,
                      AuthTimeSource time_source,
                      std::shared_ptr<const Generation> initial_generation);

  ClientAuthConfig config_;
  CredentialRegistryLoader loader_;
  AuthTimeSource time_source_;
  std::atomic<std::shared_ptr<const Generation>> generation_;
  mutable std::mutex reload_mutex_;
};

}  // namespace central
