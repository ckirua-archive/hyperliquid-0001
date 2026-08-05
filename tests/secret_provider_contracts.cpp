#include "secret_provider.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <optional>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using hyperliquid::runtime::LockedBytes;
using hyperliquid::runtime::RefreshingSecret;
using hyperliquid::runtime::SecretAccessMethod;
using hyperliquid::runtime::SecretError;
using hyperliquid::runtime::SecretErrorCode;
using hyperliquid::runtime::SecretMaterial;
using hyperliquid::runtime::SecretMetadata;
using hyperliquid::runtime::SecretProvider;
using hyperliquid::runtime::SecretRef;
using hyperliquid::runtime::SecretRefreshDisposition;
using hyperliquid::runtime::SecretRefreshState;
using hyperliquid::runtime::SecretTime;
using hyperliquid::runtime::SignerAddress;
using hyperliquid::runtime::SignerValidation;

constexpr SecretTime kNow = SecretTime{} + std::chrono::hours(24 * 100);
constexpr std::string_view kReference =
    "secret://workload-vault/trading/agent-key@version-17";
constexpr std::string_view kVersion = "version-17";

SecretRef reference() {
  auto parsed = SecretRef::parse(kReference);
  assert(parsed.has_value());
  return std::move(*parsed);
}

class FakeProvider final : public SecretProvider {
 public:
  explicit FakeProvider(SecretAccessMethod method =
                            SecretAccessMethod::workload_identity)
      : method_(method) {}

  SecretAccessMethod access_method() const noexcept override { return method_; }

  std::expected<SecretMaterial, SecretError> fetch(
      const SecretRef&) override {
    ++fetch_count;
    if (failure.has_value()) return std::unexpected(*failure);

    std::vector<std::byte> transient(payload_size, payload_byte);
    auto locked = LockedBytes::take(transient);
    transient_was_wiped =
        std::all_of(transient.begin(), transient.end(), [](std::byte byte) {
          return byte == std::byte{0};
        });
    if (!locked) return std::unexpected(locked.error());
    return SecretMaterial::create(std::move(*locked), version, expires_at);
  }

  std::expected<SecretMetadata, SecretError> metadata(
      const SecretRef&) override {
    ++metadata_count;
    if (failure.has_value()) return std::unexpected(*failure);
    return SecretMetadata::create(version, expires_at);
  }

  SecretAccessMethod method_;
  std::optional<SecretError> failure;
  std::string version{std::string(kVersion)};
  SecretTime expires_at{kNow + 2h};
  std::byte payload_byte{std::byte{0x41}};
  std::size_t payload_size{32};
  std::size_t fetch_count{0};
  std::size_t metadata_count{0};
  bool transient_was_wiped{false};
};

RefreshingSecret make_refreshing(
    const std::shared_ptr<FakeProvider>& provider,
    std::optional<SignerValidation> validation = std::nullopt) {
  auto created = RefreshingSecret::create(reference(), provider, 15min,
                                           std::move(validation));
  assert(created.has_value());
  return std::move(*created);
}

void assert_error(const auto& result, SecretErrorCode expected) {
  assert(!result.has_value());
  assert(result.error().code == expected);
}

void test_reference_is_strictly_pinned_and_bounded() {
  const SecretRef parsed = reference();
  assert(parsed.provider() == "workload-vault");
  assert(parsed.path() == "trading/agent-key");
  assert(parsed.version() == kVersion);

  assert_error(SecretRef::parse("file:///tmp/key@1"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault/key"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault/key@"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault//key@1"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault/a/../key@1"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault/key%2fchild@1"),
               SecretErrorCode::invalid_reference);
  assert_error(SecretRef::parse("secret://vault/key@latest?token=value"),
               SecretErrorCode::invalid_reference);

  const std::string long_provider(SecretRef::max_provider_size + 1, 'a');
  assert_error(SecretRef::parse("secret://" + long_provider + "/key@1"),
               SecretErrorCode::invalid_reference);
  const std::string long_path(SecretRef::max_path_size + 1, 'a');
  assert_error(SecretRef::parse("secret://vault/" + long_path + "@1"),
               SecretErrorCode::invalid_reference);
  const std::string long_version(SecretRef::max_version_size + 1, '1');
  assert_error(SecretRef::parse("secret://vault/key@" + long_version),
               SecretErrorCode::invalid_reference);
}

void test_locked_bytes_wipe_inputs_and_are_move_only() {
  static_assert(!std::is_copy_constructible_v<LockedBytes>);
  static_assert(!std::is_copy_assignable_v<LockedBytes>);
  static_assert(std::is_nothrow_move_constructible_v<LockedBytes>);
  static_assert(!std::is_copy_constructible_v<SecretMaterial>);

  std::vector<std::byte> source(64, std::byte{0x7b});
  auto locked_result = LockedBytes::take(source);
  assert(locked_result.has_value());
  assert(std::all_of(source.begin(), source.end(), [](std::byte byte) {
    return byte == std::byte{0};
  }));
  LockedBytes locked = std::move(*locked_result);
  assert(locked.size() == 64);
  assert(std::all_of(locked.bytes().begin(), locked.bytes().end(),
                     [](std::byte byte) { return byte == std::byte{0x7b}; }));

  LockedBytes moved = std::move(locked);
  assert(locked.empty());
  assert(locked.bytes().empty());
  assert(moved.size() == 64);

  std::vector<std::byte> replacement_source(8, std::byte{0x22});
  auto replacement_result = LockedBytes::take(replacement_source);
  assert(replacement_result.has_value());
  moved = std::move(*replacement_result);  // wipes the replaced mapping first
  assert(moved.size() == 8);
  moved.clear();
  assert(moved.empty());

  std::vector<std::byte> oversized(LockedBytes::max_size + 1,
                                   std::byte{0x55});
  auto failed = LockedBytes::take(oversized);
  assert_error(failed, SecretErrorCode::invalid_material);
  assert(std::all_of(oversized.begin(), oversized.end(), [](std::byte byte) {
    return byte == std::byte{0};
  }));
}

void test_provider_boundary_and_material_metadata() {
  auto workload_provider = std::make_shared<FakeProvider>();
  assert(workload_provider->access_method() ==
         SecretAccessMethod::workload_identity);
  auto metadata = workload_provider->metadata(reference());
  assert(metadata.has_value());
  assert(metadata->version_id() == kVersion);
  assert(metadata->expires_at() == kNow + 2h);

  auto systemd_provider = std::make_shared<FakeProvider>(
      SecretAccessMethod::systemd_credential);
  auto refreshing = make_refreshing(systemd_provider);
  auto refreshed = refreshing.refresh(kNow);
  assert(refreshed.has_value());
  assert(systemd_provider->transient_was_wiped);
}

void test_missing_denied_and_expired_material_fail_closed() {
  for (const SecretErrorCode code : {SecretErrorCode::not_found,
                                     SecretErrorCode::access_denied}) {
    auto provider = std::make_shared<FakeProvider>();
    provider->failure = SecretError{code};
    auto refreshing = make_refreshing(provider);
    assert_error(refreshing.refresh(kNow), code);
    assert_error(refreshing.acquire(kNow), code);
  }

  auto expired_provider = std::make_shared<FakeProvider>();
  expired_provider->expires_at = kNow;
  auto expired = make_refreshing(expired_provider);
  assert_error(expired.refresh(kNow), SecretErrorCode::expired);
  assert_error(expired.acquire(kNow), SecretErrorCode::expired);

  auto inside_boundary_provider = std::make_shared<FakeProvider>();
  inside_boundary_provider->expires_at = kNow + 15min;
  auto inside_boundary = make_refreshing(inside_boundary_provider);
  assert_error(inside_boundary.refresh(kNow), SecretErrorCode::expired);

  auto wrong_version_provider = std::make_shared<FakeProvider>();
  wrong_version_provider->version = "version-18";
  auto wrong_version = make_refreshing(wrong_version_provider);
  assert_error(wrong_version.refresh(kNow),
               SecretErrorCode::invalid_material);
  assert_error(wrong_version.acquire(kNow),
               SecretErrorCode::invalid_material);
}

void test_timestamp_ordering_and_bounded_lifetime() {
  constexpr SecretTime::duration maximum_lifetime =
      std::chrono::duration_cast<SecretTime::duration>(
          RefreshingSecret::max_secret_lifetime);
  constexpr SecretTime::duration tick{1};
  static_assert(maximum_lifetime > SecretTime::duration::zero());
  static_assert(RefreshingSecret::max_secret_lifetime == 8784h);

  auto extreme_provider = std::make_shared<FakeProvider>();
  extreme_provider->expires_at = SecretTime::max();
  auto extreme = make_refreshing(extreme_provider);
  const auto extreme_result = extreme.refresh(SecretTime::min());
  assert_error(extreme_result, SecretErrorCode::invalid_material);
  assert_error(extreme.acquire(SecretTime::min()),
               SecretErrorCode::invalid_material);
  std::ostringstream extreme_output;
  extreme_output << extreme_result.error();
  assert(extreme_output.str() == "secret material invalid");
  assert(extreme_output.str().find(kReference) == std::string::npos);
  assert(extreme_output.str().find(kVersion) == std::string::npos);

  auto reversed_provider = std::make_shared<FakeProvider>();
  reversed_provider->expires_at = SecretTime::min();
  auto reversed = make_refreshing(reversed_provider);
  assert_error(reversed.refresh(SecretTime::max()),
               SecretErrorCode::expired);

  auto above_maximum_provider = std::make_shared<FakeProvider>();
  above_maximum_provider->expires_at =
      kNow + maximum_lifetime + tick;
  auto above_maximum = make_refreshing(above_maximum_provider);
  assert_error(above_maximum.refresh(kNow),
               SecretErrorCode::invalid_material);

  auto lower_boundary_provider = std::make_shared<FakeProvider>();
  lower_boundary_provider->expires_at =
      SecretTime::min() + maximum_lifetime;
  auto lower_boundary = make_refreshing(lower_boundary_provider);
  assert(lower_boundary.refresh(SecretTime::min()).has_value());
  const auto lower_snapshot = lower_boundary.snapshot(SecretTime::min());
  assert(lower_snapshot.expires_at == lower_boundary_provider->expires_at);
  assert(lower_snapshot.refresh_at ==
         SecretTime::min() + maximum_lifetime / 2);

  const SecretTime upper_boundary_now =
      SecretTime::max() - maximum_lifetime;
  auto upper_boundary_provider = std::make_shared<FakeProvider>();
  upper_boundary_provider->expires_at = SecretTime::max();
  auto upper_boundary = make_refreshing(upper_boundary_provider);
  assert(upper_boundary.refresh(upper_boundary_now).has_value());
  const auto upper_snapshot = upper_boundary.snapshot(upper_boundary_now);
  assert(upper_snapshot.expires_at == SecretTime::max());
  assert(upper_snapshot.drain_at ==
         upper_boundary_now +
             (maximum_lifetime -
              std::chrono::duration_cast<SecretTime::duration>(15min)));

  auto oversized_boundary_provider = std::make_shared<FakeProvider>();
  const auto oversized_boundary =
      RefreshingSecret::create(
          reference(), oversized_boundary_provider,
          std::chrono::duration_cast<std::chrono::seconds>(
              RefreshingSecret::max_secret_lifetime) +
              1s);
  assert_error(oversized_boundary, SecretErrorCode::invalid_material);
}

void test_signer_validation_mismatch_revokes_existing_leases() {
  auto expected = SignerAddress::parse(
      "0x1111111111111111111111111111111111111111");
  auto other = SignerAddress::parse(
      "0x2222222222222222222222222222222222222222");
  assert(expected.has_value());
  assert(other.has_value());
  assert(expected->constant_time_equals(*expected));
  assert(!expected->constant_time_equals(*other));

  bool mismatch = false;
  SignerValidation validation{
      *expected,
      [expected_address = *expected, other_address = *other, &mismatch](
          std::span<const std::byte>)
          -> std::expected<SignerAddress, SecretError> {
        return mismatch ? other_address : expected_address;
      }};

  auto provider = std::make_shared<FakeProvider>();
  auto refreshing = make_refreshing(provider, std::move(validation));
  auto first = refreshing.refresh(kNow);
  assert(first.has_value());
  auto old_lease = refreshing.acquire(kNow);
  assert(old_lease.has_value());
  assert(old_lease->bytes(kNow).has_value());

  mismatch = true;
  assert_error(refreshing.refresh(kNow + 1min),
               SecretErrorCode::signer_mismatch);
  assert_error(refreshing.acquire(kNow + 1min),
               SecretErrorCode::signer_mismatch);
  assert_error(old_lease->bytes(kNow + 1min),
               SecretErrorCode::signer_mismatch);
}

void test_refresh_retains_last_known_good_only_before_boundary() {
  auto provider = std::make_shared<FakeProvider>();
  provider->expires_at = kNow + 1h;
  auto refreshing = make_refreshing(provider);

  const auto first = refreshing.refresh(kNow);
  assert(first.has_value());
  assert(first->disposition == SecretRefreshDisposition::published);
  assert(first->generation == 1);

  provider->failure = SecretError{SecretErrorCode::provider_unavailable};
  const auto retained = refreshing.refresh(kNow + 31min);
  assert(retained.has_value());
  assert(retained->disposition ==
         SecretRefreshDisposition::retained_last_known_good);
  assert(retained->generation == 1);
  const auto snapshot = refreshing.snapshot(kNow + 31min);
  assert(snapshot.state ==
         SecretRefreshState::refresh_failed_last_known_good);
  assert(snapshot.consecutive_failures == 1);
  auto lease = refreshing.acquire(kNow + 31min);
  assert(lease.has_value());
  assert(lease->generation() == 1);

  assert_error(refreshing.refresh(kNow + 45min),
               SecretErrorCode::draining);
  assert_error(refreshing.acquire(kNow + 45min),
               SecretErrorCode::draining);
  assert_error(lease->bytes(kNow + 45min), SecretErrorCode::draining);
}

void test_denial_never_uses_last_known_good() {
  auto provider = std::make_shared<FakeProvider>();
  auto refreshing = make_refreshing(provider);
  assert(refreshing.refresh(kNow).has_value());
  auto lease = refreshing.acquire(kNow);
  assert(lease.has_value());

  provider->failure = SecretError{SecretErrorCode::access_denied};
  assert_error(refreshing.refresh(kNow + 1min),
               SecretErrorCode::access_denied);
  assert_error(refreshing.acquire(kNow + 1min),
               SecretErrorCode::access_denied);
  assert_error(lease->bytes(kNow + 1min), SecretErrorCode::access_denied);
}

void test_refresh_atomically_publishes_complete_generations() {
  auto provider = std::make_shared<FakeProvider>();
  auto refreshing = make_refreshing(provider);
  auto first_refresh = refreshing.refresh(kNow);
  assert(first_refresh.has_value());
  auto first = refreshing.acquire(kNow);
  assert(first.has_value());
  assert(first->generation() == 1);
  assert(first->version_id() == kVersion);
  auto first_bytes = first->bytes(kNow);
  assert(first_bytes.has_value());
  assert(std::all_of(first_bytes->begin(), first_bytes->end(),
                     [](std::byte byte) { return byte == std::byte{0x41}; }));

  provider->payload_byte = std::byte{0x42};
  provider->payload_size = 48;
  provider->expires_at = kNow + 3h;
  auto second_refresh = refreshing.refresh(kNow + 1min);
  assert(second_refresh.has_value());
  assert(second_refresh->disposition == SecretRefreshDisposition::published);
  assert(second_refresh->generation == 2);

  auto second = refreshing.acquire(kNow + 1min);
  assert(second.has_value());
  assert(second->generation() == 2);
  auto second_bytes = second->bytes(kNow + 1min);
  assert(second_bytes.has_value());
  assert(second_bytes->size() == 48);
  assert(std::all_of(second_bytes->begin(), second_bytes->end(),
                     [](std::byte byte) { return byte == std::byte{0x42}; }));

  // A reader holding the prior immutable generation observes all of generation
  // one, never a mixture with the newly published material.
  first_bytes = first->bytes(kNow + 1min);
  assert(first_bytes.has_value());
  assert(first_bytes->size() == 32);
  assert(std::all_of(first_bytes->begin(), first_bytes->end(),
                     [](std::byte byte) { return byte == std::byte{0x41}; }));
}

void test_explicit_drain_is_terminal_and_revokes_leases() {
  auto provider = std::make_shared<FakeProvider>();
  auto refreshing = make_refreshing(provider);
  assert(refreshing.refresh(kNow).has_value());
  auto lease = refreshing.acquire(kNow);
  assert(lease.has_value());

  refreshing.begin_drain();
  refreshing.begin_drain();
  assert(refreshing.snapshot(kNow).state == SecretRefreshState::draining);
  assert_error(refreshing.acquire(kNow), SecretErrorCode::draining);
  assert_error(refreshing.refresh(kNow), SecretErrorCode::draining);
  assert_error(lease->bytes(kNow), SecretErrorCode::draining);
}

void test_failures_and_streams_are_stably_redacted() {
  constexpr std::string_view secret_text = "never-print-this-secret";
  constexpr std::string_view secret_path = "trading/agent-key";
  constexpr std::string_view secret_version = "version-17";

  std::ostringstream output;
  output << reference() << ' ' << SecretError{SecretErrorCode::access_denied};
  assert(output.str().find(secret_text) == std::string::npos);
  assert(output.str().find(secret_path) == std::string::npos);
  assert(output.str().find(secret_version) == std::string::npos);
  assert(output.str().find("secret access denied") != std::string::npos);

  std::vector<std::byte> source(secret_text.size());
  for (std::size_t index = 0; index < secret_text.size(); ++index) {
    source[index] = static_cast<std::byte>(secret_text[index]);
  }
  auto locked = LockedBytes::take(source);
  assert(locked.has_value());
  auto material = SecretMaterial::create(std::move(*locked),
                                         std::string(kVersion), kNow + 1h);
  assert(material.has_value());
  std::ostringstream protected_output;
  protected_output << *material;
  assert(protected_output.str().find(secret_text) == std::string::npos);
  assert(protected_output.str().find(secret_version) == std::string::npos);
  assert(protected_output.str() == "<secret-material:redacted>");
}

}  // namespace

int main() {
  test_reference_is_strictly_pinned_and_bounded();
  test_locked_bytes_wipe_inputs_and_are_move_only();
  test_provider_boundary_and_material_metadata();
  test_missing_denied_and_expired_material_fail_closed();
  test_timestamp_ordering_and_bounded_lifetime();
  test_signer_validation_mismatch_revokes_existing_leases();
  test_refresh_retains_last_known_good_only_before_boundary();
  test_denial_never_uses_last_known_good();
  test_refresh_atomically_publishes_complete_generations();
  test_explicit_drain_is_terminal_and_revokes_leases();
  test_failures_and_streams_are_stably_redacted();
}
