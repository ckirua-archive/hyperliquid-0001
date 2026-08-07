#include "secret_provider.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <ostream>
#include <utility>
#include <type_traits>
#include <vector>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace hyperliquid::runtime {
namespace {

[[nodiscard]] SecretError error(SecretErrorCode code) noexcept {
  return SecretError{code};
}

void secure_zero(std::span<std::byte> bytes) noexcept {
  volatile std::byte* cursor = bytes.data();
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    cursor[index] = std::byte{0};
  }
  std::atomic_signal_fence(std::memory_order_seq_cst);
}

class SourceWiper {
 public:
  explicit SourceWiper(std::span<std::byte> source) noexcept : source_(source) {}
  ~SourceWiper() { secure_zero(source_); }

 private:
  std::span<std::byte> source_;
};

[[nodiscard]] bool is_identifier_character(unsigned char character) noexcept {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '.' ||
         character == '_' || character == ':' || character == '@' ||
         character == '/' || character == '-';
}

[[nodiscard]] bool is_bounded_identifier(std::string_view value,
                                         std::size_t maximum) noexcept {
  if (value.empty() || value.size() > maximum) return false;
  const auto first = static_cast<unsigned char>(value.front());
  if (!((first >= 'a' && first <= 'z') ||
        (first >= 'A' && first <= 'Z') ||
        (first >= '0' && first <= '9'))) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char character) {
    const auto byte = static_cast<unsigned char>(character);
    return byte < 0x80 && is_identifier_character(byte);
  });
}

[[nodiscard]] bool is_provider(std::string_view value) noexcept {
  if (value.empty() || value.size() > SecretRef::max_provider_size) return false;
  const auto first = static_cast<unsigned char>(value.front());
  if (!((first >= 'a' && first <= 'z') ||
        (first >= 'A' && first <= 'Z') ||
        (first >= '0' && first <= '9'))) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char character) {
    const auto byte = static_cast<unsigned char>(character);
    return (byte >= 'a' && byte <= 'z') ||
           (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' ||
           byte == '-';
  });
}

[[nodiscard]] bool is_path(std::string_view path) noexcept {
  if (path.empty() || path.size() > SecretRef::max_path_size ||
      path.front() == '/' || path.back() == '/') {
    return false;
  }

  std::size_t segment_start = 0;
  while (segment_start < path.size()) {
    const std::size_t separator = path.find('/', segment_start);
    const std::size_t segment_end =
        separator == std::string_view::npos ? path.size() : separator;
    const std::string_view segment =
        path.substr(segment_start, segment_end - segment_start);
    if (segment.empty() || segment == "." || segment == "..") return false;
    for (char character : segment) {
      const auto byte = static_cast<unsigned char>(character);
      if (!((byte >= 'a' && byte <= 'z') ||
            (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' ||
            byte == ':' || byte == '-')) {
        return false;
      }
    }
    if (separator == std::string_view::npos) break;
    segment_start = separator + 1;
  }
  return true;
}

[[nodiscard]] int hex_value(char character) noexcept {
  if (character >= '0' && character <= '9') return character - '0';
  if (character >= 'a' && character <= 'f') return 10 + character - 'a';
  if (character >= 'A' && character <= 'F') return 10 + character - 'A';
  return -1;
}

[[nodiscard]] bool may_retain_last_known_good(SecretErrorCode code) noexcept {
  return code == SecretErrorCode::provider_unavailable ||
         code == SecretErrorCode::secure_memory_unavailable ||
         code == SecretErrorCode::allocation_failure;
}

using SecretDuration = SecretTime::duration;
using SecretDurationRep = SecretDuration::rep;
using UnsignedSecretDurationRep = std::make_unsigned_t<SecretDurationRep>;

static_assert(std::is_integral_v<SecretDurationRep>);
static_assert(std::is_signed_v<SecretDurationRep>);

constexpr SecretDuration kMaxSecretLifetime =
    std::chrono::duration_cast<SecretDuration>(
        RefreshingSecret::max_secret_lifetime);
static_assert(kMaxSecretLifetime > SecretDuration::zero());

// Callers establish expiry > now first. Unsigned modular subtraction then
// computes the mathematical positive distance without overflowing the signed
// clock representation, including when the points straddle the epoch.
[[nodiscard]] bool has_bounded_secret_lifetime(SecretTime now,
                                               SecretTime expiry) noexcept {
  const auto now_count =
      static_cast<UnsignedSecretDurationRep>(now.time_since_epoch().count());
  const auto expiry_count =
      static_cast<UnsignedSecretDurationRep>(expiry.time_since_epoch().count());
  const UnsignedSecretDurationRep lifetime_count = expiry_count - now_count;
  return lifetime_count <=
         static_cast<UnsignedSecretDurationRep>(kMaxSecretLifetime.count());
}

}  // namespace

std::string_view SecretError::message() const noexcept {
  switch (code) {
    case SecretErrorCode::invalid_reference:
      return "invalid secret reference";
    case SecretErrorCode::provider_unavailable:
      return "secret provider unavailable";
    case SecretErrorCode::access_denied:
      return "secret access denied";
    case SecretErrorCode::not_found:
      return "secret material not found";
    case SecretErrorCode::invalid_material:
      return "secret material invalid";
    case SecretErrorCode::expired:
      return "secret material expired";
    case SecretErrorCode::signer_mismatch:
      return "signer identity mismatch";
    case SecretErrorCode::draining:
      return "secret use is draining";
    case SecretErrorCode::secure_memory_unavailable:
      return "secure memory unavailable";
    case SecretErrorCode::allocation_failure:
      return "secure allocation failed";
  }
  return "secret operation failed";
}

std::ostream& operator<<(std::ostream& stream, const SecretError& error_value) {
  return stream << error_value.message();
}

SecretRef::SecretRef(std::string provider, std::string path,
                     std::string version)
    : provider_(std::move(provider)),
      path_(std::move(path)),
      version_(std::move(version)) {}

std::expected<SecretRef, SecretError> SecretRef::parse(std::string_view uri) {
  constexpr std::string_view prefix = "secret://";
  if (uri.size() > max_uri_size || !uri.starts_with(prefix)) {
    return std::unexpected(error(SecretErrorCode::invalid_reference));
  }

  const std::string_view body = uri.substr(prefix.size());
  const std::size_t path_separator = body.find('/');
  const std::size_t version_separator = body.rfind('@');
  if (path_separator == std::string_view::npos ||
      version_separator == std::string_view::npos ||
      version_separator <= path_separator + 1 ||
      version_separator + 1 >= body.size()) {
    return std::unexpected(error(SecretErrorCode::invalid_reference));
  }

  const std::string_view provider = body.substr(0, path_separator);
  const std::string_view path = body.substr(
      path_separator + 1, version_separator - path_separator - 1);
  const std::string_view version = body.substr(version_separator + 1);
  if (!is_provider(provider) || !is_path(path) ||
      !is_bounded_identifier(version, max_version_size) ||
      version.find('/') != std::string_view::npos ||
      version.find('@') != std::string_view::npos) {
    return std::unexpected(error(SecretErrorCode::invalid_reference));
  }

  return SecretRef(std::string(provider), std::string(path),
                   std::string(version));
}

std::ostream& operator<<(std::ostream& stream, const SecretRef&) {
  return stream << "<secret-reference:redacted>";
}

LockedBytes::LockedBytes(std::byte* mapping, std::size_t size,
                         std::size_t mapping_size) noexcept
    : mapping_(mapping), size_(size), mapping_size_(mapping_size) {}

LockedBytes::~LockedBytes() { clear(); }

LockedBytes::LockedBytes(LockedBytes&& other) noexcept
    : mapping_(std::exchange(other.mapping_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      mapping_size_(std::exchange(other.mapping_size_, 0)) {}

LockedBytes& LockedBytes::operator=(LockedBytes&& other) noexcept {
  if (this == &other) return *this;
  clear();
  mapping_ = std::exchange(other.mapping_, nullptr);
  size_ = std::exchange(other.size_, 0);
  mapping_size_ = std::exchange(other.mapping_size_, 0);
  return *this;
}

std::expected<LockedBytes, SecretError> LockedBytes::take(
    std::span<std::byte> source) noexcept {
  SourceWiper wipe_source(source);
  if (source.empty() || source.size() > max_size) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }

  const long raw_page_size = ::sysconf(_SC_PAGESIZE);
  if (raw_page_size <= 0) {
    return std::unexpected(error(SecretErrorCode::secure_memory_unavailable));
  }
  const auto page_size = static_cast<std::size_t>(raw_page_size);
  if (source.size() >
      std::numeric_limits<std::size_t>::max() - (page_size - 1)) {
    return std::unexpected(error(SecretErrorCode::allocation_failure));
  }
  const std::size_t mapping_size =
      ((source.size() + page_size - 1) / page_size) * page_size;

  void* raw_mapping =
      ::mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw_mapping == MAP_FAILED) {
    return std::unexpected(error(SecretErrorCode::allocation_failure));
  }
  auto* mapping = static_cast<std::byte*>(raw_mapping);

  if (::mlock(mapping, mapping_size) != 0) {
    secure_zero(std::span<std::byte>(mapping, mapping_size));
    ::munmap(mapping, mapping_size);
    return std::unexpected(error(SecretErrorCode::secure_memory_unavailable));
  }
#ifdef MADV_DONTDUMP
  if (::madvise(mapping, mapping_size, MADV_DONTDUMP) != 0) {
    secure_zero(std::span<std::byte>(mapping, mapping_size));
    ::munlock(mapping, mapping_size);
    ::munmap(mapping, mapping_size);
    return std::unexpected(error(SecretErrorCode::secure_memory_unavailable));
  }
#endif

  std::memcpy(mapping, source.data(), source.size());
  return LockedBytes(mapping, source.size(), mapping_size);
}

std::span<const std::byte> LockedBytes::bytes() const noexcept {
  return std::span<const std::byte>(mapping_, size_);
}

void LockedBytes::clear() noexcept {
  if (mapping_ == nullptr) return;
  secure_zero(std::span<std::byte>(mapping_, mapping_size_));
  ::munlock(mapping_, mapping_size_);
  ::munmap(mapping_, mapping_size_);
  mapping_ = nullptr;
  size_ = 0;
  mapping_size_ = 0;
}

std::ostream& operator<<(std::ostream& stream, const LockedBytes&) {
  return stream << "<locked-secret:redacted>";
}

SecretMetadata::SecretMetadata(std::string version_id, SecretTime expires_at)
    : version_id_(std::move(version_id)), expires_at_(expires_at) {}

std::expected<SecretMetadata, SecretError> SecretMetadata::create(
    std::string version_id, SecretTime expires_at) {
  if (!is_bounded_identifier(version_id, max_version_size) ||
      expires_at == SecretTime{}) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }
  return SecretMetadata(std::move(version_id), expires_at);
}

std::ostream& operator<<(std::ostream& stream, const SecretMetadata&) {
  return stream << "<secret-metadata:redacted>";
}

SecretMaterial::SecretMaterial(LockedBytes bytes, std::string version_id,
                               SecretTime expires_at)
    : bytes_(std::move(bytes)),
      version_id_(std::move(version_id)),
      expires_at_(expires_at) {}

std::expected<SecretMaterial, SecretError> SecretMaterial::create(
    LockedBytes bytes, std::string version_id, SecretTime expires_at) {
  if (bytes.empty() ||
      !is_bounded_identifier(version_id, SecretMetadata::max_version_size) ||
      expires_at == SecretTime{}) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }
  return SecretMaterial(std::move(bytes), std::move(version_id), expires_at);
}

std::ostream& operator<<(std::ostream& stream, const SecretMaterial&) {
  return stream << "<secret-material:redacted>";
}

SignerAddress::SignerAddress(
    std::span<const std::byte, byte_size> bytes) noexcept {
  std::copy(bytes.begin(), bytes.end(), bytes_);
}

std::expected<SignerAddress, SecretError> SignerAddress::parse(
    std::string_view address) {
  if (address.size() != 42 || address[0] != '0' ||
      (address[1] != 'x' && address[1] != 'X')) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }

  std::byte decoded[byte_size]{};
  for (std::size_t index = 0; index < byte_size; ++index) {
    const int high = hex_value(address[2 + index * 2]);
    const int low = hex_value(address[3 + index * 2]);
    if (high < 0 || low < 0) {
      secure_zero(decoded);
      return std::unexpected(error(SecretErrorCode::invalid_material));
    }
    decoded[index] = static_cast<std::byte>((high << 4) | low);
  }
  SignerAddress result(
      std::span<const std::byte, byte_size>(decoded, byte_size));
  secure_zero(decoded);
  return result;
}

bool SignerAddress::constant_time_equals(
    const SignerAddress& other) const noexcept {
  unsigned int difference = 0;
  for (std::size_t index = 0; index < byte_size; ++index) {
    difference |= std::to_integer<unsigned int>(bytes_[index] ^ other.bytes_[index]);
  }
  return difference == 0;
}

struct SecretLease::State {
  State(SecretMaterial value, std::uint64_t generation_value,
        SecretTime refresh_time, SecretTime drain_time)
      : material(std::move(value)),
        generation(generation_value),
        refresh_at(refresh_time),
        drain_at(drain_time) {}

  SecretMaterial material;
  std::uint64_t generation{0};
  SecretTime refresh_at{};
  SecretTime drain_at{};
  mutable std::atomic<bool> revoked{false};
  mutable std::atomic<SecretErrorCode> revocation_code{
      SecretErrorCode::draining};
};

SecretLease::SecretLease(std::shared_ptr<const State> state) noexcept
    : state_(std::move(state)) {}

SecretLease::~SecretLease() = default;
SecretLease::SecretLease(SecretLease&&) noexcept = default;
SecretLease& SecretLease::operator=(SecretLease&&) noexcept = default;

std::expected<std::span<const std::byte>, SecretError> SecretLease::bytes(
    SecretTime now) const noexcept {
  if (!state_) {
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  }
  if (state_->revoked.load(std::memory_order_acquire)) {
    return std::unexpected(
        error(state_->revocation_code.load(std::memory_order_relaxed)));
  }
  if (now >= state_->material.expires_at()) {
    return std::unexpected(error(SecretErrorCode::expired));
  }
  if (now >= state_->drain_at) {
    return std::unexpected(error(SecretErrorCode::draining));
  }
  return state_->material.bytes();
}

std::uint64_t SecretLease::generation() const noexcept {
  return state_ ? state_->generation : 0;
}

std::string_view SecretLease::version_id() const noexcept {
  return state_ ? state_->material.version_id() : std::string_view{};
}

SecretTime SecretLease::expires_at() const noexcept {
  return state_ ? state_->material.expires_at() : SecretTime{};
}

SecretLease::operator bool() const noexcept { return static_cast<bool>(state_); }

std::ostream& operator<<(std::ostream& stream, const SecretLease&) {
  return stream << "<secret-lease:redacted>";
}

struct RefreshingSecret::Impl {
  Impl(SecretRef secret_reference, std::shared_ptr<SecretProvider> secret_provider,
       std::chrono::seconds boundary,
       std::optional<SignerValidation> validation)
      : reference(std::move(secret_reference)),
        provider(std::move(secret_provider)),
        safety_boundary(boundary),
        signer_validation(std::move(validation)) {}

  [[nodiscard]] std::expected<SecretRefreshResult, SecretError> fail_refresh(
      SecretError failure, SecretTime now) {
    const std::shared_ptr<const SecretLease::State> existing =
        current.load(std::memory_order_acquire);
    if (may_retain_last_known_good(failure.code) && existing &&
        !existing->revoked.load(std::memory_order_acquire) &&
        now < existing->drain_at && now < existing->material.expires_at()) {
      std::lock_guard status_guard(status_mutex);
      last_refresh_failed = true;
      ++consecutive_failures;
      return SecretRefreshResult{
          SecretRefreshDisposition::retained_last_known_good,
          existing->generation};
    }

    SecretError terminal = failure;
    if (existing && may_retain_last_known_good(failure.code)) {
      terminal = error(now >= existing->material.expires_at()
                           ? SecretErrorCode::expired
                           : SecretErrorCode::draining);
    }
    if (existing) {
      existing->revocation_code.store(terminal.code, std::memory_order_relaxed);
      existing->revoked.store(true, std::memory_order_release);
    }
    current.store({}, std::memory_order_release);
    {
      std::lock_guard status_guard(status_mutex);
      last_refresh_failed = true;
      ++consecutive_failures;
      terminal_error = terminal.code;
    }
    return std::unexpected(terminal);
  }

  SecretRef reference;
  std::shared_ptr<SecretProvider> provider;
  std::chrono::seconds safety_boundary;
  std::optional<SignerValidation> signer_validation;
  mutable std::mutex refresh_mutex;
  mutable std::mutex status_mutex;
  std::atomic<std::shared_ptr<const SecretLease::State>> current;
  std::uint64_t next_generation{1};
  bool draining{false};
  bool last_refresh_failed{false};
  std::uint64_t consecutive_failures{0};
  SecretErrorCode terminal_error{SecretErrorCode::provider_unavailable};
};

RefreshingSecret::RefreshingSecret(std::unique_ptr<Impl> implementation) noexcept
    : implementation_(std::move(implementation)) {}

RefreshingSecret::~RefreshingSecret() = default;
RefreshingSecret::RefreshingSecret(RefreshingSecret&&) noexcept = default;
RefreshingSecret& RefreshingSecret::operator=(RefreshingSecret&&) noexcept = default;

std::expected<RefreshingSecret, SecretError> RefreshingSecret::create(
    SecretRef reference, std::shared_ptr<SecretProvider> provider,
    std::chrono::seconds safety_boundary,
    std::optional<SignerValidation> signer_validation) {
  if (!provider || safety_boundary <= std::chrono::seconds::zero() ||
      safety_boundary >
          std::chrono::duration_cast<std::chrono::seconds>(
              max_secret_lifetime) ||
      (signer_validation && !signer_validation->derive_address)) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }
  switch (provider->access_method()) {
    case SecretAccessMethod::workload_identity:
    case SecretAccessMethod::systemd_credential:
      break;
    default:
      return std::unexpected(error(SecretErrorCode::invalid_material));
  }

  auto implementation = std::unique_ptr<Impl>(new (std::nothrow) Impl(
      std::move(reference), std::move(provider), safety_boundary,
      std::move(signer_validation)));
  if (!implementation) {
    return std::unexpected(error(SecretErrorCode::allocation_failure));
  }
  return RefreshingSecret(std::move(implementation));
}

std::expected<SecretRefreshResult, SecretError> RefreshingSecret::refresh(
    SecretTime now) {
  if (!implementation_) {
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  }
  std::lock_guard refresh_guard(implementation_->refresh_mutex);
  {
    std::lock_guard status_guard(implementation_->status_mutex);
    if (implementation_->draining) {
      return std::unexpected(error(SecretErrorCode::draining));
    }
  }

  std::expected<SecretMaterial, SecretError> fetched =
      std::unexpected(error(SecretErrorCode::provider_unavailable));
  try {
    fetched = implementation_->provider->fetch(implementation_->reference);
  } catch (...) {
    fetched = std::unexpected(error(SecretErrorCode::provider_unavailable));
  }
  if (!fetched) {
    return implementation_->fail_refresh(fetched.error(), now);
  }

  SecretMaterial candidate = std::move(*fetched);
  if (candidate.version_id() != implementation_->reference.version()) {
    return implementation_->fail_refresh(
        error(SecretErrorCode::invalid_material), now);
  }
  const SecretTime expires_at = candidate.expires_at();
  if (expires_at <= now) {
    return implementation_->fail_refresh(error(SecretErrorCode::expired), now);
  }
  if (!has_bounded_secret_lifetime(now, expires_at)) {
    return implementation_->fail_refresh(
        error(SecretErrorCode::invalid_material), now);
  }

  // Ordering and the maximum distance are established before signed duration
  // arithmetic. Every result below lies in [now, expires_at].
  const SecretDuration lifetime = expires_at - now;
  const SecretDuration safety_boundary =
      std::chrono::duration_cast<SecretDuration>(
          implementation_->safety_boundary);
  if (lifetime <= safety_boundary) {
    return implementation_->fail_refresh(error(SecretErrorCode::expired), now);
  }

  if (implementation_->signer_validation) {
    std::expected<SignerAddress, SecretError> derived =
        std::unexpected(error(SecretErrorCode::invalid_material));
    try {
      derived = implementation_->signer_validation->derive_address(
          candidate.bytes());
    } catch (...) {
      derived = std::unexpected(error(SecretErrorCode::invalid_material));
    }
    if (!derived || !derived->constant_time_equals(
                        implementation_->signer_validation->expected_address)) {
      return implementation_->fail_refresh(
          error(SecretErrorCode::signer_mismatch), now);
    }
  }

  SecretTime refresh_at = now + lifetime / 2;
  const SecretTime latest_refresh = now + (lifetime - safety_boundary);
  if (refresh_at > latest_refresh) refresh_at = latest_refresh;

  const std::uint64_t generation = implementation_->next_generation++;
  std::shared_ptr<const SecretLease::State> complete;
  try {
    complete = std::make_shared<const SecretLease::State>(
        std::move(candidate), generation, refresh_at, latest_refresh);
  } catch (...) {
    return implementation_->fail_refresh(
        error(SecretErrorCode::allocation_failure), now);
  }

  implementation_->current.store(complete, std::memory_order_release);
  {
    std::lock_guard status_guard(implementation_->status_mutex);
    implementation_->last_refresh_failed = false;
    implementation_->consecutive_failures = 0;
    implementation_->terminal_error = SecretErrorCode::provider_unavailable;
  }
  return SecretRefreshResult{SecretRefreshDisposition::published, generation};
}

std::expected<SecretLease, SecretError> RefreshingSecret::acquire(
    SecretTime now) const noexcept {
  if (!implementation_) {
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  }
  {
    std::lock_guard status_guard(implementation_->status_mutex);
    if (implementation_->draining) {
      return std::unexpected(error(SecretErrorCode::draining));
    }
  }
  const std::shared_ptr<const SecretLease::State> state =
      implementation_->current.load(std::memory_order_acquire);
  if (!state) {
    std::lock_guard status_guard(implementation_->status_mutex);
    return std::unexpected(error(implementation_->terminal_error));
  }
  if (state->revoked.load(std::memory_order_acquire)) {
    return std::unexpected(
        error(state->revocation_code.load(std::memory_order_relaxed)));
  }
  if (now >= state->material.expires_at()) {
    return std::unexpected(error(SecretErrorCode::expired));
  }
  if (now >= state->drain_at) {
    return std::unexpected(error(SecretErrorCode::draining));
  }
  return SecretLease(state);
}

SecretRefreshSnapshot RefreshingSecret::snapshot(SecretTime now) const noexcept {
  SecretRefreshSnapshot result;
  if (!implementation_) return result;

  bool is_draining = false;
  bool refresh_failed = false;
  SecretErrorCode terminal_error = SecretErrorCode::provider_unavailable;
  {
    std::lock_guard status_guard(implementation_->status_mutex);
    is_draining = implementation_->draining;
    refresh_failed = implementation_->last_refresh_failed;
    terminal_error = implementation_->terminal_error;
    result.consecutive_failures = implementation_->consecutive_failures;
  }
  if (is_draining) {
    result.state = SecretRefreshState::draining;
    return result;
  }

  const std::shared_ptr<const SecretLease::State> state =
      implementation_->current.load(std::memory_order_acquire);
  if (!state) {
    if (terminal_error == SecretErrorCode::expired) {
      result.state = SecretRefreshState::expired;
    } else if (terminal_error == SecretErrorCode::draining) {
      result.state = SecretRefreshState::draining;
    } else {
      result.state = SecretRefreshState::uninitialized;
    }
    return result;
  }
  result.generation = state->generation;
  result.refresh_at = state->refresh_at;
  result.drain_at = state->drain_at;
  result.expires_at = state->material.expires_at();

  if (state->revoked.load(std::memory_order_acquire)) {
    result.state = SecretRefreshState::draining;
  } else if (now >= result.expires_at) {
    result.state = SecretRefreshState::expired;
  } else if (now >= result.drain_at) {
    result.state = SecretRefreshState::draining;
  } else if (refresh_failed) {
    result.state = SecretRefreshState::refresh_failed_last_known_good;
  } else if (now >= result.refresh_at) {
    result.state = SecretRefreshState::refresh_due;
  } else {
    result.state = SecretRefreshState::ready;
  }
  return result;
}

void RefreshingSecret::begin_drain() noexcept {
  if (!implementation_) return;
  std::lock_guard refresh_guard(implementation_->refresh_mutex);
  {
    std::lock_guard status_guard(implementation_->status_mutex);
    if (implementation_->draining) return;
    implementation_->draining = true;
    implementation_->terminal_error = SecretErrorCode::draining;
  }
  const std::shared_ptr<const SecretLease::State> state =
      implementation_->current.exchange({}, std::memory_order_acq_rel);
  if (state) {
    state->revocation_code.store(SecretErrorCode::draining,
                                 std::memory_order_relaxed);
    state->revoked.store(true, std::memory_order_release);
  }
}

std::ostream& operator<<(std::ostream& stream, const RefreshingSecret&) {
  return stream << "<refreshing-secret:redacted>";
}

namespace {

class SocketDescriptor final {
 public:
  explicit SocketDescriptor(int descriptor) noexcept : descriptor_(descriptor) {}
  ~SocketDescriptor() {
    if (descriptor_ >= 0) (void)::close(descriptor_);
  }
  SocketDescriptor(const SocketDescriptor&) = delete;
  SocketDescriptor& operator=(const SocketDescriptor&) = delete;
  [[nodiscard]] int get() const noexcept { return descriptor_; }

 private:
  int descriptor_;
};

[[nodiscard]] bool valid_agent_config(
    const WorkloadSecretProviderConfig& config) noexcept {
  constexpr std::string_view prefix{"unix:"};
  if (!config.unix_endpoint.starts_with(prefix)) return false;
  const std::string_view path =
      std::string_view{config.unix_endpoint}.substr(prefix.size());
  if (path.empty() || path.front() != '/' ||
      path.size() >= sizeof(sockaddr_un::sun_path) ||
      config.audience.empty() || config.audience.size() > 256U ||
      config.request_timeout <= std::chrono::milliseconds::zero() ||
      config.request_timeout > std::chrono::seconds{30} ||
      config.max_response_bytes < 256U ||
      config.max_response_bytes > 128U * 1024U) {
    return false;
  }
  return std::ranges::all_of(config.audience, [](char raw) {
    const auto value = static_cast<unsigned char>(raw);
    return value >= 0x21U && value <= 0x7eU;
  });
}

[[nodiscard]] SecretErrorCode provider_error_code(
    std::string_view code) noexcept {
  if (code == "access_denied") return SecretErrorCode::access_denied;
  if (code == "not_found") return SecretErrorCode::not_found;
  if (code == "invalid_material") return SecretErrorCode::invalid_material;
  if (code == "expired") return SecretErrorCode::expired;
  return SecretErrorCode::provider_unavailable;
}

using AgentResponse = std::expected<nlohmann::json, SecretError>;

[[nodiscard]] AgentResponse agent_request(
    const WorkloadSecretProviderConfig& config, const SecretRef& reference,
    std::string_view operation) {
  nlohmann::json request{{"operation", operation},
                         {"provider", reference.provider()},
                         {"path", reference.path()},
                         {"version", reference.version()},
                         {"audience", config.audience}};
  std::string wire = request.dump();
  if (wire.size() > 2048U)
    return std::unexpected(error(SecretErrorCode::invalid_reference));
  wire.push_back('\n');

  const int raw_descriptor =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (raw_descriptor < 0)
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  SocketDescriptor descriptor{raw_descriptor};
  const auto timeout_microseconds =
      std::chrono::duration_cast<std::chrono::microseconds>(
          config.request_timeout);
  const timeval timeout{
      static_cast<time_t>(timeout_microseconds.count() / 1'000'000),
      static_cast<suseconds_t>(timeout_microseconds.count() % 1'000'000)};
  if (::setsockopt(descriptor.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                   sizeof(timeout)) != 0 ||
      ::setsockopt(descriptor.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout,
                   sizeof(timeout)) != 0) {
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  }

  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const std::string_view path =
      std::string_view{config.unix_endpoint}.substr(5U);
  std::memcpy(address.sun_path, path.data(), path.size());
  address.sun_path[path.size()] = '\0';
  if (::connect(descriptor.get(), reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) != 0) {
    return std::unexpected(error(SecretErrorCode::provider_unavailable));
  }

  std::size_t sent = 0U;
  while (sent < wire.size()) {
    const ssize_t count =
        ::send(descriptor.get(), wire.data() + sent, wire.size() - sent,
               MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0)
      return std::unexpected(error(SecretErrorCode::provider_unavailable));
    sent += static_cast<std::size_t>(count);
  }

  std::string response;
  response.reserve(std::min<std::size_t>(config.max_response_bytes, 4096U));
  std::array<char, 4096> buffer{};
  bool complete = false;
  while (!complete) {
    const ssize_t count =
        ::recv(descriptor.get(), buffer.data(), buffer.size(), 0);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0)
      return std::unexpected(error(SecretErrorCode::provider_unavailable));
    if (count == 0) break;
    const std::size_t received = static_cast<std::size_t>(count);
    if (received > config.max_response_bytes ||
        response.size() > config.max_response_bytes - received)
      return std::unexpected(error(SecretErrorCode::invalid_material));
    const auto newline =
        std::find(buffer.begin(), buffer.begin() + count, '\n');
    response.append(buffer.data(),
                    static_cast<std::size_t>(newline - buffer.begin()));
    complete = newline != buffer.begin() + count;
  }
  if (response.empty() || !complete)
    return std::unexpected(error(SecretErrorCode::provider_unavailable));

  auto parsed = nlohmann::json::parse(response, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object())
    return std::unexpected(error(SecretErrorCode::invalid_material));
  if (!parsed.value("ok", false)) {
    if (!parsed.contains("error") || !parsed["error"].is_string())
      return std::unexpected(error(SecretErrorCode::provider_unavailable));
    return std::unexpected(
        error(provider_error_code(parsed["error"].get_ref<const std::string&>())));
  }
  return parsed;
}

[[nodiscard]] std::expected<std::vector<std::byte>, SecretError> decode_base64(
    std::string_view encoded) {
  if (encoded.empty() || encoded.size() > 88U * 1024U ||
      encoded.size() % 4U != 0U) {
    return std::unexpected(error(SecretErrorCode::invalid_material));
  }
  std::vector<unsigned char> decoded(encoded.size() / 4U * 3U);
  const int count = EVP_DecodeBlock(
      decoded.data(), reinterpret_cast<const unsigned char*>(encoded.data()),
      static_cast<int>(encoded.size()));
  if (count < 0)
    return std::unexpected(error(SecretErrorCode::invalid_material));
  std::size_t size = static_cast<std::size_t>(count);
  if (encoded.ends_with("==")) {
    size -= 2U;
  } else if (encoded.ends_with("=")) {
    --size;
  }
  if (size == 0U || size > LockedBytes::max_size)
    return std::unexpected(error(SecretErrorCode::invalid_material));
  std::vector<std::byte> result(size);
  std::memcpy(result.data(), decoded.data(), size);
  OPENSSL_cleanse(decoded.data(), decoded.size());
  return result;
}

class WorkloadIdentitySecretProvider final : public SecretProvider {
 public:
  explicit WorkloadIdentitySecretProvider(WorkloadSecretProviderConfig config)
      : config_(std::move(config)) {}

  [[nodiscard]] SecretAccessMethod access_method() const noexcept override {
    return SecretAccessMethod::workload_identity;
  }

  [[nodiscard]] std::expected<SecretMaterial, SecretError> fetch(
      const SecretRef& reference) override {
    auto response = agent_request(config_, reference, "fetch");
    if (!response) return std::unexpected(response.error());
    auto fields = response_fields(*response, reference);
    if (!fields) return std::unexpected(fields.error());
    if (!response->contains("material_base64") ||
        !(*response)["material_base64"].is_string()) {
      return std::unexpected(error(SecretErrorCode::invalid_material));
    }
    auto decoded = decode_base64(
        (*response)["material_base64"].get_ref<const std::string&>());
    if (!decoded) return std::unexpected(decoded.error());
    auto locked = LockedBytes::take(*decoded);
    if (!locked) return std::unexpected(locked.error());
    return SecretMaterial::create(std::move(*locked), std::move(fields->first),
                                  fields->second);
  }

  [[nodiscard]] std::expected<SecretMetadata, SecretError> metadata(
      const SecretRef& reference) override {
    auto response = agent_request(config_, reference, "metadata");
    if (!response) return std::unexpected(response.error());
    auto fields = response_fields(*response, reference);
    if (!fields) return std::unexpected(fields.error());
    return SecretMetadata::create(std::move(fields->first), fields->second);
  }

 private:
  using ResponseFields = std::pair<std::string, SecretTime>;

  [[nodiscard]] static std::expected<ResponseFields, SecretError>
  response_fields(const nlohmann::json& response, const SecretRef& reference) {
    if (!response.contains("version") || !response["version"].is_string() ||
        !response.contains("expires_at_unix_ms") ||
        !response["expires_at_unix_ms"].is_number_integer()) {
      return std::unexpected(error(SecretErrorCode::invalid_material));
    }
    std::string version = response["version"].get<std::string>();
    if (version != reference.version())
      return std::unexpected(error(SecretErrorCode::invalid_material));
    const std::int64_t expires =
        response["expires_at_unix_ms"].get<std::int64_t>();
    const auto expires_at =
        SecretTime{std::chrono::milliseconds{expires}};
    if (expires <= 0 || expires_at <= std::chrono::system_clock::now())
      return std::unexpected(error(SecretErrorCode::expired));
    return ResponseFields{std::move(version), expires_at};
  }

  WorkloadSecretProviderConfig config_;
};

}  // namespace

std::expected<std::shared_ptr<SecretProvider>, SecretError>
make_workload_identity_secret_provider(WorkloadSecretProviderConfig config) {
  if (!valid_agent_config(config))
    return std::unexpected(error(SecretErrorCode::invalid_reference));
  try {
    return std::shared_ptr<SecretProvider>{
        std::make_shared<WorkloadIdentitySecretProvider>(std::move(config))};
  } catch (...) {
    return std::unexpected(error(SecretErrorCode::allocation_failure));
  }
}

}  // namespace hyperliquid::runtime
