#include "account_lease.hpp"
#include "backpressure.hpp"
#include "command_router.hpp"
#include "engine.hpp"
#include "evm_signer.hpp"
#include "hyperliquid.hpp"
#include "hyperliquid_ws.hpp"
#include "startup_lifecycle.hpp"
#include "signed_action.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <openssl/sha.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <expected>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <span>
#include <vector>

namespace {
std::atomic<std::size_t> g_allocations{0};

[[nodiscard]] void* tracked_allocate(std::size_t size) {
  if (void* memory = std::malloc(size == 0U ? 1U : size)) {
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* tracked_aligned_allocate(std::size_t size,
                                             std::size_t alignment) {
  const auto requested = size == 0U ? 1U : size;
  const auto remainder = requested % alignment;
  if (remainder != 0U &&
      requested > std::numeric_limits<std::size_t>::max() -
                      (alignment - remainder)) {
    throw std::bad_alloc{};
  }
  const auto padded = remainder == 0U
                          ? requested
                          : requested + (alignment - remainder);
  if (void* memory = std::aligned_alloc(alignment, padded)) {
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}
}  // namespace

void* operator new(std::size_t size) { return tracked_allocate(size); }
void* operator new[](std::size_t size) { return tracked_allocate(size); }

void* operator new(std::size_t size, std::align_val_t alignment) {
  return tracked_aligned_allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return tracked_aligned_allocate(size, static_cast<std::size_t>(alignment));
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new[](size);
  } catch (...) {
    return nullptr;
  }
}
void* operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size, alignment);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
  try {
    return ::operator new[](size, alignment);
  } catch (...) {
    return nullptr;
  }
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::size_t,
                       std::align_val_t) noexcept {
  std::free(memory);
}
void operator delete(void* memory, const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete(void* memory, std::align_val_t,
                     const std::nothrow_t&) noexcept {
  std::free(memory);
}
void operator delete[](void* memory, std::align_val_t,
                       const std::nothrow_t&) noexcept {
  std::free(memory);
}

namespace {
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;

constexpr central::ClientId kClientId = 1U;
constexpr std::string_view kPingRequest = R"({"op":"ping"})";
constexpr std::string_view kPrivateRequest = R"({"op":"private"})";
constexpr std::string_view kPingResponse = R"({"ok":true,"event":"pong"})";
constexpr std::string_view kOrderCommand =
    R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})";
constexpr std::string_view kDummyAction =
    R"({"type":"dummy","num":100000000000})";
// Public deterministic fixture key used by the signer contract tests. It is not
// a credential and must never be used to fund or identify an account.
constexpr std::string_view kFixturePrivateKey =
    "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr std::size_t kDefaultMessages = 100'000U;
constexpr std::size_t kMaximumMessages = 1'000'000U;

[[nodiscard]] central::AuthenticatedConnection authentication() {
  auto principal = central::PrincipalId::parse("benchmark/client");
  if (!principal.has_value()) std::abort();
  const auto authenticated_at =
      std::chrono::system_clock::time_point{std::chrono::seconds{100}};
  return {kClientId, std::move(*principal), central::AuthMethod::bearer,
          "benchmark-credential", authenticated_at,
          authenticated_at + std::chrono::hours{1}, true};
}

[[nodiscard]] hyperliquid::PersistedOrderOutcome accepted_outcome() {
  auto principal = central::PrincipalId::parse("benchmark/client");
  if (!principal.has_value()) std::abort();
  return {
      {
          hyperliquid::CanonicalOrderOutcome::accepted,
          hyperliquid::OutcomeSource::exchange_response,
          hyperliquid::OutcomeFailureCategory::none,
          hyperliquid::OutcomeReason::acknowledged,
          {std::move(*principal), "benchmark-request", "benchmark-order", {},
           1U},
          {},
          {},
          hyperliquid::SubmissionPhase::awaiting_reply,
          false,
          false,
          false,
      },
      1U,
      {},
  };
}

class BenchmarkLeaseClock final : public hyperliquid::runtime::LeaseClock {
 public:
  [[nodiscard]] hyperliquid::runtime::LeaseTime now() const noexcept override {
    return {};
  }
};

class BenchmarkEpochLedger final : public hyperliquid::DurableEpochLedger {
 public:
  explicit BenchmarkEpochLedger(hyperliquid::AccountBinding binding)
      : binding_(std::move(binding)) {}

  hyperliquid::StoreResult<std::uint64_t> advance_epoch(
      const hyperliquid::AccountBinding& binding,
      std::optional<std::uint64_t> observed) override {
    if (binding != binding_) {
      return std::unexpected(hyperliquid::StoreError{
          hyperliquid::StoreErrorCode::account_mismatch,
          hyperliquid::TransactionBoundary::epoch_install});
    }
    highest_ = std::max(highest_, observed.value_or(0U)) + 1U;
    return highest_;
  }

 private:
  hyperliquid::AccountBinding binding_;
  std::uint64_t highest_{};
};

class BenchmarkLeaseDurability final
    : public hyperliquid::runtime::AccountLeaseDurability {
 public:
  explicit BenchmarkLeaseDurability(hyperliquid::AccountBinding binding)
      : binding_(std::move(binding)) {}

  [[nodiscard]] const hyperliquid::AccountBinding& account_binding()
      const noexcept override {
    return binding_;
  }

  std::expected<central::FenceToken, hyperliquid::runtime::LeaseError>
  install_epoch(const hyperliquid::AccountBinding& binding,
                std::uint64_t epoch,
                hyperliquid::runtime::LeaseTime) override {
    if (binding != binding_) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    current_ = {.fence_epoch = epoch, .fence_counter = 0U};
    grant_.reset();
    return current_;
  }

  std::expected<hyperliquid::runtime::LeaseGrant,
                hyperliquid::runtime::LeaseError>
  acquire(const hyperliquid::AccountBinding& binding,
          hyperliquid::runtime::LeaseHolderId holder,
          hyperliquid::runtime::HostBootId boot, std::uint64_t epoch,
          hyperliquid::runtime::LeaseTime now, std::chrono::milliseconds ttl,
          std::chrono::milliseconds quarantine) override {
    if (binding != binding_) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    if (epoch != current_.fence_epoch) {
      return std::unexpected(hyperliquid::runtime::LeaseError::stale_epoch);
    }
    ++current_.fence_counter;
    grant_ = hyperliquid::runtime::LeaseGrant{
        .account = binding_,
        .holder = holder,
        .host_boot = boot,
        .token = current_,
        .lease_generation = 1U,
        .acquired_at = now,
        .renewed_at = now,
        .expires_at = now + ttl,
        .takeover_not_before = now + ttl + quarantine};
    return *grant_;
  }

  std::expected<hyperliquid::runtime::LeaseGrant,
                hyperliquid::runtime::LeaseError>
  renew(const hyperliquid::runtime::LeaseGrant& expected,
        hyperliquid::runtime::LeaseTime now,
        std::chrono::milliseconds ttl) override {
    if (!grant_ || expected.token != grant_->token) {
      return std::unexpected(hyperliquid::runtime::LeaseError::stale_fence);
    }
    grant_->renewed_at = now;
    grant_->expires_at = now + ttl;
    return *grant_;
  }

  std::expected<void, hyperliquid::runtime::LeaseError> release(
      const hyperliquid::runtime::LeaseGrant& expected,
      hyperliquid::runtime::LeaseTime,
      hyperliquid::runtime::LeaseReleaseReason reason) override {
    if (!grant_ || expected.token != grant_->token) {
      return std::unexpected(hyperliquid::runtime::LeaseError::stale_fence);
    }
    released_ = reason;
    return {};
  }

  std::expected<hyperliquid::runtime::LeaseStatus,
                hyperliquid::runtime::LeaseError>
  inspect(const hyperliquid::AccountBinding& binding) const override {
    if (binding != binding_) {
      return std::unexpected(
          hyperliquid::runtime::LeaseError::account_mismatch);
    }
    return hyperliquid::runtime::LeaseStatus{
        .grant = grant_,
        .release_reason = released_,
        .current_fence = current_};
  }

 private:
  hyperliquid::AccountBinding binding_;
  central::FenceToken current_{};
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
  std::optional<hyperliquid::runtime::LeaseReleaseReason> released_;
};

class BenchmarkLifecycleClock final : public central::LifecycleClock {
 public:
  [[nodiscard]] std::chrono::steady_clock::time_point now()
      const noexcept override {
    return {};
  }
};

class BenchmarkScheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point,
      std::function<void()>) override {
    return next_++;
  }
  void cancel(central::ScheduledTaskId) noexcept override {}

 private:
  central::ScheduledTaskId next_{1U};
};

class BenchmarkJitter final : public central::JitterSource {
 public:
  [[nodiscard]] double next() override { return 0.0; }
};

class BenchmarkServingLifecycle final {
 public:
  BenchmarkServingLifecycle(std::uint64_t generation,
                            central::FenceToken fence)
      : generation_(generation),
        coordinator_("benchmark-account", generation, clock_, scheduler_,
                     jitter_) {
    coordinator_.start();
    apply(central::DependencyEvent::Kind::configuration_validated);
    apply(central::DependencyEvent::Kind::signer_validated);
    apply(central::DependencyEvent::Kind::authentication_validated);
    apply(central::DependencyEvent::Kind::secret_validated);
    apply(central::DependencyEvent::Kind::store_opened);
    apply(central::DependencyEvent::Kind::audit_validated);
    apply(central::DependencyEvent::Kind::writer_lock_acquired);
    apply(central::DependencyEvent::Kind::writer_lease_acquired, 1U, fence);
    apply(central::DependencyEvent::Kind::private_egress_enabled);
    apply(central::DependencyEvent::Kind::upstream_connected, 1U, std::nullopt,
          1U);
    apply(central::DependencyEvent::Kind::recovery_scan_completed, 1U);
    apply(central::DependencyEvent::Kind::projection_current, 1U);
    apply(central::DependencyEvent::Kind::risk_validated, 1U);
    apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1U);
    apply(central::DependencyEvent::Kind::snapshot_committed, 1U, std::nullopt,
          std::nullopt, 1U);
    if (!coordinator_.snapshot().ready) std::abort();
  }

  central::LifecycleWriteGate& gate() noexcept {
    return coordinator_.write_gate();
  }

 private:
  void apply(
      central::DependencyEvent::Kind kind,
      std::uint64_t dependency_generation = 0U,
      std::optional<central::FenceToken> fence = std::nullopt,
      std::optional<std::uint64_t> transport = std::nullopt,
      std::optional<std::uint64_t> snapshot = std::nullopt) {
    const auto current = coordinator_.snapshot();
    central::DependencyEvent event{
        .kind = kind,
        .lifecycle_generation = generation_,
        .dependency_generation = dependency_generation};
    event.fence_token =
        fence ? fence
              : (current.guards.fence_token == central::FenceToken{}
                     ? std::nullopt
                     : std::optional{current.guards.fence_token});
    event.transport_generation =
        transport ? transport
                  : (current.guards.transport_generation == 0U
                         ? std::nullopt
                         : std::optional{current.guards.transport_generation});
    event.snapshot_generation =
        snapshot ? snapshot
                 : (current.guards.snapshot_generation == 0U
                        ? std::nullopt
                        : std::optional{current.guards.snapshot_generation});
    if (coordinator_.on_event(event) != central::EventDisposition::applied) {
      std::abort();
    }
  }

  std::uint64_t generation_;
  BenchmarkLifecycleClock clock_;
  BenchmarkScheduler scheduler_;
  BenchmarkJitter jitter_;
  central::StartupCoordinator coordinator_;
};

class BenchmarkTokenFactory : public hyperliquid::DurableOrderStore {
 public:
  static hyperliquid::SubmissionToken make(
      hyperliquid::AccountBinding account, hyperliquid::RequestKey request,
      central::FenceToken fence) {
    return mint_submission_token(std::move(account), std::move(request), 1U,
                                 fence);
  }
};

struct BenchmarkSubmissionProofs {
  central::LifecycleWritePermit lifecycle;
  hyperliquid::runtime::FencedSubmissionPermit fenced;
  hyperliquid::SubmissionToken token;
};

class BenchmarkProofFixture final {
 public:
  static constexpr std::uint64_t lifecycle_generation = 7U;

  BenchmarkProofFixture()
      : binding_(account_binding()),
        durability_(binding_),
        ledger_(binding_),
        leases_(durability_, ledger_, lease_clock_),
        fence_(leases_) {
    const auto installed = leases_.prepare_epoch(std::nullopt);
    if (!installed.has_value()) std::abort();
    hyperliquid::runtime::LeaseHolderId holder;
    holder.bytes.fill(std::byte{0x11});
    hyperliquid::runtime::HostBootId boot;
    boot.bytes.fill(std::byte{0x22});
    auto acquired =
        leases_.acquire(holder, boot, std::chrono::seconds{60},
                        std::chrono::milliseconds{0});
    if (!acquired.has_value()) std::abort();
    grant_.emplace(std::move(*acquired));
    lifecycle_.emplace(lifecycle_generation, grant_->token);
  }

  central::LifecycleWriteGate& lifecycle_gate() noexcept {
    return lifecycle_->gate();
  }
  hyperliquid::runtime::SubmissionFence& submission_fence() noexcept {
    return fence_;
  }

  BenchmarkSubmissionProofs issue(
      const hyperliquid::SubmissionContext& context) {
    auto request_id =
        hyperliquid::RequestId::parse(context.correlation.request_id);
    auto reservation = hyperliquid::RiskReservationId::parse(
        "risk-" + context.correlation.request_id);
    if (!request_id.has_value() || !reservation.has_value()) std::abort();
    hyperliquid::RequestKey request{
        .principal_id = context.correlation.principal_id,
        .request_id = std::move(*request_id)};
    auto lifecycle = lifecycle_->gate().try_acquire();
    auto fenced =
        fence_.issue(*grant_, lifecycle_generation, request,
                     std::move(*reservation), std::chrono::milliseconds{1});
    if (!lifecycle.has_value() || !fenced.has_value()) std::abort();
    auto token = BenchmarkTokenFactory::make(binding_, std::move(request),
                                             grant_->token);
    return {std::move(*lifecycle), std::move(*fenced), std::move(token)};
  }

 private:
  static hyperliquid::AccountBinding account_binding() {
    auto network = hyperliquid::NetworkId::parse("testnet");
    if (!network.has_value()) std::abort();
    constexpr std::string_view account = "benchmark-account";
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(account.data()),
           account.size(), digest.data());
    hyperliquid::Sha256Digest::Bytes fingerprint{};
    std::ranges::transform(digest, fingerprint.begin(),
                           [](unsigned char value) {
                             return static_cast<std::byte>(value);
                           });
    return {std::move(*network),
            hyperliquid::Sha256Digest{std::move(fingerprint)}};
  }

  hyperliquid::AccountBinding binding_;
  BenchmarkLeaseClock lease_clock_;
  BenchmarkLeaseDurability durability_;
  BenchmarkEpochLedger ledger_;
  hyperliquid::runtime::AccountLeaseStore leases_;
  hyperliquid::runtime::SubmissionFence fence_;
  std::optional<hyperliquid::runtime::LeaseGrant> grant_;
  std::optional<BenchmarkServingLifecycle> lifecycle_;
};

hyperliquid::SubmissionContext benchmark_submission_context(
    std::uint64_t request_number) {
  auto principal = central::PrincipalId::parse("benchmark/client");
  auto quantity = hyperliquid::parse_decimal_quantity("1");
  if (!principal.has_value() || !quantity.has_value()) std::abort();
  return {
      .correlation =
          {
              .principal_id = std::move(*principal),
              .request_id = "request-" + std::to_string(request_number),
              .client_order_id = "order-" + std::to_string(request_number),
              .exchange_order_id = std::nullopt,
              .transport_id = 0U,
          },
      .kind = hyperliquid::OrderGatewayEventKind::placement,
      .phase = hyperliquid::SubmissionPhase::reserved,
      .requested_quantities = {.quantity = std::move(*quantity)},
      .last_exchange_sequence = std::nullopt,
      .last_committed_outcome = std::nullopt,
  };
}

struct Measurement {
  std::size_t messages{};
  double elapsed_seconds{};
  double throughput{};
  std::uint64_t p50{};
  std::uint64_t p95{};
  std::uint64_t p99{};
  std::size_t allocations{};
  bool valid{};
};

struct SinkState {
  std::string_view expected;
  std::size_t responses{0U};
  bool valid{true};
};

struct ResponseSink {
  SinkState* state{};

  void operator()(central::ClientId id, std::string_view response) const noexcept {
    if (id != kClientId || response != state->expected) state->valid = false;
    ++state->responses;
  }
};

[[nodiscard]] std::size_t parse_message_count(int argc, char** argv) {
  if (argc == 1) return kDefaultMessages;
  if (argc != 2) return 0U;

  const std::string_view value(argv[1]);
  std::size_t messages = 0U;
  const auto [end, error] = std::from_chars(
      value.data(), value.data() + value.size(), messages);
  if (error != std::errc{} || end != value.data() + value.size() ||
      messages == 0U || messages > kMaximumMessages) {
    return 0U;
  }
  return messages;
}

[[nodiscard]] std::uint64_t percentile(
    const std::vector<std::uint64_t>& sorted, std::size_t numerator) {
  const auto rank = (sorted.size() * numerator + 99U) / 100U;
  return sorted[rank == 0U ? 0U : rank - 1U];
}

template <typename Operation>
[[nodiscard]] Measurement measure(std::size_t messages, Operation&& operation) {
  std::vector<std::uint64_t> latencies(messages);
  bool valid = true;

  g_allocations.store(0U, std::memory_order_relaxed);
  const auto run_start = Clock::now();
  for (std::size_t index = 0U; index < messages; ++index) {
    const auto operation_start = Clock::now();
    bool operation_valid = false;
    try {
      operation_valid = operation(index);
    } catch (...) {
      operation_valid = false;
    }
    const auto operation_end = Clock::now();
    latencies[index] = static_cast<std::uint64_t>(
        std::chrono::duration_cast<Nanoseconds>(operation_end - operation_start)
            .count());
    valid = operation_valid && valid;
  }
  const auto run_end = Clock::now();
  const auto allocations = g_allocations.load(std::memory_order_relaxed);

  std::sort(latencies.begin(), latencies.end());
  const double elapsed_seconds =
      std::chrono::duration<double>(run_end - run_start).count();
  const double throughput = elapsed_seconds > 0.0
                                ? static_cast<double>(messages) / elapsed_seconds
                                : 0.0;
  return Measurement{messages,
                     elapsed_seconds,
                     throughput,
                     percentile(latencies, 50U),
                     percentile(latencies, 95U),
                     percentile(latencies, 99U),
                     allocations,
                     valid};
}

[[nodiscard]] central::EngineConfig engine_config(std::size_t messages) {
  central::EngineConfig config;
  config.messages_per_second = 1.0e12;
  config.burst = static_cast<double>(messages + 1U);
  return config;
}

[[nodiscard]] Measurement benchmark_authenticated_control_delivery(
    std::size_t messages) {
  SinkState state{kPingResponse};
  central::Engine<ResponseSink> engine(engine_config(messages));
  engine.attach(authentication(), ResponseSink{&state});

  auto measurement = measure(messages, [&](std::size_t) {
    const auto before = state.responses;
    engine.receive(kClientId, kPingRequest);
    return state.valid && state.responses == before + 1U;
  });
  measurement.valid = measurement.valid && state.responses == messages;
  engine.detach(kClientId);
  return measurement;
}

[[nodiscard]] Measurement benchmark_strict_command_parsing(
    std::size_t messages) {
  hyperliquid::CommandRouter router;
  return measure(messages, [&](std::size_t) {
    const auto routed = router.parse(kOrderCommand);
    return routed.has_value() &&
           routed->kind == hyperliquid::RoutedCommand::Kind::place_order &&
           routed->order() != nullptr && routed->order()->asset == 3 &&
           routed->order()->is_buy && routed->order()->price == "100.5" &&
           routed->order()->size == "2" &&
           routed->response == R"({"ok":true,"command":"place_order"})";
  });
}

[[nodiscard]] Measurement benchmark_signing_and_construction(
    std::size_t messages) {
  hyperliquid::Secp256k1ActionSigner signer(
      kFixturePrivateKey, hyperliquid::Secp256k1Network::mainnet);
  return measure(messages, [&](std::size_t index) {
    const auto nonce = static_cast<std::uint64_t>(index);
    const hyperliquid::SigningRequest request{kDummyAction, nonce,
                                               std::nullopt, std::nullopt};
    auto signature = signer.sign(request);
    if (!signature.has_value()) return false;
    auto action = hyperliquid::SignedAction::create(
        std::string(kDummyAction), nonce, std::move(*signature));
    return action.has_value() && action->nonce() == nonce &&
           action->action_json() == kDummyAction &&
           action->signature_json().find(R"("r":"0x)") !=
               std::string_view::npos;
  });
}

[[nodiscard]] Measurement benchmark_backpressure(std::size_t messages) {
  central::BackpressureController controller(
      1.0e12, static_cast<double>(messages + 1U), 1.0e12,
      static_cast<double>(messages + 1U), messages + 1U);
  return measure(messages, [&](std::size_t) {
    const auto admitted = controller.admit(kClientId);
    const bool released = admitted == central::AdmissionResult::accepted &&
                          controller.release();
    return released && controller.pending_size() == 0U;
  });
}

[[nodiscard]] Measurement benchmark_async_callback_delivery(
    std::size_t messages) {
  boost::asio::io_context io;
  const std::string private_response =
      serialize_client_outcome(accepted_outcome());
  SinkState state{private_response};
  std::size_t handler_calls = 0U;
  auto config = engine_config(messages + 1U);
  config.private_async_handler =
      [&](const central::AuthenticatedConnection& authenticated,
          std::string_view request,
          central::EngineConfig::PrivateCompletion completion) {
        ++handler_calls;
        if (authenticated.connection_id != kClientId ||
            request != kPrivateRequest) {
          state.valid = false;
        }
        boost::asio::post(
            io, [completion = std::move(completion)]() mutable {
              completion(accepted_outcome());
            });
      };
  central::Engine<ResponseSink> engine(std::move(config));
  engine.attach(authentication(), ResponseSink{&state});

  auto measurement = measure(messages, [&](std::size_t) {
    const auto responses_before = state.responses;
    const auto handlers_before = handler_calls;
    io.restart();
    engine.receive(kClientId, kPrivateRequest);
    const bool deferred =
        state.responses == responses_before &&
        handler_calls == handlers_before + 1U;
    const auto driven = io.run_one();
    const auto extra = io.poll_one();
    return deferred && driven == 1U && extra == 0U && state.valid &&
           state.responses == responses_before + 1U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.responses == messages && handler_calls == messages;
  engine.detach(kClientId);
  return measurement;
}

struct WebSocketFixtureState {
  std::uint64_t expected_id{0U};
  std::size_t writes{0U};
  std::size_t callbacks{0U};
  bool valid{true};
};

[[nodiscard]] std::string_view response_for_id(
    std::uint64_t id, std::array<char, 64U>& storage) {
  constexpr std::string_view prefix = R"({"id":)";
  constexpr std::string_view suffix = R"(,"status":"ok"})";
  char* output = std::copy(prefix.begin(), prefix.end(), storage.data());
  const auto [number_end, error] =
      std::to_chars(output, storage.data() + storage.size(), id);
  if (error != std::errc{}) return {};
  output = std::copy(suffix.begin(), suffix.end(), number_end);
  return {storage.data(), static_cast<std::size_t>(output - storage.data())};
}

[[nodiscard]] bool envelope_has_id(std::string_view envelope,
                                   std::uint64_t id) {
  std::array<char, 64U> storage{};
  constexpr std::string_view prefix = R"({"method":"post","id":)";
  char* output = std::copy(prefix.begin(), prefix.end(), storage.data());
  const auto [number_end, error] =
      std::to_chars(output, storage.data() + storage.size(), id);
  if (error != std::errc{} || number_end == storage.data() + storage.size()) {
    return false;
  }
  *number_end = ',';
  const std::string_view expected(
      storage.data(), static_cast<std::size_t>(number_end + 1 - storage.data()));
  return envelope.starts_with(expected);
}

[[nodiscard]] Measurement benchmark_websocket_envelope_dispatch(
    std::size_t messages) {
  boost::asio::io_context io;
  WebSocketFixtureState state;
  BenchmarkProofFixture proofs;
  constexpr std::size_t kGatewayBatchSize = 1'024U;
  const auto make_gateway = [&](std::uint64_t first_request_id) {
    hyperliquid::WebSocketConfig config;
    config.max_pending_requests = messages + 1U;
    config.max_tombstones = kGatewayBatchSize;
    config.first_request_id = first_request_id;
    config.automatic_reconnect = false;
    config.write_observer = [&state](std::uint64_t id,
                                     std::string_view envelope) {
      ++state.writes;
      if (id != state.expected_id || !envelope_has_id(envelope, id) ||
          envelope.find(kDummyAction) == std::string_view::npos ||
          envelope.find(R"("signature":"benchmark-signature")") ==
              std::string_view::npos) {
        state.valid = false;
      }
    };
    return std::make_unique<hyperliquid::HyperliquidWebSocketGateway>(
        io, proofs.lifecycle_gate(), proofs.submission_fence(),
        std::move(config));
  };
  auto gateway = make_gateway(700U);
  const auto callback = [&state](hyperliquid::NormalizedOrderOutcome outcome) {
    ++state.callbacks;
    if (outcome.outcome !=
        hyperliquid::CanonicalOrderOutcome::accepted) {
      state.valid = false;
    }
  };

  auto measurement = measure(messages, [&](std::size_t index) {
    if (index != 0U && index % kGatewayBatchSize == 0U) {
      gateway->close();
      gateway = make_gateway(700U + static_cast<std::uint64_t>(index));
    }
    state.expected_id = 700U + static_cast<std::uint64_t>(index);
    const auto writes_before = state.writes;
    const auto callbacks_before = state.callbacks;
    io.restart();
    auto context = benchmark_submission_context(
        static_cast<std::uint64_t>(index) + 1U);
    auto submission_proofs = proofs.issue(context);
    gateway->submit(
        std::string(kDummyAction), "benchmark-signature", std::move(context),
        std::move(submission_proofs.lifecycle),
        std::move(submission_proofs.fenced),
        std::move(submission_proofs.token), callback);
    const bool queued =
        state.writes == writes_before && state.callbacks == callbacks_before;
    const auto dispatched = io.run_one();
    const bool written =
        dispatched == 1U && state.writes == writes_before + 1U &&
        state.callbacks == callbacks_before;

    std::array<char, 64U> response{};
    const auto handled =
        hyperliquid::WebSocketResponseParserTestHarness::ingest(
            *gateway, response_for_id(state.expected_id, response));
    const auto drained = io.poll();
    return queued && written && state.valid && drained == 1U &&
           handled.status == hyperliquid::WebSocketResponseStatus::delivered &&
           handled.id == state.expected_id && handled.normalized.has_value() &&
           handled.normalized->outcome ==
               hyperliquid::CanonicalOrderOutcome::accepted &&
           state.callbacks == callbacks_before + 1U &&
           gateway->pending_size() == 0U &&
           gateway->pending_write_size() == 0U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.writes == messages &&
                      state.callbacks == messages &&
                      gateway->pending_size() == 0U &&
                      gateway->pending_write_size() == 0U;
  return measurement;
}

[[nodiscard]] Measurement benchmark_control_message_allocations(
    std::size_t messages) {
  SinkState state{kPingResponse};
  central::Engine<ResponseSink> engine(engine_config(messages + 1U));
  engine.attach(authentication(), ResponseSink{&state});

  auto measurement = measure(messages, [&](std::size_t) {
    const auto before = state.responses;
    engine.receive(kClientId, kPingRequest);
    return state.valid && state.responses == before + 1U;
  });
  measurement.valid = measurement.valid && state.valid &&
                      state.responses == messages;
  engine.detach(kClientId);
  return measurement;
}

[[nodiscard]] Measurement benchmark_private_order_allocations(
    std::size_t messages) {
  hyperliquid::CommandRouter router;
  hyperliquid::Secp256k1ActionSigner signer(
      kFixturePrivateKey, hyperliquid::Secp256k1Network::mainnet);
  return measure(messages, [&](std::size_t index) {
    const auto routed = router.parse(kOrderCommand);
    if (!routed.has_value() || routed->order() == nullptr) return false;

    std::string payload;
    if (hyperliquid::order_payload(*routed->order(), payload).has_value()) {
      return false;
    }
    const auto nonce = static_cast<std::uint64_t>(index);
    const hyperliquid::SigningRequest signing_request{
        payload, nonce, std::nullopt, std::nullopt};
    auto signature = signer.sign(signing_request);
    if (!signature.has_value()) return false;
    auto action = hyperliquid::SignedAction::create(
        std::move(payload), nonce, std::move(*signature));
    if (!action.has_value()) return false;
    const auto websocket = action->serialize_websocket(nonce + 1U);
    return action->action_json().find(R"("action":"order")") !=
               std::string_view::npos &&
           websocket.starts_with(R"({"method":"post","id":)") &&
           websocket.find(R"("action":"order")") != std::string::npos;
  });
}

void print_measurement(std::string_view scenario,
                       const Measurement& measurement) {
  std::cout << "scenario=" << scenario
            << " total_messages=" << measurement.messages
            << " latency_p50_ns=" << measurement.p50
            << " latency_p95_ns=" << measurement.p95
            << " latency_p99_ns=" << measurement.p99
            << " allocations_total=" << measurement.allocations
            << " allocations_per_operation="
            << static_cast<double>(measurement.allocations) /
                   static_cast<double>(measurement.messages)
            << " elapsed_seconds=" << measurement.elapsed_seconds
            << " throughput_operations_per_second=" << measurement.throughput
            << " valid=" << (measurement.valid ? 1 : 0) << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  const auto messages = parse_message_count(argc, argv);
  if (messages == 0U) {
    std::cerr << "usage: engine-benchmark [messages (1-1000000)]\n";
    return 2;
  }

  bool valid = true;
  const auto run = [&](std::string_view scenario, auto benchmark) {
    const auto measurement = benchmark(messages);
    print_measurement(scenario, measurement);
    valid = measurement.valid && valid;
  };

  run("authenticated_control_delivery",
      benchmark_authenticated_control_delivery);
  run("strict_command_parsing", benchmark_strict_command_parsing);
  run("secp256k1_signing_action_construction",
      benchmark_signing_and_construction);
  run("backpressure_admission_release", benchmark_backpressure);
  run("asynchronous_callback_delivery", benchmark_async_callback_delivery);
  run("websocket_envelope_write_dispatch_response",
      benchmark_websocket_envelope_dispatch);
  run("allocation_control_message", benchmark_control_message_allocations);
  run("allocation_private_order", benchmark_private_order_allocations);
  return valid ? 0 : 1;
}
