#include "runtime_wiring.hpp"
#include <iostream>

#include "account_state.hpp"
#include "action_hash.hpp"
#include "client_outcome_serializer.hpp"
#include "command_router.hpp"
#include "runtime_listener.hpp"
#include "audit.hpp"
#include "client_auth.hpp"
#include "client_queries.hpp"
#include "evm_signer.hpp"
#include "risk_config.hpp"
#include "metrics.hpp"
#include "risk_state.hpp"
#include "secret_provider.hpp"
#include "signed_action.hpp"
#include "sqlite_order_store.hpp"
#include "startup_recovery.hpp"

#include <boost/asio/ssl/context.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <nlohmann/json.hpp>
#include <openssl/sha.h>

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <expected>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace hyperliquid::runtime_wiring {

central::BackpressureConfig make_backpressure_config(
    const runtime::Config& config) noexcept {
  return {.global_rate = config.rate_limit,
          .global_burst = config.rate_burst,
          .account_rate = config.rate_limit,
          .account_burst = config.rate_burst,
          .max_pending = config.max_queue_depth};
}

central::EngineConfig make_engine_admission_config(
    const runtime::Config& config) {
  central::EngineConfig result;
  result.messages_per_second = config.rate_limit;
  result.burst = config.rate_burst;
  return result;
}

HttpConfig make_http_config(const runtime::Config& config) {
  HttpConfig result;
  result.network = config.network == runtime::Network::mainnet
                       ? Network::mainnet
                       : Network::testnet;
  constexpr std::string_view suffix{"/exchange"};
  if (config.endpoints.exchange.ends_with(suffix)) {
    result.base_url = config.endpoints.exchange.substr(
        0U, config.endpoints.exchange.size() - suffix.size());
  }
  result.timeout = config.request_timeout;
  return result;
}

WebSocketConfig make_websocket_config(const runtime::Config& config) {
  WebSocketConfig result;
  result.endpoint = {config.endpoint_host, config.endpoint_port,
                     config.endpoint_target};
  result.max_pending_requests = config.max_queue_depth;
  result.automatic_reconnect = true;
  result.max_reconnect_attempts = config.max_reconnect_attempts;
  result.reconnect_initial_backoff = config.reconnect_initial_backoff;
  result.reconnect_max_backoff = config.reconnect_max_backoff;
  result.request_timeout = config.request_timeout;
  return result;
}

central::HealthHttpProviders make_health_http_providers(
    central::HealthState& health,
    central::HealthJsonProvider metrics_json) {
  struct ResponseCache final {
    explicit ResponseCache(central::HealthState& state) : health(state) {}

    int capture(central::HealthRoute route) {
      auto response = health.response(route);
      const int status = response.status;
      std::lock_guard lock{mutex};
      slot(route) = std::move(response);
      return status;
    }

    std::string body(central::HealthRoute route) {
      std::optional<central::HealthResponse> response;
      {
        std::lock_guard lock{mutex};
        response = std::move(slot(route));
        slot(route).reset();
      }
      if (!response) response = health.response(route);
      return std::move(response->body);
    }

    std::optional<central::HealthResponse>& slot(central::HealthRoute route) {
      return route == central::HealthRoute::live ? live : ready;
    }

    central::HealthState& health;
    std::mutex mutex;
    std::optional<central::HealthResponse> live;
    std::optional<central::HealthResponse> ready;
  };

  auto cache = std::make_shared<ResponseCache>(health);
  return central::HealthHttpProviders{
      .live_json = [cache] { return cache->body(central::HealthRoute::live); },
      .ready_json =
          [cache] { return cache->body(central::HealthRoute::ready); },
      .metrics_json = std::move(metrics_json),
      .lifecycle_status =
          [cache](std::string_view route) {
            const auto selected = route.find("ready") != std::string_view::npos
                                      ? central::HealthRoute::ready
                                      : central::HealthRoute::live;
            return cache->capture(selected);
          },
      .live_status = {},
      .ready_status = {},
  };
}

namespace {

[[nodiscard]] NormalizedOrderOutcome rejection(
    const SubmissionContext& context, OutcomeFailureCategory category,
    OutcomeReason reason, bool retryable) {
  auto correlation = context.correlation;
  correlation.transport_id = 0U;
  correlation.exchange_order_id.reset();
  return {.outcome = CanonicalOrderOutcome::rejected,
          .source = OutcomeSource::local_pre_submit,
          .failure_category = category,
          .reason = reason,
          .correlation = std::move(correlation),
          .quantities = {},
          .exchange_sequence = std::nullopt,
          .submission_phase = SubmissionPhase::reserved,
          .retryable = retryable,
          .reconciliation_required = false,
          .simulated = false};
}

[[nodiscard]] bool bound_identity(const CanonicalPrivateOrder& order) {
  const auto& principal = order.authenticated.principal_id;
  return order.authenticated.can_submit_orders &&
         order.reservation.request.principal_id == principal &&
         order.reservation.client_order.principal_id == principal &&
         order.risk_context.principal_id == principal &&
         order.submission_context.correlation.principal_id == principal &&
         order.risk_context.request_id == order.reservation.request.request_id &&
         order.risk_context.client_order_id ==
             order.reservation.client_order.client_order_id &&
         order.submission_context.correlation.request_id ==
             order.reservation.request.request_id.value() &&
         order.submission_context.correlation.client_order_id ==
             order.reservation.client_order.client_order_id.value();
}

[[nodiscard]] PrivateOrderFailure reserve_error(ReserveCode code) noexcept {
  switch (code) {
    case ReserveCode::in_progress:
      return PrivateOrderFailure::request_in_progress;
    case ReserveCode::uncertain:
      return PrivateOrderFailure::transport_disconnected;
    case ReserveCode::store_unavailable:
      return PrivateOrderFailure::durable_store_unavailable;
    case ReserveCode::idempotency_conflict:
    case ReserveCode::client_order_exists:
    case ReserveCode::ownership_conflict:
    case ReserveCode::cancel_target_missing:
    case ReserveCode::invalid_identifier:
      return PrivateOrderFailure::idempotency_conflict;
    case ReserveCode::reserved:
    case ReserveCode::replay:
      return PrivateOrderFailure::none;
  }
  return PrivateOrderFailure::durable_store_unavailable;
}

struct Work final {
  Work(CanonicalPrivateOrder supplied,
       SerializedPrivateOrderOrchestrator::Completion supplied_completion)
      : order(std::move(supplied)),
        completion(std::move(supplied_completion)) {}

  CanonicalPrivateOrder order;
  SerializedPrivateOrderOrchestrator::Completion completion;
  central::FenceToken fence{};
  std::optional<RiskReservationId> reservation;
  std::unique_ptr<SubmissionAuthority> authority;
  std::optional<PreparedOrderAction> action;
  std::optional<NormalizedOrderOutcome> normalized;
  std::size_t durability_attempts{};
  std::atomic_bool completed{false};
};

class RuntimeClock final : public runtime::LeaseClock,
                           public central::LifecycleClock {
 public:
  [[nodiscard]] runtime::LeaseTime now() const noexcept override {
    return std::chrono::steady_clock::now();
  }
};

class AsioRetryScheduler final : public central::RetryScheduler {
 public:
  explicit AsioRetryScheduler(boost::asio::io_context& io)
      : io_(io), state_(std::make_shared<State>()) {}

  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point when,
      std::function<void()> callback) override {
    auto timer = std::make_shared<boost::asio::steady_timer>(io_, when);
    central::ScheduledTaskId id{};
    {
      std::lock_guard lock{state_->mutex};
      id = state_->next_id++;
      state_->timers.emplace(id, timer);
    }
    auto state = state_;
    timer->async_wait([state, id, timer, callback = std::move(callback)](
                          const boost::system::error_code& error) mutable {
      {
        std::lock_guard lock{state->mutex};
        state->timers.erase(id);
      }
      if (!error && callback) callback();
    });
    return id;
  }

  void cancel(central::ScheduledTaskId id) noexcept override {
    std::shared_ptr<boost::asio::steady_timer> timer;
    {
      std::lock_guard lock{state_->mutex};
      if (const auto found = state_->timers.find(id);
          found != state_->timers.end()) {
        timer = std::move(found->second);
        state_->timers.erase(found);
      }
    }
    if (timer) {
      try {
        timer->cancel();
      } catch (...) {
      }
    }
  }

 private:
  struct State final {
    std::mutex mutex;
    central::ScheduledTaskId next_id{1U};
    std::map<central::ScheduledTaskId,
             std::shared_ptr<boost::asio::steady_timer>>
        timers;
  };

  boost::asio::io_context& io_;
  std::shared_ptr<State> state_;
};

class ZeroJitter final : public central::JitterSource {
 public:
  [[nodiscard]] double next() override { return 0.0; }
};

[[nodiscard]] std::expected<std::array<std::byte, 16>, RuntimeStartError>
secure_identifier() noexcept {
  std::array<std::byte, 16> bytes{};
  std::size_t offset = 0U;
  while (offset < bytes.size()) {
    const auto count =
        ::getrandom(bytes.data() + offset, bytes.size() - offset, 0);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      return std::unexpected(RuntimeStartError::epoch_or_lease_unavailable);
    }
    offset += static_cast<std::size_t>(count);
  }
  return bytes;
}

[[nodiscard]] std::expected<AccountBinding, RuntimeStartError>
make_account_binding(const runtime::Config& config) {
  auto network = NetworkId::parse(runtime::network_name(config.network));
  if (!network) {
    return std::unexpected(RuntimeStartError::invalid_configuration);
  }
  Sha256Digest::Bytes fingerprint{};
  SHA256(
      reinterpret_cast<const unsigned char*>(config.user.data()),
      config.user.size(),
      reinterpret_cast<unsigned char*>(fingerprint.data()));
  return AccountBinding{std::move(*network), Sha256Digest{fingerprint}};
}

[[nodiscard]] std::string secret_hex(std::span<const std::byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.resize(bytes.size() * 2U);
  for (std::size_t index = 0U; index < bytes.size(); ++index) {
    const auto value = std::to_integer<unsigned char>(bytes[index]);
    result[index * 2U] = digits[value >> 4U];
    result[index * 2U + 1U] = digits[value & 0x0fU];
  }
  return result;
}

struct ConcreteRuntimeResources final {
  explicit ConcreteRuntimeResources(boost::asio::io_context& context)
      : io(context), retry_scheduler(context) {}
  ~ConcreteRuntimeResources() {
    if (health_http) health_http->stop();
  }

  boost::asio::io_context& io;
  RuntimeClock clock;
  AsioRetryScheduler retry_scheduler;
  ZeroJitter jitter;
  runtime::NonceAllocator nonce_allocator;
  std::shared_ptr<HttpTransport> http;
  std::shared_ptr<runtime::startup_recovery::RecoverySnapshotSource>
      snapshot_source;
  central::Metrics metrics;
  std::shared_ptr<central::BackpressureController> backpressure;
  std::unique_ptr<central::HealthState> health;
  std::unique_ptr<central::HealthHttpServer> health_http;
  std::shared_ptr<runtime::SecretProvider> secret_provider;
  std::optional<runtime::SecretRef> secret_reference;
  std::optional<runtime::RefreshingSecret> refreshing_secret;
  std::unique_ptr<Secp256k1ActionSigner> signer;
  std::optional<AccountBinding> account;
  std::optional<persistence::SqlitePersistence> persistence;
  std::unique_ptr<runtime::AuditAppender> audit;
  std::unique_ptr<runtime::AccountLeaseStore> lease_store;
  std::unique_ptr<runtime::SubmissionFence> submission_fence;
  std::optional<runtime::LeaseGrant> lease_grant;
  std::unique_ptr<central::StartupCoordinator> lifecycle;
  std::unique_ptr<risk::RiskPolicyPublisher> risk_policies;
  std::unique_ptr<risk::RuntimeRiskControl> risk_control;
  std::unique_ptr<risk::RiskStateAdapter> risk_state;
  std::unique_ptr<risk::RiskService> risk_service;
  std::unique_ptr<CommittedOrderProjection> projection;
  std::unique_ptr<AccountStateProjection> account_projection;
  std::unique_ptr<HyperliquidWebSocketGateway> gateway;
  std::unique_ptr<runtime::RuntimePrivateListener> listener;
  std::shared_ptr<RuntimePrivateSubmit> private_submit;
};
void schedule_lease_renewal(
    std::weak_ptr<ConcreteRuntimeResources> weak_resources) {
  auto resources = weak_resources.lock();
  if (!resources || !resources->lease_store || !resources->lease_grant) return;
  const auto when = resources->clock.now() +
                    runtime::AccountLeaseStore::renewal_interval;
  resources->retry_scheduler.schedule_at(
      when, [weak_resources] {
        auto resources = weak_resources.lock();
        if (!resources || !resources->lease_store ||
            !resources->lease_grant)
          return;
        auto renewed =
            resources->lease_store->renew(*resources->lease_grant);
        if (!renewed) {
          resources->lease_store->dependency_lost();
          (void)resources->lifecycle->on_event(
              {.kind =
                   central::DependencyEvent::Kind::writer_lease_lost,
               .lifecycle_generation = 1U,
               .dependency_generation = 2U,
               .reason = central::ReadinessReason::writer_lease_lost});
          resources->lease_grant.reset();
          if (resources->listener) resources->listener->stop();
          if (resources->gateway) resources->gateway->close();
          if (resources->health)
            (void)resources->health->publish_lifecycle_snapshot(
                resources->lifecycle->immutable_snapshot());
          return;
        }
        resources->lease_grant = std::move(*renewed);
        schedule_lease_renewal(weak_resources);
      });
}
void schedule_secret_refresh(
    std::weak_ptr<ConcreteRuntimeResources> weak_resources) {
  auto resources = weak_resources.lock();
  if (!resources || !resources->refreshing_secret) return;
  const auto now = std::chrono::system_clock::now();
  const auto snapshot = resources->refreshing_secret->snapshot(now);
  if (snapshot.state == runtime::SecretRefreshState::uninitialized ||
      snapshot.refresh_at == runtime::SecretTime{}) {
    return;
  }
  const auto delay = std::max(std::chrono::system_clock::duration::zero(),
                              snapshot.refresh_at - now);
  resources->retry_scheduler.schedule_at(
      std::chrono::steady_clock::now() + delay, [weak_resources] {
        auto resources = weak_resources.lock();
        if (!resources || !resources->refreshing_secret) return;
        const auto refresh_now = std::chrono::system_clock::now();
        if (resources->refreshing_secret->refresh(refresh_now)) {
          schedule_secret_refresh(weak_resources);
          return;
        }
        if (resources->refreshing_secret->acquire(refresh_now)) {
          resources->retry_scheduler.schedule_at(
              std::chrono::steady_clock::now() + std::chrono::seconds{1},
              [weak_resources] { schedule_secret_refresh(weak_resources); });
          return;
        }
        resources->refreshing_secret->begin_drain();
        (void)resources->lifecycle->on_event(
            {.kind = central::DependencyEvent::Kind::secret_failed,
             .lifecycle_generation = 1U,
             .dependency_generation = 2U,
             .reason = central::ReadinessReason::secret_unavailable});
        if (resources->listener) resources->listener->stop();
        if (resources->gateway) resources->gateway->close();
        if (resources->health)
          (void)resources->health->publish_lifecycle_snapshot(
              resources->lifecycle->immutable_snapshot());
      });
}
[[nodiscard]] bool same_address(std::string_view left,
                                std::string_view right) noexcept {
  const auto strip = [](std::string_view value) {
    if (value.size() == 42U && value[0] == '0' &&
        (value[1] == 'x' || value[1] == 'X')) {
      value.remove_prefix(2U);
    }
    return value;
  };
  left = strip(left);
  right = strip(right);
  if (left.size() != right.size()) return false;
  unsigned char difference = 0U;
  for (std::size_t index = 0U; index < left.size(); ++index) {
    const auto lower = [](unsigned char value) {
      return static_cast<unsigned char>(std::tolower(value));
    };
    difference |= static_cast<unsigned char>(
        lower(static_cast<unsigned char>(left[index])) ^
        lower(static_cast<unsigned char>(right[index])));
  }
  return difference == 0U;
}

[[nodiscard]] std::expected<void, RuntimeStartError>
initialize_secret_identity(ConcreteRuntimeResources& resources,
                           const runtime::Config& config) {
  auto account = make_account_binding(config);
  auto reference = runtime::SecretRef::parse(config.signer_secret_ref);
  auto expected_address = runtime::SignerAddress::parse(config.agent_address);
  if (!account || !reference || !expected_address)
    return std::unexpected(RuntimeStartError::invalid_configuration);
  auto provider = runtime::make_workload_identity_secret_provider(
      runtime::WorkloadSecretProviderConfig{
          .unix_endpoint = config.secret_provider_endpoint,
          .audience = config.workload_identity_audience,
          .request_timeout = config.secret_provider_timeout,
          .max_response_bytes = config.max_response_bytes});
  if (!provider)
    return std::unexpected(RuntimeStartError::secret_unavailable);
  const auto network = config.network == runtime::Network::mainnet
                           ? Secp256k1Network::mainnet
                           : Secp256k1Network::testnet;
  auto refreshing = runtime::RefreshingSecret::create(
      *reference, *provider, std::chrono::seconds{30},
      runtime::SignerValidation{
          .expected_address = *expected_address,
          .derive_address =
              [network](std::span<const std::byte> bytes)
              -> std::expected<runtime::SignerAddress,
                               runtime::SecretError> {
            if (bytes.size() != 32U)
              return std::unexpected(runtime::SecretError{
                  runtime::SecretErrorCode::invalid_material});
            std::string key = secret_hex(bytes);
            try {
              Secp256k1ActionSigner signer{key, network};
              std::fill(key.begin(), key.end(), '\0');
              return runtime::SignerAddress::parse(signer.address());
            } catch (...) {
              std::fill(key.begin(), key.end(), '\0');
              return std::unexpected(runtime::SecretError{
                  runtime::SecretErrorCode::invalid_material});
            }
          }});
  if (!refreshing ||
      !refreshing->refresh(std::chrono::system_clock::now())) {
    std::cerr << "secret identity init failed\n";
    return std::unexpected(RuntimeStartError::secret_unavailable);
  }
  resources.account = std::move(*account);
  resources.secret_reference = std::move(*reference);
  resources.secret_provider = std::move(*provider);
  resources.refreshing_secret = std::move(*refreshing);
  resources.signer.reset();
  return {};
}
[[nodiscard]] Sha256Digest sha256_digest(std::string_view value) noexcept {
  Sha256Digest::Bytes bytes{};
  SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(),
         reinterpret_cast<unsigned char*>(bytes.data()));
  return Sha256Digest{bytes};
}

[[nodiscard]] NormalizedOrderOutcome ingress_rejection(
    const central::PrincipalId& principal, std::string_view request_id,
    std::string_view client_order_id, OutcomeReason reason) {
  return {.outcome = CanonicalOrderOutcome::rejected,
          .source = OutcomeSource::local_pre_submit,
          .failure_category = OutcomeFailureCategory::validation,
          .reason = reason,
          .correlation =
              {.principal_id = principal,
               .request_id = std::string{request_id},
               .client_order_id = std::string{client_order_id},
               .exchange_order_id = std::nullopt,
               .transport_id = 0U},
          .quantities = {},
          .exchange_sequence = std::nullopt,
          .submission_phase = SubmissionPhase::reserved,
          .retryable = false,
          .reconciliation_required = false,
          .simulated = false};
}

[[nodiscard]] std::optional<CanonicalPrivateOrder> parse_private_order(
    const runtime::Config& config,
    const central::AuthenticatedConnection& authenticated,
    std::string_view message) {
  auto envelope = nlohmann::json::parse(message, nullptr, false);
  if (envelope.is_discarded() || !envelope.is_object() ||
      envelope.size() != 2U || envelope.value("op", "") != "private" ||
      !envelope.contains("command") || !envelope["command"].is_object()) {
    return std::nullopt;
  }
  const std::string command_json = envelope["command"].dump();
  auto routed = CommandRouter{}.parse(command_json);
  if (!routed || routed->request_id.empty() ||
      routed->client_order_id.empty()) {
    return std::nullopt;
  }
  auto request_id = RequestId::parse(routed->request_id);
  auto client_order_id = ClientOrderId::parse(routed->client_order_id);
  if (!request_id || !client_order_id) return std::nullopt;

  const auto& principal = authenticated.principal_id;
  RequestKey request{principal, std::move(*request_id)};
  ClientOrderKey client_order{principal, std::move(*client_order_id)};
  Operation operation{};
  risk::OrderIntent intent;
  std::string action;
  OutcomeQuantities quantities;
  OrderGatewayEventKind kind{};
  if (const auto* order = routed->order()) {
    operation = Operation::place_order;
    intent = risk::PlaceIntent{*order};
    if (order_payload(*order, action)) return std::nullopt;
    quantities.quantity = parse_decimal_quantity(order->size).value_or(
        DecimalQuantity{});
    kind = OrderGatewayEventKind::placement;
  } else if (const auto* cancel = routed->cancel()) {
    operation = Operation::cancel_order;
    intent = risk::CancelIntent{cancel->order_id};
    if (cancel_payload(*cancel, action)) return std::nullopt;
    kind = OrderGatewayEventKind::cancel;
  } else {
    return std::nullopt;
  }

  auto base = ingress_rejection(principal, routed->request_id,
                                routed->client_order_id,
                                OutcomeReason::invalid_identifier);
  ReserveRejectionOutcomes reserve_rejections{base, base, base};
  reserve_rejections.client_order_exists.reason =
      OutcomeReason::correlation_mismatch;
  reserve_rejections.ownership_conflict.reason =
      OutcomeReason::correlation_mismatch;
  reserve_rejections.cancel_target_missing.reason =
      OutcomeReason::invalid_identifier;
  const auto now = std::chrono::steady_clock::now();
  return CanonicalPrivateOrder{
      .authenticated = authenticated,
      .reservation =
          {.request = std::move(request),
           .client_order = std::move(client_order),
           .operation = operation,
           .request_fingerprint = sha256_digest(command_json),
           .rejection_outcomes = std::move(reserve_rejections)},
      .risk_intent = std::move(intent),
      .risk_context =
          {.account = config.user,
           .network = config.network == runtime::Network::mainnet
                          ? risk::PolicyNetwork::mainnet
                          : risk::PolicyNetwork::testnet,
           .principal_id = principal,
           .request_id = *RequestId::parse(routed->request_id),
           .client_order_id = *ClientOrderId::parse(routed->client_order_id),
           .evaluated_at = now},
      .submission_context =
          {.correlation =
               {.principal_id = principal,
                .request_id = routed->request_id,
                .client_order_id = routed->client_order_id,
                .exchange_order_id = std::nullopt,
                .transport_id = 0U},
           .kind = kind,
           .phase = SubmissionPhase::reserved,
           .requested_quantities = std::move(quantities),
           .last_exchange_sequence = std::nullopt,
           .last_committed_outcome = std::nullopt},
      .canonical_action_json = std::move(action)};
}
class ConcreteSubmissionAuthority final : public SubmissionAuthority {
 public:
  ConcreteSubmissionAuthority(
      HyperliquidWebSocketGateway& gateway,
      central::LifecycleWriteGate& lifecycle_gate,
      runtime::SubmissionFence& submission_fence,
      central::LifecycleWritePermit lifecycle_permit,
      runtime::FencedSubmissionPermit fenced_permit)
      : gateway_(gateway),
        lifecycle_gate_(lifecycle_gate),
        submission_fence_(submission_fence),
        lifecycle_permit_(std::move(lifecycle_permit)),
        fenced_permit_(std::move(fenced_permit)) {}

  [[nodiscard]] bool validate() const noexcept override {
    return fenced_permit_.unconsumed() &&
           lifecycle_gate_.validate(lifecycle_permit_);
  }

  void enqueue(PreparedOrderAction action, SubmissionContext context,
               SubmissionToken token, Outcome completion) override {
    gateway_.submit(std::move(action.payload), std::move(action.signature),
                    std::move(context), std::move(lifecycle_permit_),
                    std::move(fenced_permit_), std::move(token),
                    std::move(completion));
  }

 private:
  HyperliquidWebSocketGateway& gateway_;
  central::LifecycleWriteGate& lifecycle_gate_;
  runtime::SubmissionFence& submission_fence_;
  central::LifecycleWritePermit lifecycle_permit_;
  runtime::FencedSubmissionPermit fenced_permit_;
};
}  // namespace

struct SerializedPrivateOrderOrchestrator::State final
    : std::enable_shared_from_this<State> {
  State(CanonicalPrivateOrderOperations supplied, std::size_t retry_limit)
      : operations(std::move(supplied)), retry_limit(retry_limit) {}

  void emit(CanonicalStage stage) noexcept {
    try {
      if (operations.trace) operations.trace(stage);
    } catch (...) {
    }
  }

  void close_readiness(central::ReadinessReason reason) noexcept {
    accepting.store(false, std::memory_order_release);
    emit(CanonicalStage::readiness_closed);
    try {
      if (operations.close_readiness) operations.close_readiness(reason);
    } catch (...) {
    }
  }

  void complete(const std::shared_ptr<Work>& work,
                PrivateOrderCompletion result) noexcept {
    if (work->completed.exchange(true, std::memory_order_acq_rel)) return;
    if (result.durable_classification) {
      classified.fetch_add(1U, std::memory_order_relaxed);
      emit(CanonicalStage::drain_classified);
    }
    in_flight.store(false, std::memory_order_release);
    try {
      if (work->completion) work->completion(std::move(result));
    } catch (...) {
    }
  }

  void persisted(const std::shared_ptr<Work>& work,
                 PersistedOrderOutcome outcome,
                 PrivateOrderFailure failure = PrivateOrderFailure::none) {
    emit(CanonicalStage::projection_apply);
    ProjectionApplyResult applied = ProjectionApplyResult::invalid;
    try {
      if (operations.apply_projection)
        applied = operations.apply_projection(outcome);
    } catch (...) {
    }
    if (applied != ProjectionApplyResult::applied &&
        applied != ProjectionApplyResult::duplicate) {
      close_readiness(central::ReadinessReason::projection_lagged);
      complete(work, {.failure = PrivateOrderFailure::projection_failed,
                      .outcome = std::move(outcome),
                      .close_connection = true,
                      .durable_classification = true});
      return;
    }
    // Engine receives only this persisted value and owns the sole client
    // serialization immediately before Send.
    complete(work, {.failure = failure,
                    .outcome = std::move(outcome),
                    .close_connection = false,
                    .durable_classification = true});
  }

  void persist(const std::shared_ptr<Work>& work) {
    ++work->durability_attempts;
    emit(CanonicalStage::durable_outcome_commit);
    const auto weak = weak_from_this();
    try {
      operations.commit_outcome(
          *work->normalized,
          [weak, work](StoreResult<OutcomeCommitResult> result) mutable {
            const auto self = weak.lock();
            if (!self || work->completed.load(std::memory_order_acquire)) return;
            if (result) {
              self->persisted(work, std::move(result->outcome));
              return;
            }
            self->close_readiness(central::ReadinessReason::durable_store_unavailable);
            if (work->durability_attempts < self->retry_limit &&
                self->operations.retry_durability) {
              try {
                self->operations.retry_durability([weak, work] {
                  if (const auto next = weak.lock()) next->persist(work);
                });
                return;
              } catch (...) {
              }
            }
            self->complete(
                work,
                {.failure = PrivateOrderFailure::durability_unavailable,
                 .outcome = std::nullopt,
                 .close_connection = true,
                 .durable_classification = true});
          });
    } catch (...) {
      close_readiness(central::ReadinessReason::durable_store_unavailable);
      if (work->durability_attempts < retry_limit &&
          operations.retry_durability) {
        operations.retry_durability([weak, work] {
          if (const auto next = weak.lock()) next->persist(work);
        });
      } else {
        complete(work,
                 {.failure = PrivateOrderFailure::durability_unavailable,
                  .outcome = std::nullopt,
                  .close_connection = true,
                  .durable_classification = true});
      }
    }
  }

  void fail_before_arm(const std::shared_ptr<Work>& work,
                       PrivateOrderFailure failure,
                       OutcomeFailureCategory category, OutcomeReason reason) {
    // Non-retryable so the durable store releases the risk reservation. A
    // retryable_pre_submit leave-behind keeps reserved exposure and the next
    // place fails with risk_asset_exposure_limit / risk_rejected.
    // durable_sequence=0 also makes serialize_client_outcome emit a canned
    // internal_error, masking the real category/reason below.
    const auto outcome = rejection(work->order.submission_context, category,
                                   reason, false);
    StoreResult<MutationResult> result = std::unexpected(
        StoreError{StoreErrorCode::unavailable, TransactionBoundary::risk});
    try {
      result = operations.record_pre_submit_failure(
          work->order.reservation.request, work->fence, outcome);
    } catch (...) {
    }
    if (!result) {
      close_readiness(central::ReadinessReason::durable_store_unavailable);
      complete(work, {.failure = PrivateOrderFailure::durability_unavailable,
                      .outcome = std::nullopt,
                      .close_connection = true,
                      .durable_classification = false});
    } else if (result->current.outcome) {
      persisted(work, *result->current.outcome, failure);
    } else {
      // Defensive: store should persist a durable outcome for non-retryable
      // rejections. If it does not, still answer without durable_sequence 0
      // (that path serializes as a canned internal_error).
      PersistedOrderOutcome synthetic{outcome, 1, {}};
      synthetic.response_json = serialize_client_outcome(synthetic);
      complete(work, {.failure = failure,
                      .outcome = std::move(synthetic),
                      .close_connection = false,
                      .durable_classification = true});
    }
  }

  void execute(const std::shared_ptr<Work>& work) {
    emit(CanonicalStage::authenticated_principal);
    if (!bound_identity(work->order)) {
      complete(work, {.failure = PrivateOrderFailure::unauthorized,
                      .outcome = std::nullopt,
                      .close_connection = true,
                      .durable_classification = false});
      return;
    }

    emit(CanonicalStage::durable_reserve);
    StoreResult<ReserveResult> reserved = std::unexpected(
        StoreError{StoreErrorCode::unavailable, TransactionBoundary::reserve});
    try {
      reserved = operations.reserve(work->order.reservation);
    } catch (...) {
    }
    if (!reserved) {
      close_readiness(central::ReadinessReason::durable_store_unavailable);
      complete(work,
               {.failure = PrivateOrderFailure::durable_store_unavailable,
                .outcome = std::nullopt,
                .close_connection = false,
                .durable_classification = false});
      return;
    }
    if (reserved->replay) {
      emit(CanonicalStage::idempotent_replay);
      persisted(work, std::move(*reserved->replay));
      return;
    }
    if (reserved->code != ReserveCode::reserved || !reserved->request) {
      complete(work, {.failure = reserve_error(reserved->code),
                      .outcome = std::nullopt,
                      .close_connection =
                          reserved->code == ReserveCode::uncertain,
                      .durable_classification =
                          reserved->code != ReserveCode::store_unavailable});
      return;
    }
    work->fence = reserved->request->fence;

    emit(CanonicalStage::risk_evaluate);
    std::optional<std::expected<risk::RiskPermit, risk::RiskRejection>> risk;
    try {
      risk.emplace(operations.evaluate_risk(work->order.risk_intent,
                                            work->order.risk_context));
    } catch (...) {
    }
    if (!risk) {
      close_readiness(central::ReadinessReason::risk_unavailable);
      fail_before_arm(work, PrivateOrderFailure::risk_unavailable,
                      OutcomeFailureCategory::risk,
                      OutcomeReason::risk_rejected);
      return;
    }
    RiskDecisionRecord decision{.decision = RiskDecision::rejected,
                                .reservation = std::nullopt,
                                .rejection = std::nullopt};
    if (*risk) {
      work->reservation = (*risk)->reservation_id();
      decision.decision = RiskDecision::approved;
      decision.reservation = RiskReservationRecord{
          (*risk)->reservation_id(), (*risk)->policy_epoch(),
          (*risk)->snapshot_revision(), RiskDisposition::reserved};
    } else {
      decision.rejection = rejection(work->order.submission_context,
                                     OutcomeFailureCategory::risk,
                                     OutcomeReason::risk_rejected, false);
    }
    emit(CanonicalStage::risk_commit);
    StoreResult<MutationResult> risk_recorded = std::unexpected(
        StoreError{StoreErrorCode::unavailable, TransactionBoundary::risk});
    try {
      risk_recorded = operations.record_risk(
          work->order.reservation.request, work->fence, decision);
    } catch (...) {
    }
    if (!risk_recorded) {
      close_readiness(central::ReadinessReason::audit_unavailable);
      complete(work, {.failure = PrivateOrderFailure::risk_unavailable,
                      .outcome = std::nullopt,
                      .close_connection = true,
                      .durable_classification = false});
      return;
    }
    if (!*risk) {
      if (risk_recorded->current.outcome) {
        persisted(work, *risk_recorded->current.outcome,
                  PrivateOrderFailure::risk_rejected);
      } else {
        complete(work, {.failure = PrivateOrderFailure::risk_rejected,
                        .outcome = std::nullopt,
                        .close_connection = true,
                        .durable_classification = true});
      }
      return;
    }
    if (risk_recorded->replay) {
      emit(CanonicalStage::idempotent_replay);
      persisted(work, std::move(*risk_recorded->replay));
      return;
    }

    if (!live_orders_enabled) {
      NormalizedOrderOutcome simulated{
          .outcome = CanonicalOrderOutcome::accepted,
          .source = OutcomeSource::simulation,
          .failure_category = OutcomeFailureCategory::none,
          .reason = OutcomeReason::acknowledged,
          .correlation = work->order.submission_context.correlation,
          .quantities = {},
          .exchange_sequence = std::nullopt,
          .submission_phase = SubmissionPhase::reserved,
          .retryable = false,
          .reconciliation_required = false,
          .simulated = true,
      };
      simulated.correlation.transport_id = 0U;
      simulated.correlation.exchange_order_id.reset();
      try {
        if (operations.simulate) simulated = operations.simulate(work->order);
      } catch (...) {
        fail_before_arm(work, PrivateOrderFailure::risk_unavailable,
                        OutcomeFailureCategory::internal,
                        OutcomeReason::internal_error);
        return;
      }
      emit(CanonicalStage::normalize);
      work->normalized = std::move(simulated);
      persist(work);
      return;
    }

    emit(CanonicalStage::acquire_submission_authority);
    try {
      auto authority = operations.acquire_submission_authority(
          work->order.reservation.request, *work->reservation, work->fence);
      if (!authority) {
        fail_before_arm(work, authority.error(),
                        OutcomeFailureCategory::shutdown,
                        OutcomeReason::gateway_shutdown);
        return;
      }
      work->authority = std::move(*authority);
    } catch (...) {
      fail_before_arm(work, PrivateOrderFailure::dependency_stale,
                      OutcomeFailureCategory::shutdown,
                      OutcomeReason::gateway_shutdown);
      return;
    }

    emit(CanonicalStage::validate_before_sign);
    if (!work->authority || !work->authority->validate()) {
      fail_before_arm(work, PrivateOrderFailure::dependency_stale,
                      OutcomeFailureCategory::shutdown,
                      OutcomeReason::gateway_shutdown);
      return;
    }
    emit(CanonicalStage::sign);
    try {
      auto action = operations.sign(work->order.canonical_action_json);
      if (!action) {
        fail_before_arm(work, action.error(), OutcomeFailureCategory::signing,
                        OutcomeReason::signing_failed);
        return;
      }
      work->action = std::move(*action);
    } catch (...) {
      fail_before_arm(work, PrivateOrderFailure::signing_failed,
                      OutcomeFailureCategory::signing,
                      OutcomeReason::signing_failed);
      return;
    }

    emit(CanonicalStage::validate_before_arm);
    if (!work->authority->validate()) {
      fail_before_arm(work, PrivateOrderFailure::dependency_stale,
                      OutcomeFailureCategory::shutdown,
                      OutcomeReason::gateway_shutdown);
      return;
    }
    emit(CanonicalStage::submit_armed);
    StoreResult<ArmResult> armed = std::unexpected(
        StoreError{StoreErrorCode::unavailable, TransactionBoundary::arm});
    try {
      armed = operations.arm_submission(
          work->order.reservation.request, work->fence,
          work->action->action_hash, work->action->nonce);
    } catch (...) {
    }
    if (!armed || armed->code != ArmCode::armed || !armed->token) {
      close_readiness(central::ReadinessReason::durable_store_unavailable);
      complete(work, {.failure = PrivateOrderFailure::submit_arm_failed,
                      .outcome = armed && armed->current.outcome
                                     ? armed->current.outcome
                                     : std::nullopt,
                      .close_connection = true,
                      .durable_classification = armed.has_value()});
      return;
    }

    emit(CanonicalStage::validate_before_enqueue);
    if (!work->authority->validate() || !armed->token->unconsumed()) {
      close_readiness(central::ReadinessReason::fence_stale);
      complete(work, {.failure = PrivateOrderFailure::dependency_stale,
                      .outcome = std::nullopt,
                      .close_connection = true,
                      .durable_classification = true});
      return;
    }
    emit(CanonicalStage::gateway_enqueue);
    const auto weak = weak_from_this();
    try {
      work->authority->enqueue(
          std::move(*work->action), work->order.submission_context,
          std::move(*armed->token),
          [weak, work](NormalizedOrderOutcome outcome) mutable {
            const auto self = weak.lock();
            if (!self || work->completed.load(std::memory_order_acquire)) return;
            self->emit(CanonicalStage::normalize);
            work->normalized = std::move(outcome);
            self->persist(work);
          });
    } catch (...) {
      close_readiness(central::ReadinessReason::upstream_unavailable);
      complete(work, {.failure = PrivateOrderFailure::transport_disconnected,
                      .outcome = std::nullopt,
                      .close_connection = true,
                      .durable_classification = true});
    }
  }

  CanonicalPrivateOrderOperations operations;
  std::size_t retry_limit;
  bool live_orders_enabled;
  std::atomic_bool accepting{true};
  std::atomic_bool in_flight{false};
  std::atomic_uint64_t accepted{};
  std::atomic_uint64_t classified{};
};

SerializedPrivateOrderOrchestrator::SerializedPrivateOrderOrchestrator(
    CanonicalPrivateOrderOperations operations,
    std::size_t durability_retry_limit, bool live_orders_enabled)
    : state_(std::make_shared<State>(
          std::move(operations),
          durability_retry_limit == 0U ? 1U : durability_retry_limit)) {
  state_->live_orders_enabled = live_orders_enabled;
}

SerializedPrivateOrderOrchestrator::~SerializedPrivateOrderOrchestrator() {
  close_admission();
}

bool SerializedPrivateOrderOrchestrator::submit(
    CanonicalPrivateOrder order, Completion completion) {
  if (!state_->accepting.load(std::memory_order_acquire)) return false;
  bool expected = false;
  if (!state_->in_flight.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) return false;
  if (!state_->accepting.load(std::memory_order_acquire)) {
    state_->in_flight.store(false, std::memory_order_release);
    return false;
  }
  state_->accepted.fetch_add(1U, std::memory_order_relaxed);
  auto work = std::make_shared<Work>(std::move(order), std::move(completion));
  state_->execute(work);
  return true;
}

void SerializedPrivateOrderOrchestrator::close_admission() noexcept {
  if (state_->accepting.exchange(false, std::memory_order_acq_rel))
    state_->emit(CanonicalStage::admission_closed);
}

bool SerializedPrivateOrderOrchestrator::admission_open() const noexcept {
  return state_->accepting.load(std::memory_order_acquire);
}
bool SerializedPrivateOrderOrchestrator::request_in_flight() const noexcept {
  return state_->in_flight.load(std::memory_order_acquire);
}
std::uint64_t SerializedPrivateOrderOrchestrator::accepted_count() const noexcept {
  return state_->accepted.load(std::memory_order_relaxed);
}
std::uint64_t SerializedPrivateOrderOrchestrator::classified_count() const noexcept {
  return state_->classified.load(std::memory_order_relaxed);
}

struct ProductionRuntime::State final {
  State(runtime::Config supplied, CanonicalRuntimeDependencies supplied_deps)
      : config(std::move(supplied)),
        dependencies(std::move(supplied_deps)),
        orders(dependencies.private_orders, config.durability_retry_limit,
               config.live_orders_enabled) {}
  runtime::Config config;
  CanonicalRuntimeDependencies dependencies;
  SerializedPrivateOrderOrchestrator orders;
  mutable std::mutex mutex;
  bool serving{};
  bool shutdown_started{};
  std::chrono::steady_clock::time_point shutdown_deadline{};
  bool close_admission_attempted{};
  bool upstream_close_attempted{};
  bool store_flush_attempted{};
  bool lease_release_attempted{};
  bool stopped_publish_attempted{};
  ShutdownSnapshot shutdown;
};

ProductionRuntime::ProductionRuntime(runtime::Config config,
                                     CanonicalRuntimeDependencies dependencies)
    : state_(std::make_unique<State>(std::move(config),
                                     std::move(dependencies))) {
  if (state_->dependencies.bind_private_submit) {
    state_->dependencies.bind_private_submit(
        [this](CanonicalPrivateOrder order,
               SerializedPrivateOrderOrchestrator::Completion completion) {
          return submit(std::move(order), std::move(completion));
        });
  }
}
ProductionRuntime::~ProductionRuntime() {
  begin_shutdown();
  (void)finish_shutdown();
}

std::expected<void, RuntimeStartError> ProductionRuntime::start() {
  const auto step = [](const char* name, const StartupStep& operation,
                       RuntimeStartError absent)
      -> std::expected<void, RuntimeStartError> {
    if (!operation) {
      std::cerr << "startup missing step: " << name << "\n";
      return std::unexpected(absent);
    }
    try {
      auto value = operation();
      if (!value) std::cerr << "startup step failed: " << name << std::endl;
      return value;
    } catch (...) {
      std::cerr << "startup step threw: " << name << "\n";
      return std::unexpected(absent);
    }
  };
  if (auto value = step("validate_secret_and_signer",
                        state_->dependencies.validate_secret_and_signer,
                        RuntimeStartError::secret_unavailable); !value)
    return value;
  if (auto value = step("validate_account_binding",
                        state_->dependencies.validate_account_binding,
                        RuntimeStartError::signer_or_account_mismatch); !value)
    return value;
  if (auto value = step("open_store_install_epoch",
                        state_->dependencies.open_store_install_epoch,
                        RuntimeStartError::durable_store_unavailable); !value)
    return value;
  if (auto value = step("acquire_writer_lease",
                        state_->dependencies.acquire_writer_lease,
                        RuntimeStartError::epoch_or_lease_unavailable); !value)
    return value;
  if (auto value = step("connect_required_feeds",
                        state_->dependencies.connect_required_feeds,
                        RuntimeStartError::upstream_unavailable); !value)
    return value;
  if (auto value = step("run_full_startup_recovery",
                        state_->dependencies.run_full_startup_recovery,
                        RuntimeStartError::recovery_incomplete); !value)
    return value;
  if (auto value = step("publish_readiness",
                        state_->dependencies.publish_readiness,
                        RuntimeStartError::readiness_publish_failed); !value)
    return value;
  if (auto value = step("open_private_admission",
                        state_->dependencies.open_private_admission,
                        RuntimeStartError::admission_open_failed); !value)
    return value;
  std::lock_guard lock{state_->mutex};
  state_->serving = true;
  return {};
}

bool ProductionRuntime::submit(
    CanonicalPrivateOrder order,
    SerializedPrivateOrderOrchestrator::Completion completion) {
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->serving || state_->shutdown_started) return false;
  }
  return state_->orders.submit(std::move(order), std::move(completion));
}

void ProductionRuntime::begin_shutdown() noexcept {
  bool close_admission = false;
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->shutdown_started) {
      state_->shutdown_started = true;
      state_->serving = false;
      state_->shutdown_deadline =
          std::chrono::steady_clock::now() + state_->config.drain_grace;
    }
    if (!state_->close_admission_attempted) {
      state_->close_admission_attempted = true;
      close_admission = true;
    }
  }
  if (!close_admission) return;
  state_->orders.close_admission();
  try {
    if (state_->dependencies.close_private_admission)
      state_->dependencies.close_private_admission();
  } catch (...) {
  }
  {
    std::lock_guard lock{state_->mutex};
    state_->shutdown.admission_closed = true;
  }
}

bool ProductionRuntime::finish_shutdown() noexcept {
  begin_shutdown();
  {
    std::lock_guard lock{state_->mutex};
    if (state_->shutdown.stopped) return state_->shutdown.clean();
    if (!state_->shutdown.admission_closed) return false;
  }

  const auto drain = [this]() noexcept {
    try {
      return state_->dependencies.drain_and_classify &&
             state_->dependencies.drain_and_classify();
    } catch (...) {
      return false;
    }
  };
  const auto fully_classified = [this]() noexcept {
    return state_->orders.accepted_count() ==
           state_->orders.classified_count();
  };
  const auto publish_classification = [this](bool drained) {
    const bool complete = drained &&
                          state_->orders.accepted_count() ==
                              state_->orders.classified_count();
    std::lock_guard lock{state_->mutex};
    state_->shutdown.all_accepted_classified = complete;
    return complete;
  };

  bool classification_complete = publish_classification(drain());
  if (!classification_complete) {
    bool deadline_expired = false;
    bool close_upstream = false;
    {
      std::lock_guard lock{state_->mutex};
      deadline_expired =
          std::chrono::steady_clock::now() >= state_->shutdown_deadline;
      if (deadline_expired && !state_->upstream_close_attempted) {
        state_->upstream_close_attempted = true;
        close_upstream = true;
      }
    }
    if (!deadline_expired) return false;

    if (close_upstream) {
      bool closed = false;
      try {
        if (state_->dependencies.close_upstream)
          state_->dependencies.close_upstream();
        closed = true;
      } catch (...) {
      }
      std::lock_guard lock{state_->mutex};
      state_->shutdown.upstream_closed = closed;
    }
    classification_complete = publish_classification(drain());
    if (!classification_complete || !fully_classified()) return false;
  }

  bool close_upstream = false;
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->upstream_close_attempted) {
      state_->upstream_close_attempted = true;
      close_upstream = true;
    } else if (!state_->shutdown.upstream_closed) {
      return false;
    }
  }
  if (close_upstream) {
    bool closed = false;
    try {
      if (state_->dependencies.close_upstream)
        state_->dependencies.close_upstream();
      closed = true;
    } catch (...) {
    }
    std::lock_guard lock{state_->mutex};
    state_->shutdown.upstream_closed = closed;
  }
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->shutdown.upstream_closed) return false;
  }

  bool flush_store = false;
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->store_flush_attempted) {
      state_->store_flush_attempted = true;
      flush_store = true;
    } else if (!state_->shutdown.store_flushed) {
      return false;
    }
  }
  if (flush_store) {
    bool flushed = false;
    try {
      flushed = state_->dependencies.flush_durable_store &&
                state_->dependencies.flush_durable_store();
    } catch (...) {
    }
    std::lock_guard lock{state_->mutex};
    state_->shutdown.store_flushed = flushed;
  }
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->shutdown.store_flushed) return false;
  }

  bool release_lease = false;
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->lease_release_attempted) {
      state_->lease_release_attempted = true;
      release_lease = true;
    } else if (!state_->shutdown.writer_lease_released) {
      return false;
    }
  }
  if (release_lease) {
    bool released = false;
    try {
      released = state_->dependencies.release_writer_lease &&
                 state_->dependencies.release_writer_lease();
    } catch (...) {
    }
    std::lock_guard lock{state_->mutex};
    state_->shutdown.writer_lease_released = released;
  }
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->shutdown.writer_lease_released) return false;
  }

  bool publish_stopped = false;
  {
    std::lock_guard lock{state_->mutex};
    if (!state_->stopped_publish_attempted) {
      state_->stopped_publish_attempted = true;
      publish_stopped = true;
    } else {
      return state_->shutdown.clean();
    }
  }
  if (publish_stopped) {
    bool stopped = false;
    try {
      if (state_->dependencies.publish_stopped)
        state_->dependencies.publish_stopped();
      stopped = true;
    } catch (...) {
    }
    std::lock_guard lock{state_->mutex};
    state_->shutdown.stopped = stopped;
    return state_->shutdown.clean();
  }
  return false;
}

ShutdownSnapshot ProductionRuntime::shutdown_snapshot() const noexcept {
  std::lock_guard lock{state_->mutex};
  return state_->shutdown;
}
bool ProductionRuntime::serving() const noexcept {
  std::lock_guard lock{state_->mutex};
  return state_->serving;
}


std::expected<CanonicalRuntimeDependencies, RuntimeStartError>
build_canonical_runtime_dependencies(boost::asio::io_context& io,
                                     const runtime::Config& config) {
  if (!runtime::validate_config(config)) {
    return std::unexpected(RuntimeStartError::invalid_configuration);
  }
  auto resources = std::make_shared<ConcreteRuntimeResources>(io);
  resources->private_submit = std::make_shared<RuntimePrivateSubmit>();
  std::weak_ptr<ConcreteRuntimeResources> weak_resources = resources;
  resources->lifecycle = std::make_unique<central::StartupCoordinator>(
      config.user, 1U, resources->clock, resources->retry_scheduler,
      resources->jitter,
      central::LifecycleTiming{.drain_grace = config.drain_grace},
      [weak_resources](central::RetryTarget target,
                       std::uint64_t lifecycle_generation,
                       std::uint64_t dependency_generation) {
        if (target != central::RetryTarget::snapshot_refresh) return;
        auto resources = weak_resources.lock();
        if (!resources || !resources->lifecycle || !resources->health) return;
        // Extend reconciliation freshness on the timer without blocking the
        // asio thread on HTTP. evaluate_risk already refreshes snapshots for
        // live places; a synchronous refresh here wedged cancels/WS I/O.
        const auto guards = resources->lifecycle->snapshot().guards;
        if (!resources->lease_grant || guards.snapshot_generation == 0U ||
            guards.transport_generation == 0U) {
          (void)resources->lifecycle->on_event(
              {.kind = central::DependencyEvent::Kind::snapshot_failed,
               .lifecycle_generation = lifecycle_generation,
               .dependency_generation = dependency_generation,
               .snapshot_generation = dependency_generation,
               .reason = central::ReadinessReason::reconciliation_stale});
          return;
        }
        const auto next_snapshot = guards.snapshot_generation + 1U;
        if (next_snapshot == 0U) {
          (void)resources->lifecycle->on_event(
              {.kind = central::DependencyEvent::Kind::coordinator_failed,
               .lifecycle_generation = lifecycle_generation,
               .dependency_generation = dependency_generation,
               .reason = central::ReadinessReason::internal_failure});
          return;
        }
        (void)resources->lifecycle->on_event(
            {.kind = central::DependencyEvent::Kind::snapshot_committed,
             .lifecycle_generation = lifecycle_generation,
             .dependency_generation = next_snapshot,
             .fence_token = resources->lease_grant->token,
             .transport_generation = guards.transport_generation,
             .snapshot_generation = next_snapshot});
      });
  resources->health = std::make_unique<central::HealthState>(
      resources->lifecycle->immutable_snapshot());
  resources->lifecycle->set_publication_observer(
      [weak_resources](
          std::shared_ptr<const central::LifecycleSnapshot> snapshot) {
        auto resources = weak_resources.lock();
        if (!resources || !resources->health || !snapshot) return;
        (void)resources->health->publish_lifecycle_snapshot(std::move(snapshot));
      });
  resources->health_http = std::make_unique<central::HealthHttpServer>(
      io,
      central::HealthHttpConfig{
          .host = "127.0.0.1",
          .port = config.health_port,
          .max_request_bytes = 8192U},
      make_health_http_providers(
          *resources->health,
          [metrics = &resources->metrics] {
            return metrics->prometheus_text();
          }));
  resources->http = std::make_shared<HttpTransport>(make_http_config(config));
  auto info_post = [http = resources->http](std::string request) {
    auto response = http->info(request);
    if (!response.ok()) throw std::runtime_error("authoritative info failed");
    return std::move(response.body);
  };
  auto binding = make_account_binding(config);
  if (!binding) return std::unexpected(binding.error());
  auto source =
      runtime::startup_recovery::make_authoritative_recovery_snapshot_source(
          *binding, config.user, info_post,
          [] { return std::chrono::steady_clock::now(); },
          [] { return static_cast<std::int64_t>(
                   runtime::unix_time_milliseconds()); });
  if (!source) return std::unexpected(RuntimeStartError::recovery_incomplete);
  resources->snapshot_source = std::move(*source);

  resources->backpressure =
      std::make_shared<central::BackpressureController>(
          make_backpressure_config(config));
  auto engine = make_engine_admission_config(config);
  engine.metrics = &resources->metrics;
  engine.backpressure = resources->backpressure;
  engine.sync_private_handler =
      [config, weak_resources](
          const central::AuthenticatedConnection&,
          std::string_view request) -> std::optional<std::string> {
        auto envelope = nlohmann::json::parse(request, nullptr, false);
        if (envelope.is_discarded() || !envelope.is_object() ||
            envelope.value("op", "") != "private" ||
            !envelope.contains("command") || !envelope["command"].is_object()) {
          return std::nullopt;
        }
        const auto& command = envelope["command"];
        const std::string op = command.value("op", "");
        if (op == "runtime_info") {
          return std::string{"{\"ok\":true,\"network\":\""} +
                 std::string{config.network == runtime::Network::mainnet
                                 ? "mainnet"
                                 : "testnet"} +
                 "\"}";
        }
        if (op != "balances" && op != "positions" && op != "open_orders") {
          return std::nullopt;
        }
        auto resources = weak_resources.lock();
        if (!resources || !resources->http) {
          return std::string{R"({"error":"upstream_unconfigured"})"};
        }
        hyperliquid::ClientQueryHandlers queries(
            [http = resources->http](std::string body) {
              auto response = http->info(body);
              if (!response.ok()) {
                throw std::runtime_error("info query failed");
              }
              return std::move(response.body);
            });
        nlohmann::json query = command;
        query["user"] = config.user;
        try {
          return queries.handle(query.dump());
        } catch (...) {
          return std::string{R"({"error":"query_failed"})"};
        }
      };
  engine.private_async_handler =
      [weak_resources, config](
          const central::AuthenticatedConnection& authenticated,
          std::string_view request,
          central::EngineConfig::PrivateCompletion completion) {
        auto resources = weak_resources.lock();
        if (!resources) {
          return;
        }
        auto finish =
            [completion = std::move(completion),
             principal = authenticated.principal_id](
                PrivateOrderCompletion result) mutable {
              if (!completion) return;
              if (result.outcome) {
                completion(std::move(*result.outcome));
                return;
              }
              // Always answer the client. Dropping completion here used to
              // hang notebook cancel/place when submit was busy or reserve
              // failed without a durable outcome payload.
              const auto reason =
                  result.failure == PrivateOrderFailure::idempotency_conflict
                      ? OutcomeReason::ownership_conflict
                  : result.failure == PrivateOrderFailure::risk_rejected
                      ? OutcomeReason::risk_rejected
                  : result.failure == PrivateOrderFailure::dependency_stale
                      ? OutcomeReason::gateway_shutdown
                      : OutcomeReason::internal_error;
              auto rejected = ingress_rejection(principal, "", "", reason);
              if (reason == OutcomeReason::gateway_shutdown) {
                rejected.failure_category = OutcomeFailureCategory::shutdown;
              } else if (reason == OutcomeReason::risk_rejected) {
                rejected.failure_category = OutcomeFailureCategory::risk;
              } else if (reason == OutcomeReason::ownership_conflict) {
                rejected.failure_category = OutcomeFailureCategory::reservation;
              }
              PersistedOrderOutcome synthetic{std::move(rejected), 1, {}};
              synthetic.response_json = serialize_client_outcome(synthetic);
              completion(std::move(synthetic));
            };
        auto parsed = parse_private_order(config, authenticated, request);
        if (!parsed) {
          finish({.failure = PrivateOrderFailure::unauthorized,
                  .outcome = std::nullopt,
                  .close_connection = true,
                  .durable_classification = false});
          return;
        }
        if (!*resources->private_submit) {
          finish({.failure = PrivateOrderFailure::dependency_stale,
                  .outcome = std::nullopt,
                  .close_connection = true,
                  .durable_classification = false});
          return;
        }
        if (!(*resources->private_submit)(std::move(*parsed), finish)) {
          finish({.failure = PrivateOrderFailure::dependency_stale,
                  .outcome = std::nullopt,
                  .close_connection = false,
                  .durable_classification = false});
        }
      };
  central::ClientAuthConfig authentication;
  authentication.mode =
      config.client_auth_mode == runtime::ClientAuthMode::proxy_mtls
          ? central::AuthMode::proxy_mtls
          : central::AuthMode::bearer;
  authentication.trusted_proxy_uid = config.trusted_proxy_uid;
  runtime::RuntimeListenerConfig listener_config{
      .socket_path = config.client_listen.substr(5U),
      .authentication = authentication,
      .credential_registry =
          [path = config.client_credential_registry_path] {
            return central::load_credential_registry_file(path);
          },
      .engine = std::move(engine),
      .allowed_origins = config.allowed_origins,
      .private_request_validator =
          [](const central::AuthenticatedConnection&,
             std::string_view request) {
            // Admission gate only: reject clearly malformed JSON. Ping,
            // read-only private commands, and place/cancel are handled by
            // Engine::receive / private_async_handler.
            auto envelope = nlohmann::json::parse(request, nullptr, false);
            if (envelope.is_discarded() || !envelope.is_object() ||
                !envelope.contains("op") || !envelope["op"].is_string()) {
              return runtime::PrivateRequestValidation::malformed;
            }
            return runtime::PrivateRequestValidation::valid;
          },
      .max_request_bytes = config.max_request_bytes,
      .max_concurrent_sessions = 1024U,
      .handshake_timeout = config.handshake_timeout,
      .idle_timeout = config.idle_timeout,
      .maximum_session = config.max_session};
  auto listener =
      runtime::make_runtime_private_listener(io, std::move(listener_config));
  if (!listener) return std::unexpected(RuntimeStartError::admission_open_failed);
  resources->listener = std::move(*listener);

  CanonicalRuntimeDependencies dependencies{
      .private_orders = CanonicalPrivateOrderOperations{.account = *binding}};
  dependencies.validate_secret_and_signer = [resources, config] {
    if (!resources->health_http->start())
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::readiness_publish_failed)};
    resources->lifecycle->start();
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::configuration_validated, 1U, 1U});
    auto initialized = initialize_secret_identity(*resources, config);
    if (!initialized) return initialized;
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::secret_validated, 1U, 1U});
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::signer_validated, 1U, 1U});
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::authentication_validated, 1U, 1U});
    schedule_secret_refresh(resources);
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.validate_account_binding = [resources] {
    if (!resources->refreshing_secret || !resources->account ||
        !resources->refreshing_secret->acquire(
            std::chrono::system_clock::now())) {
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::signer_or_account_mismatch)};
    }
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.open_store_install_epoch = [resources, config] {
    auto opened = persistence::open_sqlite_order_store(
        {.database_path = config.durable_database_path,
         .epoch_ledger_path = config.epoch_ledger_path,
         .account = *resources->account,
         .wall_clock =
             [] {
               return static_cast<std::int64_t>(
                   runtime::unix_time_milliseconds());
             },
         // Do not refresh inside these callbacks: evaluate_and_reserve reads
         // account/market twice (snapshot then compare_and_reserve). Refreshing
         // on each read bumps generation and forces perpetual state_conflict.
         .account_risk_snapshot =
             [source = resources->snapshot_source](std::string_view account) {
               return source->account_risk_snapshot(account);
             },
         .market_risk_snapshot =
             [source = resources->snapshot_source](
                 std::span<const std::int64_t> assets) {
               return source->market_risk_snapshot(assets);
             }});
    if (!opened) {
      std::cerr << "sqlite order store open failed\n";
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::durable_store_unavailable)};
    }
    resources->persistence = std::move(*opened);
    resources->audit = std::make_unique<runtime::AuditAppender>(
        *resources->persistence->audit_sink);
    resources->risk_policies = std::make_unique<risk::RiskPolicyPublisher>();
    auto policy = resources->risk_policies->publish_file(
        config.risk_config_path,
        {.expected_account = config.user,
         .expected_network =
             config.network == runtime::Network::mainnet
                 ? risk::PolicyNetwork::mainnet
                 : risk::PolicyNetwork::testnet,
         .production = config.network == runtime::Network::mainnet,
         .known_assets = {}});
    if (!policy) {
      std::cerr << "risk policy publish failed code="
                << static_cast<int>(policy.error().code) << " path="
                << policy.error().path << std::endl;
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::invalid_configuration)};
    }
    resources->account_projection = std::make_unique<AccountStateProjection>(
        config.user, (*policy)->max_account_state_age());
    resources->projection = std::make_unique<CommittedOrderProjection>();
    resources->risk_control = std::make_unique<risk::RuntimeRiskControl>(
        (*policy)->startup_kill_switch());
    resources->risk_state = std::make_unique<risk::RiskStateAdapter>(
        *resources->persistence->risk_authority);
    resources->risk_service = std::make_unique<risk::RiskService>(
        *resources->risk_policies, *resources->risk_control,
        *resources->risk_state, *resources->risk_state,
        *resources->persistence->risk_audit_sink);
    resources->lease_store = std::make_unique<runtime::AccountLeaseStore>(
        *resources->persistence->lease_durability,
        *resources->persistence->epoch_ledger, resources->clock);
    auto fence = resources->lease_store->prepare_epoch(std::nullopt);
    if (!fence)
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::epoch_or_lease_unavailable)};
    resources->submission_fence =
        std::make_unique<runtime::SubmissionFence>(*resources->lease_store);
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::store_opened, 1U, 1U});
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::audit_validated, 1U, 1U});
    (void)resources->lifecycle->on_event(
        {central::DependencyEvent::Kind::writer_lock_acquired, 1U, 1U});
    // risk_validated / kill_switch_disengaged require the current writer fence;
    // publish them after acquire_writer_lease.
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.acquire_writer_lease = [resources] {
    auto holder = secure_identifier();
    auto boot = secure_identifier();
    if (!holder || !boot)
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::epoch_or_lease_unavailable)};
    auto grant = resources->lease_store->acquire(
        runtime::LeaseHolderId{*holder}, runtime::HostBootId{*boot});
    if (!grant)
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::epoch_or_lease_unavailable)};
    resources->lease_grant = std::move(*grant);
    (void)resources->lifecycle->on_event(
        {.kind = central::DependencyEvent::Kind::writer_lease_acquired,
         .lifecycle_generation = 1U,
         .dependency_generation = 1U,
         .fence_token = resources->lease_grant->token});
    (void)resources->lifecycle->on_event(
        {.kind = central::DependencyEvent::Kind::risk_validated,
         .lifecycle_generation = 1U,
         .dependency_generation = 1U,
         .fence_token = resources->lease_grant->token});
    // Mainnet policy must start killed. HL_DISENGAGE_STARTUP_KILL=1 is the
    // explicit operator gate that clears it after writer lease acquire.
    const char* disengage_env = std::getenv("HL_DISENGAGE_STARTUP_KILL");
    const bool operator_disengage =
        disengage_env != nullptr &&
        runtime::parse_live_orders_enabled(disengage_env);
    if (resources->risk_control) {
      auto snap = resources->risk_control->snapshot();
      if (snap.engaged && operator_disengage) {
        auto principal = central::PrincipalId::parse("operator");
        if (!principal) {
          std::cerr << "startup kill disengage: principal parse failed\n";
          return std::expected<void, RuntimeStartError>{std::unexpected(
              RuntimeStartError::invalid_configuration)};
        }
        auto cleared = resources->risk_control->disengage(
            *principal, "HL_DISENGAGE_STARTUP_KILL", snap.generation);
        if (!cleared) {
          std::cerr << "startup kill disengage failed gen="
                    << snap.generation
                    << " err=" << static_cast<int>(cleared.error())
                    << "\n";
          return std::expected<void, RuntimeStartError>{std::unexpected(
              RuntimeStartError::invalid_configuration)};
        }
        snap = *cleared;
      } else if (snap.engaged) {
        std::cerr << "startup kill remains engaged "
                     "(set HL_DISENGAGE_STARTUP_KILL=1 to clear)\n";
      }
      if (!snap.engaged) {
        (void)resources->lifecycle->on_event(
            {.kind = central::DependencyEvent::Kind::kill_switch_disengaged,
             .lifecycle_generation = 1U,
             .dependency_generation = 1U,
             .fence_token = resources->lease_grant->token});
      }
    }
    schedule_lease_renewal(resources);
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.connect_required_feeds = [resources, config] {
    resources->gateway = std::make_unique<HyperliquidWebSocketGateway>(
        resources->io, resources->lifecycle->write_gate(),
        *resources->submission_fence, make_websocket_config(config));
    resources->io.restart();
    resources->gateway->connect();
    const auto deadline = std::chrono::steady_clock::now() +
                          config.request_timeout;
    for (;;) {
      const auto status = resources->gateway->lifecycle_snapshot().status;
      if (!resources->lease_store->issuance_enabled()) {
        resources->gateway->close();
        return std::expected<void, RuntimeStartError>{std::unexpected(
            RuntimeStartError::epoch_or_lease_unavailable)};
      }
      if (status == WebSocketLifecycle::open) break;
      if (status == WebSocketLifecycle::closing ||
          std::chrono::steady_clock::now() >= deadline) {
        resources->gateway->close();
        return std::expected<void, RuntimeStartError>{std::unexpected(
            RuntimeStartError::upstream_unavailable)};
      }
      resources->io.run_one_for(std::chrono::milliseconds{10});
      if (resources->io.stopped()) resources->io.restart();
    }
    (void)resources->lifecycle->on_event(
        {.kind = central::DependencyEvent::Kind::private_egress_enabled,
         .lifecycle_generation = 1U,
         .dependency_generation = 1U,
         .fence_token = resources->lease_grant->token});
    (void)resources->lifecycle->on_event(
        {.kind = central::DependencyEvent::Kind::upstream_connected,
         .lifecycle_generation = 1U,
         .dependency_generation = 1U,
         .fence_token = resources->lease_grant->token,
         .transport_generation = 1U});
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.run_full_startup_recovery = [resources, config] {
    runtime::startup_recovery::Config recovery{
        .account = config.user,
        .account_binding = *resources->account,
        .fence_token = resources->lease_grant->token,
        .lifecycle_generation = 1U,
        .recovery_generation = 1U,
        .transport_generation = 1U,
        .snapshot_generation = 1U,
        .page_limit = config.recovery_page_limit,
        .maximum_pages = config.recovery_maximum_pages,
        .maximum_reconcile_attempts = config.recovery_maximum_attempts,
        .claim_duration = config.recovery_claim_duration,
        .service_version = sha256_digest("central-engine-runtime"),
        .deployment_id = "central-engine"};
    runtime::startup_recovery::Dependencies recovery_dependencies{
        .store = *resources->persistence->order_store,
        .audit = *resources->audit,
        .order_projection = *resources->projection,
        .account_projection = *resources->account_projection,
        .query = resources->snapshot_source->query(),
        .reconcile =
            [](const SnapshotBundle& bundle,
               std::span<const RecoveryRecord> records,
               const ReconciliationBinding& expected) {
              return prepare_initial_reconciliation(bundle, records, expected);
            },
        .lifecycle_snapshot =
            [resources] { return resources->lifecycle->snapshot(); },
        .publish_lifecycle =
            [resources](const central::DependencyEvent& event) {
              return resources->lifecycle->on_event(event);
            },
        .steady_now = [] { return std::chrono::steady_clock::now(); },
        .unix_now_ms =
            [] {
              return static_cast<std::int64_t>(
                  runtime::unix_time_milliseconds());
            },
        .next_audit_id =
            [] {
              runtime::AuditId id{};
              if (auto value = secure_identifier()) id.bytes = *value;
              return id;
            },
        .canceled = [] { return false; }};
    auto invoke = runtime::startup_recovery::make_startup_recovery_invocation(
        std::move(recovery), std::move(recovery_dependencies));
    const auto recovery_result = invoke();
    if (!recovery_result.succeeded()) {
      std::cerr << "startup recovery failed code="
                << static_cast<int>(recovery_result.code) << " class="
                << static_cast<int>(recovery_result.classification)
                << " pages=" << recovery_result.pages_scanned
                << " records=" << recovery_result.records_scanned
                << std::endl;
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::recovery_incomplete)};
    }
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.publish_readiness = [resources] {
    if (!resources->health->publish_lifecycle_snapshot(
            resources->lifecycle->immutable_snapshot()) ||
        resources->health->response(central::HealthRoute::ready).status != 200)
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::readiness_publish_failed)};
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.open_private_admission = [resources] {
    if (!resources->listener->start())
      return std::expected<void, RuntimeStartError>{std::unexpected(
          RuntimeStartError::admission_open_failed)};
    return std::expected<void, RuntimeStartError>{};
  };
  dependencies.bind_private_submit =
      [resources](RuntimePrivateSubmit submit) {
        *resources->private_submit = std::move(submit);
      };
  dependencies.close_private_admission =
      [resources] { resources->listener->stop(); };
  dependencies.drain_and_classify = [resources] {
    resources->lifecycle->begin_drain(std::chrono::steady_clock::now());
    return true;
  };
  dependencies.close_upstream =
      [resources] { if (resources->gateway) resources->gateway->close(); };
  dependencies.flush_durable_store = [resources] {
    if (!resources->persistence) return false;
    const auto health = resources->persistence->order_store->health();
    return health.writer_lock_held && health.account_binding_valid &&
           health.epoch_ledger_valid && health.schema_valid &&
           health.writable && !health.failure;
  };
  dependencies.release_writer_lease = [resources] {
    if (!resources->lease_store) return false;
    if (!resources->lease_grant) return true;
    auto released = resources->lease_store->release(
        *resources->lease_grant,
        runtime::LeaseReleaseReason::graceful_shutdown);
    if (!released) return false;
    resources->lease_grant.reset();
    return true;
  };
  dependencies.publish_stopped = [resources] {
    (void)resources->health->publish_lifecycle_snapshot(
        resources->lifecycle->immutable_snapshot());
    resources->health_http->stop();
  };
  auto& operations = dependencies.private_orders;
  operations.reserve = [resources](const ReserveCommand& command) {
    if (!resources->persistence)
      return StoreResult<ReserveResult>{std::unexpected(
          StoreError{StoreErrorCode::unavailable,
                     TransactionBoundary::reserve})};
    return resources->persistence->order_store->reserve(*resources->account,
                                                        command);
  };
  operations.evaluate_risk =
      [resources](const risk::OrderIntent& intent,
                  const risk::RiskContext& context)
      -> std::expected<risk::RiskPermit, risk::RiskRejection> {
    if (!resources->risk_service || !resources->snapshot_source)
      return std::unexpected(risk::RiskRejection{
          risk::RiskCode::internal_failure, std::nullopt, std::nullopt, 0U,
          0U});
    const bool cancel =
        std::holds_alternative<risk::CancelIntent>(intent) ||
        std::holds_alternative<risk::BatchCancelIntent>(intent);
    // Cancels bypass exposure/freshness; do not refresh snapshots (a failed
    // post-place refresh was blocking canary cleanup).
    if (!cancel) {
      // Single refresh per evaluate so snapshot + compare_and_reserve share
      // one coherent generation (see account_risk_snapshot wiring above).
      if (auto refreshed = resources->snapshot_source->refresh();
          !refreshed) {
        const auto err = refreshed.error();
        risk::RiskCode code = risk::RiskCode::internal_failure;
        if (err == risk::SnapshotError::account_unavailable)
          code = risk::RiskCode::account_snapshot_unavailable;
        else if (err == risk::SnapshotError::market_unavailable)
          code = risk::RiskCode::market_snapshot_unavailable;
        return std::unexpected(
            risk::RiskRejection{code, std::nullopt, std::nullopt, 0U, 0U});
      }
    }
    // Ingress stamps evaluated_at before reserve/refresh; re-stamp after
    // refresh so account/market observed_at is not treated as future/stale.
    risk::RiskContext evaluated = context;
    evaluated.evaluated_at = std::chrono::steady_clock::now();
    return resources->risk_service->evaluate_and_reserve(intent, evaluated);
  };
  operations.record_risk =
      [resources](const RequestKey& request,
                  const central::FenceToken& fence,
                  const RiskDecisionRecord& decision) {
        return resources->persistence->order_store->record_risk_decision(
            *resources->account, request, fence, decision);
      };
  operations.acquire_submission_authority =
      [resources](const RequestKey& request,
                  const RiskReservationId& reservation,
                  const central::FenceToken& fence)
      -> std::expected<std::unique_ptr<SubmissionAuthority>,
                       PrivateOrderFailure> {
    if (!resources->gateway || !resources->lease_grant)
      return std::unexpected(PrivateOrderFailure::dependency_stale);
    // Writer-lease token must share epoch with the request fence. Counter may
    // match exactly after reserve stamps the lease fence (not allocate anew).
    if (resources->lease_grant->token != fence)
      return std::unexpected(PrivateOrderFailure::dependency_stale);
    auto lifecycle_permit = resources->lifecycle->write_gate().try_acquire();
    if (!lifecycle_permit)
      return std::unexpected(PrivateOrderFailure::dependency_stale);
    auto fenced = resources->submission_fence->issue(
        *resources->lease_grant, lifecycle_permit->lifecycle_generation,
        request, reservation);
    if (!fenced)
      return std::unexpected(PrivateOrderFailure::dependency_stale);
    return std::make_unique<ConcreteSubmissionAuthority>(
        *resources->gateway, resources->lifecycle->write_gate(),
        *resources->submission_fence, std::move(*lifecycle_permit),
        std::move(*fenced));
  };
  operations.sign = [resources, config](std::string_view action)
      -> std::expected<PreparedOrderAction, PrivateOrderFailure> {
    if (!resources->refreshing_secret)
      return std::unexpected(PrivateOrderFailure::signing_failed);
    const auto now = std::chrono::system_clock::now();
    auto lease = resources->refreshing_secret->acquire(now);
    if (!lease)
      return std::unexpected(PrivateOrderFailure::signing_failed);
    auto bytes = lease->bytes(now);
    if (!bytes || bytes->size() != 32U)
      return std::unexpected(PrivateOrderFailure::signing_failed);
    std::string key = secret_hex(*bytes);
    try {
      Secp256k1ActionSigner signer{
          key, config.network == runtime::Network::mainnet
                   ? Secp256k1Network::mainnet
                   : Secp256k1Network::testnet};
      std::fill(key.begin(), key.end(), '\0');
      SignedActionBuilder builder{resources->nonce_allocator, signer};
      auto signed_action = builder.build(action);
      if (!signed_action)
        return std::unexpected(PrivateOrderFailure::signing_failed);
      std::string fingerprint{signed_action->action_json()};
      fingerprint.append(std::to_string(signed_action->nonce()));
      return PreparedOrderAction{
          .payload = signed_action->serialize_http(),
          .signature = {},
          .action_hash = sha256_digest(fingerprint),
          .nonce = signed_action->nonce()};
    } catch (...) {
      std::fill(key.begin(), key.end(), '\0');
      return std::unexpected(PrivateOrderFailure::signing_failed);
    }
  };
  operations.record_pre_submit_failure =
      [resources](const RequestKey& request,
                  const central::FenceToken& fence,
                  const NormalizedOrderOutcome& rejection) {
        return resources->persistence->order_store->record_pre_submit_failure(
            *resources->account, request, fence, rejection);
      };
  operations.arm_submission =
      [resources](const RequestKey& request,
                  const central::FenceToken& fence, Sha256Digest action_hash,
                  std::uint64_t nonce) {
        return resources->persistence->order_store->arm_submission(
            *resources->account, request, fence, action_hash, nonce);
      };
  operations.simulate = [](const CanonicalPrivateOrder& order) {
    return NormalizedOrderOutcome{
        .outcome = CanonicalOrderOutcome::accepted,
        .source = OutcomeSource::simulation,
        .failure_category = OutcomeFailureCategory::none,
        .reason = OutcomeReason::acknowledged,
        .correlation = order.submission_context.correlation,
        .quantities = order.submission_context.requested_quantities,
        .exchange_sequence = std::nullopt,
        .submission_phase = SubmissionPhase::reserved,
        .retryable = false,
        .reconciliation_required = false,
        .simulated = true};
  };
  operations.commit_outcome =
      [resources](NormalizedOrderOutcome outcome,
                  DurableOutcomeSink::Completion completion) {
        resources->persistence->order_store->commit(
            *resources->account, resources->lease_grant->token,
            std::move(outcome), std::move(completion));
      };
  operations.apply_projection =
      [resources](const PersistedOrderOutcome& outcome) {
        return resources->projection->apply(outcome);
      };
  operations.close_readiness = [resources](central::ReadinessReason reason) {
    (void)resources->lifecycle->on_event(
        {.kind = central::DependencyEvent::Kind::coordinator_failed,
         .lifecycle_generation = 1U,
         .dependency_generation = 1U,
         .reason = reason});
    (void)resources->health->publish_lifecycle_snapshot(
        resources->lifecycle->immutable_snapshot());
  };
  operations.retry_durability = [resources](std::function<void()> retry) {
    boost::asio::post(resources->io, std::move(retry));
  };
  return dependencies;
}
std::expected<std::unique_ptr<ProductionRuntime>, runtime::ConfigError>
build_production_runtime(runtime::Config config,
                         CanonicalRuntimeDependencies dependencies) {
  auto validated = runtime::validate_config(config);
  if (!validated) return std::unexpected(validated.error());
  try {
    return std::make_unique<ProductionRuntime>(std::move(config),
                                               std::move(dependencies));
  } catch (...) {
    return std::unexpected(runtime::ConfigError{
        runtime::ConfigErrorCode::invalid_queue, "runtime allocation failed"});
  }
}

}  // namespace hyperliquid::runtime_wiring
