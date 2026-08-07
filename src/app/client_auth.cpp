#include "client_auth.hpp"

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>
#include <unistd.h>

namespace central {
namespace {

constexpr std::size_t kMaxRegistryEntries = 10'000;
constexpr std::uintmax_t kMaxRegistryBytes = 4U * 1024U * 1024U;
constexpr std::size_t kMaxRegistryLineBytes = 512;
constexpr std::size_t kRegistryReadChunkBytes = 64U * 1024U;

class FileDescriptor {
 public:
  explicit FileDescriptor(int value) noexcept : value_(value) {}
  ~FileDescriptor() {
    if (value_ >= 0) (void)::close(value_);
  }

  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;

  [[nodiscard]] int get() const noexcept { return value_; }

 private:
  int value_;
};

[[nodiscard]] int open_registry(const std::filesystem::path& path) noexcept {
  int descriptor;
  do {
    descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  } while (descriptor < 0 && errno == EINTR);
  return descriptor;
}

[[nodiscard]] ssize_t read_registry(int descriptor, void* destination,
                                    std::size_t size) noexcept {
  ssize_t count;
  do {
    count = ::read(descriptor, destination, size);
  } while (count < 0 && errno == EINTR);
  return count;
}


[[nodiscard]] bool valid_credential_id(std::string_view value) noexcept {
  if (value.empty() || value.size() > AuthenticatedConnection::max_credential_id_size)
    return false;
  for (const char raw_character : value) {
    const auto character = static_cast<unsigned char>(raw_character);
    if (character < 0x21U || character > 0x7eU) return false;
  }
  return true;
}

[[nodiscard]] AuthFailure failure(AuthFailure::Code code) noexcept {
  switch (code) {
    case AuthFailure::Code::unauthorized:
    case AuthFailure::Code::expired:
      return {code, 401U};
    case AuthFailure::Code::forbidden:
    case AuthFailure::Code::revoked:
    case AuthFailure::Code::invalid_principal:
    case AuthFailure::Code::untrusted_forwarder:
      return {code, 403U};
    case AuthFailure::Code::unavailable:
      return {code, 503U};
  }
  return {AuthFailure::Code::unavailable, 503U};
}

[[nodiscard]] bool constant_time_equal(const CredentialDigest& lhs,
                                       const CredentialDigest& rhs) noexcept {
  return CRYPTO_memcmp(lhs.data(), rhs.data(), lhs.size()) == 0;
}

struct DigestHash {
  [[nodiscard]] std::size_t operator()(const CredentialDigest& digest) const noexcept {
    std::size_t result = 0;
    for (const std::uint8_t byte : digest) {
      result = (result * static_cast<std::size_t>(131U)) ^
               static_cast<std::size_t>(byte);
    }
    return result;
  }
};

[[nodiscard]] std::optional<ReloadFailure> validate_entries(
    const std::vector<BearerCredential>& entries) {
  if (entries.size() > kMaxRegistryEntries)
    return ReloadFailure{ReloadFailureCode::registry_too_large};

  std::unordered_set<std::string_view> credential_ids;
  std::unordered_set<CredentialDigest, DigestHash> digests;
  credential_ids.reserve(entries.size());
  digests.reserve(entries.size());

  for (const BearerCredential& entry : entries) {
    if (!valid_credential_id(entry.credential_id))
      return ReloadFailure{ReloadFailureCode::invalid_credential_id};
    if (entry.not_before >= entry.expires_at)
      return ReloadFailure{ReloadFailureCode::invalid_time_range};
    if (!credential_ids.insert(entry.credential_id).second)
      return ReloadFailure{ReloadFailureCode::duplicate_credential_id};
    if (!digests.insert(entry.token_digest).second)
      return ReloadFailure{ReloadFailureCode::duplicate_token_digest};
  }
  return std::nullopt;
}

[[nodiscard]] bool currently_usable(
    CredentialStatus status, std::chrono::system_clock::time_point not_before,
    std::chrono::system_clock::time_point expires_at,
    std::chrono::system_clock::time_point now) noexcept {
  return status == CredentialStatus::active && now >= not_before && now < expires_at;
}

[[nodiscard]] std::optional<ReloadFailure> validate_generation_requirements(
    const ClientAuthConfig& config,
    const std::vector<BearerCredential>& entries,
    std::chrono::system_clock::time_point now) noexcept {
  bool has_current_bearer = false;
  for (const BearerCredential& entry : entries) {
    has_current_bearer =
        has_current_bearer ||
        currently_usable(entry.status, entry.not_before, entry.expires_at, now);
    if (config.legacy_credential.has_value() &&
        entry.credential_id == config.legacy_credential->credential_id)
      return ReloadFailure{ReloadFailureCode::duplicate_credential_id};
    if (config.legacy_credential.has_value() &&
        constant_time_equal(entry.token_digest,
                            config.legacy_credential->token_digest))
      return ReloadFailure{ReloadFailureCode::duplicate_token_digest};
  }

  if (!entries.empty() && !has_current_bearer)
    return ReloadFailure{ReloadFailureCode::no_current_credential};

  const bool has_current_legacy =
      config.legacy_credential.has_value() &&
      currently_usable(config.legacy_credential->status,
                       config.legacy_credential->not_before,
                       config.legacy_credential->expires_at, now);
  if (config.mode == AuthMode::bearer && !has_current_bearer)
    return ReloadFailure{ReloadFailureCode::no_current_credential};
  if (config.mode == AuthMode::transition &&
      !config.trusted_proxy_uid.has_value() && !has_current_bearer &&
      !has_current_legacy)
    return ReloadFailure{ReloadFailureCode::no_current_credential};
  return std::nullopt;
}

[[nodiscard]] std::optional<AuthFailure> credential_failure(
    CredentialStatus status, std::chrono::system_clock::time_point not_before,
    std::chrono::system_clock::time_point expires_at,
    std::chrono::system_clock::time_point now) noexcept {
  if (status == CredentialStatus::revoked)
    return failure(AuthFailure::Code::revoked);
  if (status == CredentialStatus::disabled)
    return failure(AuthFailure::Code::unauthorized);
  if (now < not_before) return failure(AuthFailure::Code::unauthorized);
  if (now >= expires_at) return failure(AuthFailure::Code::expired);
  return std::nullopt;
}

[[nodiscard]] std::chrono::system_clock::time_point reauthentication_deadline(
    std::chrono::system_clock::time_point now,
    std::chrono::system_clock::time_point credential_expiry,
    std::chrono::seconds max_session_lifetime) noexcept {
  using Clock = std::chrono::system_clock;
  const auto lifetime =
      std::chrono::duration_cast<Clock::duration>(max_session_lifetime);
  const auto session_deadline =
      now > Clock::time_point::max() - lifetime ? Clock::time_point::max()
                                               : now + lifetime;
  return std::min(session_deadline, credential_expiry);
}

[[nodiscard]] std::optional<std::string_view> bearer_token(
    const UpgradeRequest& request) noexcept {
  if (!request.authorization.has_value()) return std::nullopt;
  constexpr std::string_view prefix = "Bearer ";
  const std::string_view authorization = *request.authorization;
  if (!authorization.starts_with(prefix)) return std::nullopt;
  const std::string_view token = authorization.substr(prefix.size());
  if (token.empty() || token.size() > UpgradeRequest::max_authorization_size - prefix.size())
    return std::nullopt;
  for (const char raw_character : token) {
    const auto character = static_cast<unsigned char>(raw_character);
    if (character < 0x21U || character > 0x7eU) return std::nullopt;
  }
  return token;
}

[[nodiscard]] bool is_space(char character) noexcept {
  return character == ' ' || character == '\t' || character == '\r' ||
         character == '\v' || character == '\f';
}

[[nodiscard]] std::optional<std::array<std::string_view, 7>> split_registry_line(
    std::string_view line) noexcept {
  std::array<std::string_view, 7> fields{};
  std::size_t count = 0;
  std::size_t position = 0;
  while (position < line.size()) {
    while (position < line.size() && is_space(line[position])) ++position;
    if (position == line.size()) break;
    if (count == fields.size()) return std::nullopt;
    const std::size_t begin = position;
    while (position < line.size() && !is_space(line[position])) ++position;
    fields[count++] = line.substr(begin, position - begin);
  }
  if (count != fields.size()) return std::nullopt;
  return fields;
}

[[nodiscard]] std::optional<CredentialDigest> parse_digest(
    std::string_view encoded) noexcept {
  if (encoded.size() != 64U) return std::nullopt;
  CredentialDigest digest{};
  const auto nibble = [](char character) -> std::optional<std::uint8_t> {
    if (character >= '0' && character <= '9')
      return static_cast<std::uint8_t>(character - '0');
    if (character >= 'a' && character <= 'f')
      return static_cast<std::uint8_t>(character - 'a' + 10);
    if (character >= 'A' && character <= 'F')
      return static_cast<std::uint8_t>(character - 'A' + 10);
    return std::nullopt;
  };
  for (std::size_t index = 0; index < digest.size(); ++index) {
    const auto high = nibble(encoded[index * 2U]);
    const auto low = nibble(encoded[index * 2U + 1U]);
    if (!high.has_value() || !low.has_value()) return std::nullopt;
    digest[index] = static_cast<std::uint8_t>(
        static_cast<unsigned>(*high) * 16U + static_cast<unsigned>(*low));
  }
  return digest;
}

[[nodiscard]] std::optional<std::chrono::system_clock::time_point> parse_time(
    std::string_view encoded) noexcept {
  std::int64_t seconds_value = 0;
  const auto result = std::from_chars(encoded.data(), encoded.data() + encoded.size(),
                                      seconds_value);
  using Clock = std::chrono::system_clock;
  const auto maximum_seconds =
      std::chrono::duration_cast<std::chrono::seconds>(Clock::duration::max())
          .count();
  if (result.ec != std::errc{} || result.ptr != encoded.data() + encoded.size() ||
      seconds_value < 0 || seconds_value > maximum_seconds)
    return std::nullopt;
  return Clock::time_point{std::chrono::duration_cast<Clock::duration>(
      std::chrono::seconds{seconds_value})};
}

[[nodiscard]] std::optional<CredentialStatus> parse_status(
    std::string_view encoded) noexcept {
  if (encoded == "active") return CredentialStatus::active;
  if (encoded == "disabled") return CredentialStatus::disabled;
  if (encoded == "revoked") return CredentialStatus::revoked;
  return std::nullopt;
}

[[nodiscard]] std::optional<bool> parse_operator_capability(
    std::string_view encoded) noexcept {
  if (encoded == "true") return true;
  if (encoded == "false") return false;
  return std::nullopt;
}

}  // namespace


bool UpgradeRequest::within_bounds() const noexcept {
  if (target.size() > max_target_size || host.size() > max_host_size ||
      (origin.has_value() && origin->size() > max_origin_size) ||
      (authorization.has_value() &&
       authorization->size() > max_authorization_size) ||
      (forwarded_principal.has_value() &&
       forwarded_principal->size() > PrincipalId::max_size) ||
      header_bytes > max_header_bytes || header_fields > max_header_fields ||
      authorization_headers > 1U || forwarded_principal_headers > 1U)
    return false;
  if (authorization_headers > 0U && !authorization.has_value()) return false;
  if (forwarded_principal_headers > 0U && !forwarded_principal.has_value())
    return false;
  return true;
}

std::string_view auth_failure_body(const AuthFailure& auth_failure) noexcept {
  if (auth_failure.http_status == 401U) return R"({"error":"unauthorized"})";
  if (auth_failure.http_status == 403U) return R"({"error":"forbidden"})";
  return R"({"error":"authentication_unavailable"})";
}

CredentialDigest sha256_token(std::string_view token) noexcept {
  CredentialDigest digest{};
  (void)SHA256(reinterpret_cast<const unsigned char*>(token.data()), token.size(),
               digest.data());
  return digest;
}

CredentialRegistryLoad load_credential_registry_file(
    const std::filesystem::path& path) noexcept {
  try {
    const int raw_descriptor = open_registry(path);
    if (raw_descriptor < 0)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::source_unavailable});
    const FileDescriptor descriptor{raw_descriptor};

    struct stat status {};
    if (::fstat(descriptor.get(), &status) != 0 || !S_ISREG(status.st_mode))
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::source_unavailable});
    if ((status.st_uid != 0U &&
         status.st_uid != static_cast<uid_t>(::geteuid())) ||
        (status.st_mode & (S_IWGRP | S_IWOTH)) != 0)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_permissions});
    if (status.st_size < 0)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::source_unavailable});
    const auto file_size = static_cast<std::uintmax_t>(status.st_size);
    if (file_size > kMaxRegistryBytes)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::registry_too_large});

    std::string contents(static_cast<std::size_t>(file_size), '\0');
    std::size_t offset = 0;
    while (offset < contents.size()) {
      const std::size_t requested =
          std::min(kRegistryReadChunkBytes, contents.size() - offset);
      const ssize_t count = read_registry(
          descriptor.get(), contents.data() + offset, requested);
      if (count <= 0)
        return std::unexpected(
            ReloadFailure{ReloadFailureCode::source_unavailable});
      offset += static_cast<std::size_t>(count);
    }
    char extra = '\0';
    if (read_registry(descriptor.get(), &extra, 1U) != 0)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::source_unavailable});

    std::vector<BearerCredential> entries;
    std::size_t line_begin = 0;
    while (line_begin < contents.size()) {
      const std::size_t newline = contents.find('\n', line_begin);
      const std::size_t line_end =
          newline == std::string::npos ? contents.size() : newline;
      const std::string_view line{contents.data() + line_begin,
                                  line_end - line_begin};
      if (line.empty() || line.size() > kMaxRegistryLineBytes)
        return std::unexpected(ReloadFailure{ReloadFailureCode::malformed_registry});
      const auto fields = split_registry_line(line);
      if (!fields.has_value())
        return std::unexpected(ReloadFailure{ReloadFailureCode::malformed_registry});
      auto principal = PrincipalId::parse((*fields)[1]);
      const auto digest = parse_digest((*fields)[2]);
      const auto not_before = parse_time((*fields)[3]);
      const auto expires_at = parse_time((*fields)[4]);
      const auto status_value = parse_status((*fields)[5]);
      const auto can_operate = parse_operator_capability((*fields)[6]);
      if (!principal.has_value() || !digest.has_value() ||
          !not_before.has_value() || !expires_at.has_value() ||
          !status_value.has_value() || !can_operate.has_value())
        return std::unexpected(ReloadFailure{ReloadFailureCode::malformed_registry});
      entries.push_back(BearerCredential{
          std::string{(*fields)[0]}, std::move(*principal), *digest,
          *not_before, *expires_at, *status_value, *can_operate});
      if (entries.size() > kMaxRegistryEntries)
        return std::unexpected(ReloadFailure{ReloadFailureCode::registry_too_large});
      if (newline == std::string::npos) break;
      line_begin = newline + 1U;
    }

    if (const auto invalid = validate_entries(entries); invalid.has_value())
      return std::unexpected(*invalid);
    return entries;
  } catch (...) {
    return std::unexpected(ReloadFailure{ReloadFailureCode::source_unavailable});
  }
}

struct ClientAuthenticator::Generation {
  std::uint64_t number;
  std::vector<BearerCredential> entries;
};

ClientAuthenticator::ClientAuthenticator(
    ClientAuthConfig config, CredentialRegistryLoader loader,
    AuthTimeSource time_source,
    std::shared_ptr<const Generation> initial_generation)
    : config_(std::move(config)),
      loader_(std::move(loader)),
      time_source_(std::move(time_source)),
      generation_(std::move(initial_generation)) {}

ClientAuthenticator::~ClientAuthenticator() = default;

std::expected<std::unique_ptr<ClientAuthenticator>, ReloadFailure>
ClientAuthenticator::create(ClientAuthConfig config,
                            CredentialRegistryLoader loader,
                            AuthTimeSource time_source) {
  try {
    if (config.max_session_lifetime <= std::chrono::seconds::zero() ||
        config.max_session_lifetime > std::chrono::hours{24})
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_configuration});
    if (config.mode == AuthMode::proxy_mtls &&
        !config.trusted_proxy_uid.has_value())
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_configuration});
    if (config.mode != AuthMode::transition &&
        config.legacy_credential.has_value())
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_configuration});
    if (config.proxy_operator_principals.size() > kMaxRegistryEntries ||
        (config.mode == AuthMode::bearer &&
         !config.proxy_operator_principals.empty()))
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_configuration});
    std::unordered_set<std::string_view> operator_principals;
    operator_principals.reserve(config.proxy_operator_principals.size());
    for (const PrincipalId& principal : config.proxy_operator_principals) {
      if (!operator_principals.insert(principal.value()).second)
        return std::unexpected(
            ReloadFailure{ReloadFailureCode::invalid_configuration});
    }
    if (!time_source) {
      time_source = [] { return std::chrono::system_clock::now(); };
    }
    const auto now = time_source();

    if (config.legacy_credential.has_value()) {
      const LegacyCredential& legacy = *config.legacy_credential;
      if (!valid_credential_id(legacy.credential_id))
        return std::unexpected(
            ReloadFailure{ReloadFailureCode::invalid_credential_id});
      if (legacy.not_before >= legacy.expires_at)
        return std::unexpected(
            ReloadFailure{ReloadFailureCode::invalid_time_range});
    }

    if (!loader) {
      loader = [] { return CredentialRegistryLoad{std::vector<BearerCredential>{}}; };
    }
    auto loaded = loader();
    if (!loaded.has_value()) return std::unexpected(loaded.error());
    if (const auto invalid = validate_entries(*loaded); invalid.has_value())
      return std::unexpected(*invalid);

    if (const auto invalid =
            validate_generation_requirements(config, *loaded, now);
        invalid.has_value())
      return std::unexpected(*invalid);

    auto generation = std::make_shared<const Generation>(
        Generation{1U, std::move(*loaded)});
    return std::unique_ptr<ClientAuthenticator>{new ClientAuthenticator(
        std::move(config), std::move(loader), std::move(time_source),
        std::move(generation))};
  } catch (...) {
    return std::unexpected(
        ReloadFailure{ReloadFailureCode::source_unavailable});
  }
}

std::expected<AuthenticatedConnection, AuthFailure>
ClientAuthenticator::authenticate(ClientId connection_id,
                                  const UpgradeRequest& request) const noexcept {
  try {
    if (!request.within_bounds())
      return std::unexpected(failure(AuthFailure::Code::unauthorized));
    const auto current = generation_.load(std::memory_order_acquire);
    if (!current)
      return std::unexpected(failure(AuthFailure::Code::unavailable));
    const auto now = time_source_();

    const bool has_forwarded_principal = request.forwarded_principal.has_value();
    if (has_forwarded_principal) {
      if (request.peer.transport != PeerTransport::unix_socket ||
          !config_.trusted_proxy_uid.has_value() ||
          request.peer.uid != *config_.trusted_proxy_uid ||
          config_.mode == AuthMode::bearer)
        return std::unexpected(
            failure(AuthFailure::Code::untrusted_forwarder));

      auto principal = PrincipalId::parse(*request.forwarded_principal);
      if (!principal.has_value())
        return std::unexpected(failure(AuthFailure::Code::invalid_principal));

      if (request.authorization.has_value()) {
        const auto token = bearer_token(request);
        if (!token.has_value())
          return std::unexpected(failure(AuthFailure::Code::unauthorized));
        const CredentialDigest digest = sha256_token(*token);
        const BearerCredential* matched = nullptr;
        for (const BearerCredential& entry : current->entries) {
          if (constant_time_equal(entry.token_digest, digest)) matched = &entry;
        }
        if (matched == nullptr)
          return std::unexpected(failure(AuthFailure::Code::unauthorized));
        if (const auto denied =
                credential_failure(matched->status, matched->not_before,
                                   matched->expires_at, now);
            denied.has_value())
          return std::unexpected(*denied);
        if (matched->principal_id != *principal)
          return std::unexpected(failure(AuthFailure::Code::forbidden));
      }

      bool can_operate = false;
      for (const PrincipalId& operator_principal :
           config_.proxy_operator_principals) {
        if (operator_principal == *principal) {
          can_operate = true;
          break;
        }
      }
      return AuthenticatedConnection{
          connection_id, std::move(*principal), AuthMethod::proxy_mtls,
          "proxy-mtls", now,
          reauthentication_deadline(
              now, std::chrono::system_clock::time_point::max(),
              config_.max_session_lifetime),
          true, can_operate};
    }

    if (config_.mode == AuthMode::proxy_mtls ||
        !request.authorization.has_value())
      return std::unexpected(failure(AuthFailure::Code::unauthorized));
    const auto token = bearer_token(request);
    if (!token.has_value())
      return std::unexpected(failure(AuthFailure::Code::unauthorized));
    const CredentialDigest digest = sha256_token(*token);

    const BearerCredential* matched = nullptr;
    for (const BearerCredential& entry : current->entries) {
      if (constant_time_equal(entry.token_digest, digest)) matched = &entry;
    }
    if (matched != nullptr) {
      if (const auto denied = credential_failure(
              matched->status, matched->not_before, matched->expires_at, now);
          denied.has_value())
        return std::unexpected(*denied);
      return AuthenticatedConnection{
          connection_id, matched->principal_id, AuthMethod::bearer,
          matched->credential_id, now,
          reauthentication_deadline(now, matched->expires_at,
                                    config_.max_session_lifetime),
          true, matched->can_operate};
    }

    if (config_.mode == AuthMode::transition &&
        config_.legacy_credential.has_value() &&
        constant_time_equal(config_.legacy_credential->token_digest, digest)) {
      const LegacyCredential& legacy = *config_.legacy_credential;
      if (const auto denied = credential_failure(
              legacy.status, legacy.not_before, legacy.expires_at, now);
          denied.has_value())
        return std::unexpected(*denied);
      return AuthenticatedConnection{
          connection_id, legacy.principal_id, AuthMethod::legacy_read_only,
          legacy.credential_id, now,
          reauthentication_deadline(now, legacy.expires_at,
                                    config_.max_session_lifetime),
          false, false};
    }

    return std::unexpected(failure(AuthFailure::Code::unauthorized));
  } catch (...) {
    return std::unexpected(failure(AuthFailure::Code::unavailable));
  }
}

ReloadResult ClientAuthenticator::reload() noexcept {
  try {
    std::lock_guard lock{reload_mutex_};
    auto loaded = loader_();
    if (!loaded.has_value()) return std::unexpected(loaded.error());
    if (const auto invalid = validate_entries(*loaded); invalid.has_value())
      return std::unexpected(*invalid);
    const auto now = time_source_();
    if (const auto invalid =
            validate_generation_requirements(config_, *loaded, now);
        invalid.has_value())
      return std::unexpected(*invalid);

    const auto previous = generation_.load(std::memory_order_acquire);
    if (!previous)
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::source_unavailable});
    if (previous->number == std::numeric_limits<std::uint64_t>::max())
      return std::unexpected(
          ReloadFailure{ReloadFailureCode::invalid_configuration});
    const std::uint64_t next_number = previous->number + 1U;
    auto next = std::make_shared<const Generation>(
        Generation{next_number, std::move(*loaded)});
    generation_.store(std::move(next), std::memory_order_release);
    return next_number;
  } catch (...) {
    return std::unexpected(
        ReloadFailure{ReloadFailureCode::source_unavailable});
  }
}

std::uint64_t ClientAuthenticator::generation() const noexcept {
  const auto current = generation_.load(std::memory_order_acquire);
  return current ? current->number : 0U;
}

}  // namespace central
