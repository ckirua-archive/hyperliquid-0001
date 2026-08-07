#pragma once

#include "backpressure.hpp"
#include "durable_order_store.hpp"
#include "engine.hpp"
#include "health.hpp"
#include "health_http.hpp"
#include "hyperliquid_http.hpp"
#include "hyperliquid_ws.hpp"
#include "order_state.hpp"
#include "risk.hpp"
#include "runtime.hpp"
#include "startup_lifecycle.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
namespace boost::asio {
class io_context;
}


namespace hyperliquid::runtime_wiring {

[[nodiscard]] central::BackpressureConfig make_backpressure_config(
    const runtime::Config& config) noexcept;
[[nodiscard]] central::EngineConfig make_engine_admission_config(
    const runtime::Config& config);
[[nodiscard]] HttpConfig make_http_config(const runtime::Config& config);
[[nodiscard]] WebSocketConfig make_websocket_config(
    const runtime::Config& config);
[[nodiscard]] central::HealthHttpProviders make_health_http_providers(
    central::HealthState& health,
    central::HealthJsonProvider metrics_json = {});


enum class CanonicalStage : std::uint8_t {
  authenticated_principal,
  durable_reserve,
  idempotent_replay,
  risk_evaluate,
  risk_commit,
  acquire_submission_authority,
  validate_before_sign,
  sign,
  validate_before_arm,
  submit_armed,
  validate_before_enqueue,
  gateway_enqueue,
  normalize,
  durable_outcome_commit,
  projection_apply,
  serialize,
  readiness_closed,
  admission_closed,
  drain_classified,
};

enum class PrivateOrderFailure : std::uint8_t {
  none,
  unauthorized,
  admission_closed,
  busy,
  durable_store_unavailable,
  request_in_progress,
  idempotency_conflict,
  risk_rejected,
  risk_unavailable,
  dependency_stale,
  signing_failed,
  submit_arm_failed,
  durability_unavailable,
  projection_failed,
  transport_disconnected,
  shutdown,
};

struct PreparedOrderAction final {
  std::string payload;
  std::string signature;
  Sha256Digest action_hash;
  std::uint64_t nonce{};
};

struct CanonicalPrivateOrder final {
  central::AuthenticatedConnection authenticated;
  ReserveCommand reservation;
  risk::OrderIntent risk_intent;
  risk::RiskContext risk_context;
  SubmissionContext submission_context;
  std::string canonical_action_json;
};

struct PrivateOrderCompletion final {
  PrivateOrderFailure failure{PrivateOrderFailure::none};
  std::optional<PersistedOrderOutcome> outcome;
  bool close_connection{};
  bool durable_classification{};
};

// Production implementations own a current LifecycleWritePermit and one-use
// FencedSubmissionPermit. validate() checks both without consuming them.
// enqueue() moves those exact proofs and the supplied SubmissionToken into the
// gateway's sole proof-bound overload. There is no payload-only bypass.
class SubmissionAuthority {
 public:
  using Outcome = std::function<void(NormalizedOrderOutcome)>;
  virtual ~SubmissionAuthority() = default;
  [[nodiscard]] virtual bool validate() const noexcept = 0;
  virtual void enqueue(PreparedOrderAction action, SubmissionContext context,
                       SubmissionToken token, Outcome completion) = 0;
};

using DurabilityRetry = std::function<void(std::function<void()>)>;

// Production binds these operations to DurableOrderStore, RiskService,
// AccountLeaseStore/SubmissionFence, LifecycleWriteGate, the signer, the
// CommittedOrderProjection, and Engine's sole serialize_client_outcome path.
struct CanonicalPrivateOrderOperations final {
  AccountBinding account;
  std::function<StoreResult<ReserveResult>(const ReserveCommand&)> reserve;
  std::function<std::expected<risk::RiskPermit, risk::RiskRejection>(
      const risk::OrderIntent&, const risk::RiskContext&)>
      evaluate_risk;
  std::function<StoreResult<MutationResult>(
      const RequestKey&, const central::FenceToken&, const RiskDecisionRecord&)>
      record_risk;
  std::function<std::expected<std::unique_ptr<SubmissionAuthority>,
                             PrivateOrderFailure>(
      const RequestKey&, const RiskReservationId&,
      const central::FenceToken&)>
      acquire_submission_authority;
  std::function<std::expected<PreparedOrderAction, PrivateOrderFailure>(
      std::string_view)> sign;
  std::function<StoreResult<MutationResult>(
      const RequestKey&, const central::FenceToken&,
      const NormalizedOrderOutcome&)>
      record_pre_submit_failure;
  std::function<StoreResult<ArmResult>(
      const RequestKey&, const central::FenceToken&, Sha256Digest,
      std::uint64_t)>
      arm_submission;
  std::function<NormalizedOrderOutcome(const CanonicalPrivateOrder&)> simulate;
  std::function<void(NormalizedOrderOutcome, DurableOutcomeSink::Completion)>
      commit_outcome;
  std::function<ProjectionApplyResult(const PersistedOrderOutcome&)>
      apply_projection;
  std::function<void(central::ReadinessReason)> close_readiness;
  DurabilityRetry retry_durability;
  std::function<void(CanonicalStage)> trace;
};

class SerializedPrivateOrderOrchestrator final {
 public:
  using Completion = std::function<void(PrivateOrderCompletion)>;

  SerializedPrivateOrderOrchestrator(
      CanonicalPrivateOrderOperations operations,
      std::size_t durability_retry_limit, bool live_orders_enabled = true);
  ~SerializedPrivateOrderOrchestrator();
  SerializedPrivateOrderOrchestrator(
      const SerializedPrivateOrderOrchestrator&) = delete;
  SerializedPrivateOrderOrchestrator& operator=(
      const SerializedPrivateOrderOrchestrator&) = delete;

  [[nodiscard]] bool submit(CanonicalPrivateOrder order,
                            Completion completion);
  void close_admission() noexcept;
  [[nodiscard]] bool admission_open() const noexcept;
  [[nodiscard]] bool request_in_flight() const noexcept;
  [[nodiscard]] std::uint64_t accepted_count() const noexcept;
  [[nodiscard]] std::uint64_t classified_count() const noexcept;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

enum class RuntimeStartError : std::uint8_t {
  invalid_configuration,
  secret_unavailable,
  signer_or_account_mismatch,
  durable_store_unavailable,
  epoch_or_lease_unavailable,
  upstream_unavailable,
  recovery_incomplete,
  readiness_publish_failed,
  admission_open_failed,
};

using StartupStep =
    std::function<std::expected<void, RuntimeStartError>()>;
// The recovery owner supplies this invocation; its DTOs are not re-declared.
using StartupRecoveryInvocation = StartupStep;

using RuntimePrivateSubmit =
    std::function<bool(CanonicalPrivateOrder,
                       SerializedPrivateOrderOrchestrator::Completion)>;

struct CanonicalRuntimeDependencies final {
  StartupStep validate_secret_and_signer;
  StartupStep validate_account_binding;
  StartupStep open_store_install_epoch;
  StartupStep acquire_writer_lease;
  StartupStep connect_required_feeds;
  StartupRecoveryInvocation run_full_startup_recovery;
  StartupStep publish_readiness;
  StartupStep open_private_admission;
  // Composition-owned listener binds only to this canonical submitter. It is
  // installed by ProductionRuntime before any admission callback can run.
  std::function<void(RuntimePrivateSubmit)> bind_private_submit;

  std::function<void()> close_private_admission;
  std::function<bool()> drain_and_classify;
  std::function<void()> close_upstream;
  std::function<bool()> flush_durable_store;
  std::function<bool()> release_writer_lease;
  std::function<void()> publish_stopped;

  CanonicalPrivateOrderOperations private_orders;
  std::function<void(CanonicalStage)> trace;
};
[[nodiscard]] std::expected<CanonicalRuntimeDependencies, RuntimeStartError>
build_canonical_runtime_dependencies(boost::asio::io_context& io,
                                     const runtime::Config& config);



struct ShutdownSnapshot final {
  bool admission_closed{};
  bool all_accepted_classified{};
  bool upstream_closed{};
  bool store_flushed{};
  bool writer_lease_released{};
  bool stopped{};
  [[nodiscard]] bool clean() const noexcept {
    return admission_closed && all_accepted_classified && upstream_closed &&
           store_flushed && writer_lease_released && stopped;
  }
};

class ProductionRuntime final {
 public:
  ProductionRuntime(runtime::Config config,
                    CanonicalRuntimeDependencies dependencies);
  ~ProductionRuntime();
  ProductionRuntime(const ProductionRuntime&) = delete;
  ProductionRuntime& operator=(const ProductionRuntime&) = delete;

  [[nodiscard]] std::expected<void, RuntimeStartError> start();
  [[nodiscard]] bool submit(CanonicalPrivateOrder order,
                            SerializedPrivateOrderOrchestrator::Completion
                                completion);
  void begin_shutdown() noexcept;
  [[nodiscard]] bool finish_shutdown() noexcept;
  [[nodiscard]] ShutdownSnapshot shutdown_snapshot() const noexcept;
  [[nodiscard]] bool serving() const noexcept;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

[[nodiscard]] std::expected<std::unique_ptr<ProductionRuntime>,
                            runtime::ConfigError>
build_production_runtime(runtime::Config config,
                         CanonicalRuntimeDependencies dependencies);

}  // namespace hyperliquid::runtime_wiring
