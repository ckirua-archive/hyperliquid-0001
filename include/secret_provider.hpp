#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace hyperliquid::runtime {

using SecretTime = std::chrono::system_clock::time_point;

enum class SecretErrorCode {
  invalid_reference,
  provider_unavailable,
  access_denied,
  not_found,
  invalid_material,
  expired,
  signer_mismatch,
  draining,
  secure_memory_unavailable,
  allocation_failure,
};

// Secret failures deliberately carry no provider diagnostics or user-controlled
// text. message() is a stable, redacted category suitable for public errors.
struct SecretError {
  SecretErrorCode code{SecretErrorCode::provider_unavailable};

  [[nodiscard]] std::string_view message() const noexcept;
  friend bool operator==(const SecretError&, const SecretError&) = default;
};

std::ostream& operator<<(std::ostream& stream, const SecretError& error);

class SecretRef {
 public:
  static constexpr std::size_t max_provider_size = 64;
  static constexpr std::size_t max_path_size = 256;
  static constexpr std::size_t max_version_size = 128;
  static constexpr std::size_t max_uri_size = 465;

  // Parses only pinned references of the form
  // secret://provider/non-empty/path@non-empty-version. Percent escapes,
  // query/fragment data, empty/dot path segments, and non-ASCII bytes are
  // rejected rather than normalized.
  [[nodiscard]] static std::expected<SecretRef, SecretError> parse(
      std::string_view uri);

  [[nodiscard]] std::string_view provider() const noexcept { return provider_; }
  [[nodiscard]] std::string_view path() const noexcept { return path_; }
  [[nodiscard]] std::string_view version() const noexcept { return version_; }

  friend bool operator==(const SecretRef&, const SecretRef&) = default;

 private:
  SecretRef(std::string provider, std::string path, std::string version);

  std::string provider_;
  std::string path_;
  std::string version_;
};

// Reference paths and versions are intentionally never rendered by streams.
std::ostream& operator<<(std::ostream& stream, const SecretRef& reference);

class LockedBytes {
 public:
  static constexpr std::size_t max_size = 64 * 1024;

  LockedBytes() noexcept = default;
  ~LockedBytes();

  LockedBytes(const LockedBytes&) = delete;
  LockedBytes& operator=(const LockedBytes&) = delete;
  LockedBytes(LockedBytes&& other) noexcept;
  LockedBytes& operator=(LockedBytes&& other) noexcept;

  // Copies into page-backed, locked, non-dumpable storage and wipes source on
  // every return path. Empty and oversized inputs fail without allocating.
  [[nodiscard]] static std::expected<LockedBytes, SecretError> take(
      std::span<std::byte> source) noexcept;

  [[nodiscard]] std::span<const std::byte> bytes() const noexcept;
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  // Explicit early destruction has the same zeroize-before-unlock behavior as
  // the destructor and move assignment.
  void clear() noexcept;

 private:
  LockedBytes(std::byte* mapping, std::size_t size,
              std::size_t mapping_size) noexcept;

  std::byte* mapping_{nullptr};
  std::size_t size_{0};
  std::size_t mapping_size_{0};
};

std::ostream& operator<<(std::ostream& stream, const LockedBytes& bytes);

class SecretMetadata {
 public:
  static constexpr std::size_t max_version_size = 128;

  [[nodiscard]] static std::expected<SecretMetadata, SecretError> create(
      std::string version_id, SecretTime expires_at);

  [[nodiscard]] std::string_view version_id() const noexcept {
    return version_id_;
  }
  [[nodiscard]] SecretTime expires_at() const noexcept { return expires_at_; }

 private:
  SecretMetadata(std::string version_id, SecretTime expires_at);

  std::string version_id_;
  SecretTime expires_at_{};
};

std::ostream& operator<<(std::ostream& stream, const SecretMetadata& metadata);

class SecretMaterial {
 public:
  SecretMaterial(const SecretMaterial&) = delete;
  SecretMaterial& operator=(const SecretMaterial&) = delete;
  SecretMaterial(SecretMaterial&&) noexcept = default;
  SecretMaterial& operator=(SecretMaterial&&) noexcept = default;
  ~SecretMaterial() = default;

  [[nodiscard]] static std::expected<SecretMaterial, SecretError> create(
      LockedBytes bytes, std::string version_id, SecretTime expires_at);

  [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
    return bytes_.bytes();
  }
  [[nodiscard]] std::string_view version_id() const noexcept {
    return version_id_;
  }
  [[nodiscard]] SecretTime expires_at() const noexcept { return expires_at_; }

 private:
  SecretMaterial(LockedBytes bytes, std::string version_id,
                 SecretTime expires_at);

  LockedBytes bytes_;
  std::string version_id_;
  SecretTime expires_at_{};
};

std::ostream& operator<<(std::ostream& stream, const SecretMaterial& material);

enum class SecretAccessMethod {
  workload_identity,
  systemd_credential,
};

// Implementations own provider transport and workload authentication. The
// boundary has no environment-value or local-file fallback and returns only a
// complete, versioned generation.
class SecretProvider {
 public:
  virtual ~SecretProvider() = default;

  [[nodiscard]] virtual SecretAccessMethod access_method() const noexcept = 0;
  [[nodiscard]] virtual std::expected<SecretMaterial, SecretError> fetch(
      const SecretRef& reference) = 0;
  [[nodiscard]] virtual std::expected<SecretMetadata, SecretError> metadata(
      const SecretRef& reference) = 0;
};
struct WorkloadSecretProviderConfig final {
  // A local workload-identity agent authenticates this process from its Unix
  // peer credentials and exchanges only version-pinned secret-manager data.
  // Arbitrary files, inline values, and bearer bootstrap tokens are forbidden.
  std::string unix_endpoint;
  std::string audience;
  std::chrono::milliseconds request_timeout{std::chrono::seconds{5}};
  std::size_t max_response_bytes{96U * 1024U};
};

[[nodiscard]] std::expected<std::shared_ptr<SecretProvider>, SecretError>
make_workload_identity_secret_provider(WorkloadSecretProviderConfig config);


class SignerAddress {
 public:
  static constexpr std::size_t byte_size = 20;

  [[nodiscard]] static std::expected<SignerAddress, SecretError> parse(
      std::string_view address);
  [[nodiscard]] bool constant_time_equals(
      const SignerAddress& other) const noexcept;

 private:
  explicit SignerAddress(std::span<const std::byte, byte_size> bytes) noexcept;

  std::byte bytes_[byte_size]{};
};

using SignerAddressDeriver = std::function<
    std::expected<SignerAddress, SecretError>(std::span<const std::byte>)>;

struct SignerValidation {
  SignerAddress expected_address;
  SignerAddressDeriver derive_address;
};

enum class SecretRefreshState {
  uninitialized,
  ready,
  refresh_due,
  refresh_failed_last_known_good,
  draining,
  expired,
};

enum class SecretRefreshDisposition {
  published,
  retained_last_known_good,
};

struct SecretRefreshResult {
  SecretRefreshDisposition disposition{SecretRefreshDisposition::published};
  std::uint64_t generation{0};
};

struct SecretRefreshSnapshot {
  SecretRefreshState state{SecretRefreshState::uninitialized};
  std::uint64_t generation{0};
  SecretTime refresh_at{};
  SecretTime drain_at{};
  SecretTime expires_at{};
  std::uint64_t consecutive_failures{0};
};

class SecretLease {
 public:
  SecretLease() noexcept = default;
  ~SecretLease();
  SecretLease(const SecretLease&) = delete;
  SecretLease& operator=(const SecretLease&) = delete;
  SecretLease(SecretLease&&) noexcept;
  SecretLease& operator=(SecretLease&&) noexcept;

  // Access is rechecked so a lease obtained before a fatal refresh failure or
  // drain cannot continue using revoked material.
  [[nodiscard]] std::expected<std::span<const std::byte>, SecretError> bytes(
      SecretTime now) const noexcept;
  [[nodiscard]] std::uint64_t generation() const noexcept;
  [[nodiscard]] std::string_view version_id() const noexcept;
  [[nodiscard]] SecretTime expires_at() const noexcept;
  [[nodiscard]] explicit operator bool() const noexcept;

 private:
  struct State;
  explicit SecretLease(std::shared_ptr<const State> state) noexcept;

  std::shared_ptr<const State> state_;

  friend class RefreshingSecret;
};

std::ostream& operator<<(std::ostream& stream, const SecretLease& lease);

class RefreshingSecret {
 public:
  // Provider material is accepted only when its expiry is after the refresh
  // time and its bounded validity window is no longer than 366 days. The
  // bound keeps all derived refresh and drain times representable.
  static constexpr std::chrono::hours max_secret_lifetime{24 * 366};
  ~RefreshingSecret();
  RefreshingSecret(const RefreshingSecret&) = delete;
  RefreshingSecret& operator=(const RefreshingSecret&) = delete;
  RefreshingSecret(RefreshingSecret&&) noexcept;
  RefreshingSecret& operator=(RefreshingSecret&&) noexcept;

  [[nodiscard]] static std::expected<RefreshingSecret, SecretError> create(
      SecretRef reference, std::shared_ptr<SecretProvider> provider,
      std::chrono::seconds safety_boundary,
      std::optional<SignerValidation> signer_validation = std::nullopt);

  // Fetches and validates off to the side, then publishes the complete
  // generation with one atomic pointer store. Transient provider/local secure
  // memory failures retain an unexpired last-known-good generation only until
  // its drain boundary. Missing, denied, expired, malformed, or signer-mismatch
  // material revokes the current generation immediately.
  [[nodiscard]] std::expected<SecretRefreshResult, SecretError> refresh(
      SecretTime now);
  [[nodiscard]] std::expected<SecretLease, SecretError> acquire(
      SecretTime now) const noexcept;
  [[nodiscard]] SecretRefreshSnapshot snapshot(SecretTime now) const noexcept;

  // Idempotently revokes material, blocks future refresh/acquire operations,
  // and enters the terminal draining state.
  void begin_drain() noexcept;

 private:
  struct Impl;
  explicit RefreshingSecret(std::unique_ptr<Impl> implementation) noexcept;

  std::unique_ptr<Impl> implementation_;
};

std::ostream& operator<<(std::ostream& stream,
                         const RefreshingSecret& secret);

}  // namespace hyperliquid::runtime
