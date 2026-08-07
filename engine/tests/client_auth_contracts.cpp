#include "authenticated_connection.hpp"
#include "client_auth.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <linux/fs.h>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using central::AuthFailure;
using central::AuthMethod;
using central::AuthMode;
using central::BearerCredential;
using central::ClientAuthConfig;
using central::ClientAuthenticator;
using central::CredentialRegistryLoad;
using central::CredentialStatus;
using central::LegacyCredential;
using central::PeerCredentials;
using central::PrincipalId;
using central::ReloadFailure;
using central::ReloadFailureCode;
using central::UpgradeRequest;

const auto kNow = std::chrono::system_clock::time_point{1'800'000'000s};

PrincipalId principal(std::string_view value) {
  auto parsed = PrincipalId::parse(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

BearerCredential credential(
    std::string id, std::string_view principal_value, std::string_view token,
    std::chrono::system_clock::time_point not_before = kNow - 1h,
    std::chrono::system_clock::time_point expires_at = kNow + 1h,
    CredentialStatus status = CredentialStatus::active,
    bool can_operate = false) {
  return BearerCredential{std::move(id), principal(principal_value),
                          central::sha256_token(token), not_before, expires_at,
                          status, can_operate};
}

struct MutableRegistry {
  CredentialRegistryLoad result;
};

struct AuthFixture {
  std::shared_ptr<MutableRegistry> source;
  std::unique_ptr<ClientAuthenticator> authenticator;
};

AuthFixture make_authenticator(ClientAuthConfig config,
                               std::vector<BearerCredential> entries) {
  auto source = std::make_shared<MutableRegistry>(
      MutableRegistry{CredentialRegistryLoad{std::move(entries)}});
  auto created = ClientAuthenticator::create(
      std::move(config), [source] { return source->result; }, [] { return kNow; });
  assert(created.has_value());
  return {std::move(source), std::move(*created)};
}

UpgradeRequest request(
    std::optional<std::string_view> authorization = std::nullopt,
    std::optional<std::string_view> forwarded_principal = std::nullopt,
    PeerCredentials peer = PeerCredentials::non_unix()) {
  UpgradeRequest result;
  result.target = "/v1/orders";
  result.host = "engine.internal";
  result.authorization = authorization;
  result.forwarded_principal = forwarded_principal;
  result.peer = peer;
  return result;
}

std::string registry_document(std::string_view credential_id,
                              std::string_view principal_id,
                              bool can_operate = false) {
  constexpr std::string_view digest =
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  return std::string{credential_id} + " " + std::string{principal_id} + " " +
         std::string{digest} + " 1799996400 1800003600 active " +
         (can_operate ? "true\n" : "false\n");
}

void write_registry_file(const std::filesystem::path& path,
                         std::string_view contents, mode_t mode) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  assert(output);
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  output.close();
  assert(output);
  assert(::chmod(path.c_str(), mode) == 0);
}

bool exchange_paths(const std::filesystem::path& lhs,
                    const std::filesystem::path& rhs) {
  return ::syscall(SYS_renameat2, AT_FDCWD, lhs.c_str(), AT_FDCWD, rhs.c_str(),
                   RENAME_EXCHANGE) == 0;
}

void expect_failure(
    const std::expected<central::AuthenticatedConnection, AuthFailure>& result,
    AuthFailure::Code code, unsigned status) {
  assert(!result.has_value());
  assert(result.error().code == code);
  assert(result.error().http_status == status);
}

void test_principal_grammar_and_immutable_types() {
  static_assert(!std::is_default_constructible_v<PrincipalId>);
  static_assert(!std::is_constructible_v<PrincipalId, std::string>);
  static_assert(!std::is_constructible_v<PrincipalId, std::string_view>);
  static_assert(!std::is_assignable_v<central::AuthenticatedConnection&,
                                      central::AuthenticatedConnection>);

  const std::string maximum(PrincipalId::max_size, 'A');
  assert(PrincipalId::parse("a").has_value());
  assert(PrincipalId::parse(maximum).has_value());
  assert(PrincipalId::parse("AazZ09._:@/-b").has_value());
  assert(PrincipalId::parse("team//desk").has_value());
  assert(PrincipalId::parse("name..part").has_value());

  assert(!PrincipalId::parse("").has_value());
  assert(!PrincipalId::parse(std::string(PrincipalId::max_size + 1U, 'a'))
              .has_value());
  assert(!PrincipalId::parse("-leading").has_value());
  assert(!PrincipalId::parse("/leading").has_value());
  assert(!PrincipalId::parse("trailing/").has_value());
  assert(!PrincipalId::parse("team/../desk").has_value());
  assert(!PrincipalId::parse("team/..").has_value());
  assert(!PrincipalId::parse("white space").has_value());
  assert(!PrincipalId::parse("tab\tvalue").has_value());
  assert(!PrincipalId::parse("back\\slash").has_value());
  assert(!PrincipalId::parse("percent%2Fescape").has_value());
  assert(!PrincipalId::parse(std::string{"high\x80", 5}).has_value());
}

void test_token_digest_is_sha256() {
  constexpr central::CredentialDigest expected{
      0xbaU, 0x78U, 0x16U, 0xbfU, 0x8fU, 0x01U, 0xcfU, 0xeaU,
      0x41U, 0x41U, 0x40U, 0xdeU, 0x5dU, 0xaeU, 0x22U, 0x23U,
      0xb0U, 0x03U, 0x61U, 0xa3U, 0x96U, 0x17U, 0x7aU, 0x9cU,
      0xb4U, 0x10U, 0xffU, 0x61U, 0xf2U, 0x00U, 0x15U, 0xadU};
  assert(central::sha256_token("abc") == expected);
}

void test_forwarder_uid_headers_and_conflicts_fail_closed() {
  ClientAuthConfig config;
  config.mode = AuthMode::transition;
  config.trusted_proxy_uid = 901U;
  config.proxy_operator_principals.push_back(principal("desk.alpha"));
  auto fixture = make_authenticator(
      config, {credential("alpha-token", "desk.alpha", "token-alpha")});

  auto trusted = fixture.authenticator->authenticate(
      17U, request(std::nullopt, "desk.alpha",
                   PeerCredentials::unix_peer(901U, 40U, 41U)));
  assert(trusted.has_value());
  assert(trusted->connection_id == 17U);
  assert(trusted->principal_id.value() == "desk.alpha");
  assert(trusted->method == AuthMethod::proxy_mtls);
  assert(trusted->can_submit_orders);
  assert(trusted->can_operate);

  const auto non_operator = fixture.authenticator->authenticate(
      171U, request(std::nullopt, "desk.beta",
                    PeerCredentials::unix_peer(901U)));
  assert(non_operator.has_value());
  assert(!non_operator->can_operate);

  expect_failure(fixture.authenticator->authenticate(
                     18U, request(std::nullopt, "desk.alpha")),
                 AuthFailure::Code::untrusted_forwarder, 403U);
  expect_failure(
      fixture.authenticator->authenticate(
          19U, request("Bearer token-alpha", "desk.alpha",
                       PeerCredentials::unix_peer(902U))),
      AuthFailure::Code::untrusted_forwarder, 403U);

  auto duplicate_identity =
      request(std::nullopt, "desk.alpha", PeerCredentials::unix_peer(901U));
  duplicate_identity.forwarded_principal_headers = 2U;
  expect_failure(fixture.authenticator->authenticate(20U, duplicate_identity),
                 AuthFailure::Code::unauthorized, 401U);

  auto duplicate_authorization = request("Bearer token-alpha");
  duplicate_authorization.authorization_headers = 2U;
  expect_failure(
      fixture.authenticator->authenticate(21U, duplicate_authorization),
      AuthFailure::Code::unauthorized, 401U);

  expect_failure(
      fixture.authenticator->authenticate(
          22U, request("Bearer token-alpha", "desk.beta",
                       PeerCredentials::unix_peer(901U))),
      AuthFailure::Code::forbidden, 403U);

  // A valid weaker bearer must not rescue malformed stronger proxy identity.
  expect_failure(
      fixture.authenticator->authenticate(
          23U, request("Bearer token-alpha", "desk/../alpha",
                       PeerCredentials::unix_peer(901U))),
      AuthFailure::Code::invalid_principal, 403U);

  auto oversized = request("Bearer token-alpha");
  oversized.header_bytes = UpgradeRequest::max_header_bytes + 1U;
  expect_failure(fixture.authenticator->authenticate(24U, oversized),
                 AuthFailure::Code::unauthorized, 401U);
}

void test_bearer_status_time_and_identity_binding() {
  ClientAuthConfig config;
  config.mode = AuthMode::bearer;
  auto fixture = make_authenticator(
      config,
      {credential("active", "principal.active", "active-token", kNow - 1h,
                  kNow + 20min, CredentialStatus::active, true),
       credential("expired", "principal.expired", "expired-token", kNow - 2h,
                  kNow - 1s),
       credential("revoked", "principal.revoked", "revoked-token", kNow - 1h,
                  kNow + 1h, CredentialStatus::revoked, true),
       credential("disabled", "principal.disabled", "disabled-token", kNow - 1h,
                  kNow + 1h, CredentialStatus::disabled),
       credential("future", "principal.future", "future-token", kNow + 1s,
                  kNow + 1h)});

  auto accepted = fixture.authenticator->authenticate(
      31U, request("Bearer active-token"));
  assert(accepted.has_value());
  assert(accepted->principal_id.value() == "principal.active");
  assert(accepted->credential_id == "active");
  assert(accepted->method == AuthMethod::bearer);
  assert(accepted->can_submit_orders);
  assert(accepted->can_operate);
  assert(accepted->authenticated_at == kNow);
  assert(accepted->reauthenticate_at == kNow + 20min);

  expect_failure(fixture.authenticator->authenticate(
                     32U, request("Bearer wrong-token")),
                 AuthFailure::Code::unauthorized, 401U);
  expect_failure(fixture.authenticator->authenticate(
                     33U, request("Bearer expired-token")),
                 AuthFailure::Code::expired, 401U);
  expect_failure(fixture.authenticator->authenticate(
                     34U, request("Bearer revoked-token")),
                 AuthFailure::Code::revoked, 403U);
  expect_failure(fixture.authenticator->authenticate(
                     35U, request("Bearer disabled-token")),
                 AuthFailure::Code::unauthorized, 401U);
  expect_failure(fixture.authenticator->authenticate(
                     36U, request("Bearer future-token")),
                 AuthFailure::Code::unauthorized, 401U);
  expect_failure(fixture.authenticator->authenticate(37U, request("Bearer ")),
                 AuthFailure::Code::unauthorized, 401U);
  expect_failure(fixture.authenticator->authenticate(38U, request("bearer active-token")),
                 AuthFailure::Code::unauthorized, 401U);
}

void test_legacy_credential_is_migration_only_and_read_only() {
  ClientAuthConfig config;
  config.mode = AuthMode::transition;
  config.trusted_proxy_uid = 901U;
  config.legacy_credential = LegacyCredential{
      "legacy-global", principal("migration.legacy"),
      central::sha256_token("legacy-token"), kNow - 1h, kNow + 10min,
      CredentialStatus::active};
  auto fixture = make_authenticator(
      config, {credential("strong", "principal.strong", "strong-token")});

  auto legacy = fixture.authenticator->authenticate(
      41U, request("Bearer legacy-token"));
  assert(legacy.has_value());
  assert(legacy->principal_id.value() == "migration.legacy");
  assert(legacy->method == AuthMethod::legacy_read_only);
  assert(!legacy->can_submit_orders);
  assert(!legacy->can_operate);
  assert(legacy->reauthenticate_at == kNow + 10min);

  auto strong = fixture.authenticator->authenticate(
      42U, request("Bearer strong-token"));
  assert(strong.has_value());
  assert(strong->principal_id.value() == "principal.strong");
  assert(strong->method == AuthMethod::bearer);
  assert(strong->can_submit_orders);
  assert(!strong->can_operate);

  // Presence of an invalid stronger forwarded identity cannot downgrade to the
  // otherwise valid legacy token.
  expect_failure(
      fixture.authenticator->authenticate(
          43U, request("Bearer legacy-token", "migration/../legacy",
                       PeerCredentials::unix_peer(901U))),
      AuthFailure::Code::invalid_principal, 403U);
}

void test_reload_is_atomic_and_retains_last_known_good() {
  ClientAuthConfig config;
  config.mode = AuthMode::bearer;
  auto fixture = make_authenticator(
      config, {credential("generation-old", "principal.old", "rotating-token")});
  assert(fixture.authenticator->generation() == 1U);

  fixture.source->result = std::vector<BearerCredential>{
      credential("generation-new", "principal.new", "rotating-token",
                 kNow - 1h, kNow + 1h, CredentialStatus::active, true)};
  auto reloaded = fixture.authenticator->reload();
  assert(reloaded.has_value());
  assert(*reloaded == 2U);
  auto current = fixture.authenticator->authenticate(
      51U, request("Bearer rotating-token"));
  assert(current.has_value());
  assert(current->principal_id.value() == "principal.new");
  assert(current->credential_id == "generation-new");
  assert(current->can_operate);

  fixture.source->result = std::vector<BearerCredential>{
      credential("duplicate", "principal.bad-one", "bad-token-one"),
      credential("duplicate", "principal.bad-two", "bad-token-two")};
  auto malformed_reload = fixture.authenticator->reload();
  assert(!malformed_reload.has_value());
  assert(malformed_reload.error().code ==
         ReloadFailureCode::duplicate_credential_id);
  assert(fixture.authenticator->generation() == 2U);
  const auto retained_after_malformed = fixture.authenticator->authenticate(
      52U, request("Bearer rotating-token"));
  assert(retained_after_malformed.has_value());
  assert(retained_after_malformed->principal_id.value() == "principal.new");
  assert(retained_after_malformed->can_operate);

  fixture.source->result = std::unexpected(
      ReloadFailure{ReloadFailureCode::source_unavailable});
  auto unavailable_reload = fixture.authenticator->reload();
  assert(!unavailable_reload.has_value());
  assert(fixture.authenticator->generation() == 2U);
  const auto retained_after_unavailable = fixture.authenticator->authenticate(
      53U, request("Bearer rotating-token"));
  assert(retained_after_unavailable.has_value());
  assert(retained_after_unavailable->credential_id == "generation-new");
  assert(retained_after_unavailable->can_operate);
}

void test_unusable_reload_generations_retain_last_known_good() {
  ClientAuthConfig config;
  config.mode = AuthMode::bearer;
  auto source = std::make_shared<MutableRegistry>(MutableRegistry{
      CredentialRegistryLoad{std::vector<BearerCredential>{credential(
          "last-known-good", "principal.retained", "retained-token")}}});
  std::size_t time_calls = 0;
  auto created = ClientAuthenticator::create(
      config, [source] { return source->result; },
      [&time_calls] {
        ++time_calls;
        return kNow;
      });
  assert(created.has_value());
  assert(time_calls == 1U);

  std::vector<std::vector<BearerCredential>> rejected_generations;
  rejected_generations.emplace_back();
  rejected_generations.push_back(
      {credential("future-only", "principal.future", "rejected-secret-token",
                  kNow + 1s, kNow + 1h)});
  rejected_generations.push_back(
      {credential("disabled-only", "principal.disabled",
                  "rejected-secret-token", kNow - 1h, kNow + 1h,
                  CredentialStatus::disabled)});
  rejected_generations.push_back(
      {credential("revoked-only", "principal.revoked",
                  "rejected-secret-token", kNow - 1h, kNow + 1h,
                  CredentialStatus::revoked)});
  rejected_generations.push_back(
      {credential("expired-only", "principal.expired",
                  "rejected-secret-token", kNow - 2h, kNow - 1s)});

  central::ClientId connection_id = 80U;
  for (auto& rejected_generation : rejected_generations) {
    source->result = std::move(rejected_generation);
    const std::size_t calls_before_reload = time_calls;
    const auto rejected = (*created)->reload();
    assert(!rejected.has_value());
    assert(rejected.error().code ==
           ReloadFailureCode::no_current_credential);
    assert(time_calls == calls_before_reload + 1U);
    assert((*created)->generation() == 1U);

    const auto retained = (*created)->authenticate(
        connection_id++, request("Bearer retained-token"));
    assert(retained.has_value());
    assert(retained->principal_id.value() == "principal.retained");
    assert(retained->credential_id == "last-known-good");
  }

  const auto rejected_token = (*created)->authenticate(
      connection_id, request("Bearer rejected-secret-token"));
  assert(!rejected_token.has_value());
  const std::string_view body =
      central::auth_failure_body(rejected_token.error());
  assert(body == R"({"error":"unauthorized"})");
  assert(body.find("rejected-secret-token") == std::string_view::npos);
}

void test_reload_rechecks_transition_mode_at_one_captured_time() {
  ClientAuthConfig config;
  config.mode = AuthMode::transition;
  config.legacy_credential = LegacyCredential{
      "expiring-legacy", principal("principal.legacy"),
      central::sha256_token("legacy-token"), kNow - 1h, kNow + 1min,
      CredentialStatus::active};
  auto source = std::make_shared<MutableRegistry>(
      MutableRegistry{CredentialRegistryLoad{
          std::vector<BearerCredential>{}}});
  auto now = kNow;
  std::size_t time_calls = 0;
  auto created = ClientAuthenticator::create(
      config, [source] { return source->result; },
      [&now, &time_calls] {
        ++time_calls;
        return now;
      });
  assert(created.has_value());
  assert(time_calls == 1U);

  now = kNow + 2min;
  const auto rejected = (*created)->reload();
  assert(!rejected.has_value());
  assert(rejected.error().code ==
         ReloadFailureCode::no_current_credential);
  assert(time_calls == 2U);
  assert((*created)->generation() == 1U);
}

void test_registry_file_validation_is_descriptor_bound() {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() /
      ("client-auth-contracts-" + std::to_string(::getpid()));
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  error.clear();
  assert(std::filesystem::create_directory(directory, error));
  assert(!error);

  const auto secure = directory / "secure.registry";
  const auto insecure = directory / "insecure.registry";
  const auto symlink = directory / "registry.link";
  write_registry_file(secure,
                      registry_document("safe-id", "safe.one", true), 0600);
  write_registry_file(insecure,
                      registry_document("evil-id", "evil.one"), 0666);

  const auto secure_load = central::load_credential_registry_file(secure);
  assert(secure_load.has_value());
  assert(secure_load->size() == 1U);
  assert(secure_load->front().credential_id == "safe-id");
  assert(secure_load->front().can_operate);
  const auto insecure_load = central::load_credential_registry_file(insecure);
  assert(!insecure_load.has_value());
  assert(insecure_load.error().code ==
         ReloadFailureCode::invalid_permissions);

  std::filesystem::create_symlink(secure, symlink, error);
  assert(!error);
  const auto symlink_load = central::load_credential_registry_file(symlink);
  assert(!symlink_load.has_value());
  assert(symlink_load.error().code ==
         ReloadFailureCode::source_unavailable);

  const auto checked = directory / "checked.registry";
  const auto replacement = directory / "replacement.registry";
  write_registry_file(checked, registry_document("safe-id", "safe.one"), 0600);
  write_registry_file(replacement,
                      registry_document("evil-id", "evil.one"), 0666);
  assert(exchange_paths(checked, replacement));
  assert(exchange_paths(checked, replacement));

  std::atomic<bool> running{true};
  std::atomic<bool> exchange_failed{false};
  std::atomic<std::size_t> exchanges{0U};
  std::thread replacer([&] {
    while (running.load(std::memory_order_acquire)) {
      if (!exchange_paths(checked, replacement)) {
        exchange_failed.store(true, std::memory_order_release);
        break;
      }
      exchanges.fetch_add(1U, std::memory_order_release);
    }
  });
  while (exchanges.load(std::memory_order_acquire) < 100U &&
         !exchange_failed.load(std::memory_order_acquire))
    std::this_thread::yield();
  assert(!exchange_failed.load(std::memory_order_acquire));

  std::size_t safe_loads = 0U;
  std::size_t permission_rejections = 0U;
  for (std::size_t attempt = 0; attempt < 5'000U; ++attempt) {
    const auto loaded = central::load_credential_registry_file(checked);
    if (loaded.has_value()) {
      ++safe_loads;
      assert(loaded->size() == 1U);
      assert(loaded->front().credential_id == "safe-id");
      assert(loaded->front().principal_id.value() == "safe.one");
    } else {
      ++permission_rejections;
      assert(loaded.error().code ==
             ReloadFailureCode::invalid_permissions);
    }
    std::this_thread::yield();
  }
  running.store(false, std::memory_order_release);
  replacer.join();
  assert(!exchange_failed.load(std::memory_order_acquire));
  assert(safe_loads > 0U);
  assert(permission_rejections > 0U);

  std::filesystem::remove_all(directory, error);
  assert(!error);
}

void test_concurrent_handshakes_observe_whole_generations() {
  ClientAuthConfig config;
  config.mode = AuthMode::bearer;
  auto fixture = make_authenticator(
      config, {credential("old-id", "principal.old", "shared-rotation-token")});

  std::atomic<bool> stop{false};
  std::atomic<bool> invalid_observation{false};
  std::thread handshakes([&] {
    while (!stop.load(std::memory_order_acquire)) {
      auto authenticated = fixture.authenticator->authenticate(
          61U, request("Bearer shared-rotation-token"));
      if (!authenticated.has_value()) {
        invalid_observation.store(true, std::memory_order_release);
        break;
      }
      const bool old_generation =
          authenticated->principal_id.value() == "principal.old" &&
          authenticated->credential_id == "old-id" &&
          !authenticated->can_operate;
      const bool new_generation =
          authenticated->principal_id.value() == "principal.new" &&
          authenticated->credential_id == "new-id" &&
          authenticated->can_operate;
      if (!old_generation && !new_generation) {
        invalid_observation.store(true, std::memory_order_release);
        break;
      }
    }
  });

  for (std::size_t index = 0; index < 100U; ++index) {
    const bool publish_new = (index % 2U) == 0U;
    fixture.source->result = std::vector<BearerCredential>{credential(
        publish_new ? "new-id" : "old-id",
        publish_new ? "principal.new" : "principal.old",
        "shared-rotation-token", kNow - 1h, kNow + 1h,
        CredentialStatus::active, publish_new)};
    const auto result = fixture.authenticator->reload();
    assert(result.has_value());
  }
  stop.store(true, std::memory_order_release);
  handshakes.join();
  assert(!invalid_observation.load(std::memory_order_acquire));
}

void test_external_failures_are_bounded_and_secret_free() {
  constexpr std::string_view secret = "do-not-reflect-this-token";
  ClientAuthConfig config;
  config.mode = AuthMode::bearer;
  auto fixture = make_authenticator(
      config, {credential("known", "principal.known", "known-token")});
  const auto denied = fixture.authenticator->authenticate(
      71U, request("Bearer do-not-reflect-this-token"));
  assert(!denied.has_value());
  const std::string_view body = central::auth_failure_body(denied.error());
  assert(body == R"({"error":"unauthorized"})");
  assert(body.find(secret) == std::string_view::npos);
  assert(body.size() < 64U);

  const AuthFailure unavailable{AuthFailure::Code::unavailable, 503U};
  assert(central::auth_failure_body(unavailable) ==
         R"({"error":"authentication_unavailable"})");
}

}  // namespace

int main() {
  test_principal_grammar_and_immutable_types();
  test_token_digest_is_sha256();
  test_forwarder_uid_headers_and_conflicts_fail_closed();
  test_bearer_status_time_and_identity_binding();
  test_legacy_credential_is_migration_only_and_read_only();
  test_reload_is_atomic_and_retains_last_known_good();
  test_unusable_reload_generations_retain_last_known_good();
  test_reload_rechecks_transition_mode_at_one_captured_time();
  test_registry_file_validation_is_descriptor_bound();
  test_concurrent_handshakes_observe_whole_generations();
  test_external_failures_are_bounded_and_secret_free();
  return 0;
}
