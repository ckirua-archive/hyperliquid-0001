#ifndef HYPERLIQUID_RUNTIME_STARTUP_RECOVERY_CPP_INCLUDED
#define HYPERLIQUID_RUNTIME_STARTUP_RECOVERY_CPP_INCLUDED

#include "account_state.hpp"
#include "audit.hpp"
#include "order_state.hpp"
#include "reconciliation.hpp"
#include "startup_lifecycle.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace hyperliquid::runtime::startup_recovery {

enum class FailureClass : std::uint8_t {
  none,
  transient,
  permanent,
  blocking_uncertainty,
  canceled,
};

enum class FailureCode : std::uint8_t {
  none,
  invalid_configuration,
  account_binding_mismatch,
  writer_not_current,
  stale_lifecycle_generation,
  stale_transport_generation,
  pagination_contract,
  page_cap_exceeded,
  attempt_cap_exceeded,
  store_list_failed,
  store_claim_failed,
  recovery_unowned,
  query_failed,
  reconciliation_failed,
  audit_failed,
  outcome_commit_failed,
  checkpoint_failed,
  projection_failed,
  unresolved_evidence,
  canceled,
  dependency_exception,
};

struct RunResult final {
  FailureClass classification{FailureClass::none};
  FailureCode code{FailureCode::none};
  std::size_t pages_scanned{};
  std::size_t records_scanned{};
  std::size_t records_claimed{};
  std::size_t outcomes_committed{};
  std::size_t projections_applied{};
  bool complete_scan{};
  bool checkpoint_committed{};
  bool unresolved_blocking{};

  [[nodiscard]] bool succeeded() const noexcept {
    return classification == FailureClass::none && complete_scan &&
           checkpoint_committed && !unresolved_blocking;
  }
  [[nodiscard]] bool retryable() const noexcept {
    return classification == FailureClass::transient ||
           classification == FailureClass::blocking_uncertainty;
  }
};

using SnapshotQuery = std::function<std::expected<SnapshotBundle, ReconciliationError>(
    std::string_view, const AccountBinding&, std::span<const RecoveryRecord>,
    std::uint64_t, std::size_t, std::size_t)>;
using Reconcile = std::function<std::expected<InitialReconciliation,
                                              ReconciliationError>(
    const SnapshotBundle&, std::span<const RecoveryRecord>,
    const ReconciliationBinding&)>;
using LifecycleSnapshotRead = std::function<central::LifecycleSnapshot()>;
using LifecyclePublish =
    std::function<central::EventDisposition(const central::DependencyEvent&)>;

struct Config final {
  std::string account;
  AccountBinding account_binding;
  central::FenceToken fence_token;
  std::uint64_t lifecycle_generation{};
  std::uint64_t recovery_generation{};
  std::uint64_t transport_generation{};
  std::uint64_t snapshot_generation{};
  std::size_t page_limit{64U};
  std::size_t maximum_pages{16U};
  std::uint32_t maximum_reconcile_attempts{8U};
  std::chrono::milliseconds claim_duration{30'000};
  Sha256Digest service_version;
  std::string deployment_id;
};

struct Dependencies final {
  DurableOrderStore& store;
  AuditAppender& audit;
  CommittedOrderProjection& order_projection;
  AccountStateProjection& account_projection;
  SnapshotQuery query;
  Reconcile reconcile;
  LifecycleSnapshotRead lifecycle_snapshot;
  LifecyclePublish publish_lifecycle;
  std::function<std::chrono::steady_clock::time_point()> steady_now;
  std::function<std::int64_t()> unix_now_ms;
  std::function<AuditId()> next_audit_id;
  std::function<bool()> canceled;
};

namespace detail {

[[nodiscard]] constexpr bool nonzero(const central::FenceToken& token) noexcept {
  return token.fence_epoch != 0U && token.fence_counter != 0U;
}

[[nodiscard]] constexpr int recovery_status_rank(
    DurableRequestStatus status) noexcept {
  switch (status) {
    case DurableRequestStatus::accepted: return 0;
    case DurableRequestStatus::submit_armed: return 1;
    case DurableRequestStatus::uncertain: return 2;
    default: return 3;
  }
}

[[nodiscard]] auto position_key(const RecoveryPosition& position) {
  return std::tuple{recovery_status_rank(position.status),
                    position.next_reconcile_at_ms.value_or(
                        std::numeric_limits<std::int64_t>::min()),
                    std::string{position.request.principal_id.value()},
                    std::string{position.request.request_id.value()}};
}

[[nodiscard]] RecoveryPosition position_of(const RecoveryRecord& record) {
  return RecoveryPosition{record.status, record.next_reconcile_at_ms,
                          record.request};
}

[[nodiscard]] bool eligible(const RecoveryRecord& record) noexcept {
  if (record.status != DurableRequestStatus::submit_armed &&
      record.status != DurableRequestStatus::uncertain &&
      record.status != DurableRequestStatus::accepted) {
    return false;
  }
  if (record.request.principal_id != record.client_order.principal_id ||
      !record.action_hash || record.attempt_no != 1U ||
      !record.submitted_at_ms) {
    return false;
  }
  if (!record.outcome)
    return record.status == DurableRequestStatus::submit_armed;
  const auto& outcome = record.outcome->normalized;
  if (outcome.correlation.principal_id != record.request.principal_id ||
      outcome.correlation.request_id != record.request.request_id.value() ||
      outcome.correlation.client_order_id !=
          record.client_order.client_order_id.value()) {
    return false;
  }
  if (record.status == DurableRequestStatus::accepted)
    return outcome.outcome == CanonicalOrderOutcome::accepted;
  if (record.status == DurableRequestStatus::uncertain)
    return outcome.outcome == CanonicalOrderOutcome::indeterminate;
  return false;
}

[[nodiscard]] DurableRequestStatus outcome_status(
    CanonicalOrderOutcome outcome) noexcept {
  if (outcome == CanonicalOrderOutcome::indeterminate)
    return DurableRequestStatus::uncertain;
  if (outcome == CanonicalOrderOutcome::rejected)
    return DurableRequestStatus::upstream_rejected;
  return DurableRequestStatus::accepted;
}

[[nodiscard]] AuditAction audit_action(Operation operation) noexcept {
  return operation == Operation::place_order ? AuditAction::place
                                              : AuditAction::cancel;
}

[[nodiscard]] FailureClass store_failure_class(StoreErrorCode code) noexcept {
  switch (code) {
    case StoreErrorCode::busy:
    case StoreErrorCode::io:
    case StoreErrorCode::unavailable: return FailureClass::transient;
    case StoreErrorCode::full:
    case StoreErrorCode::corrupt:
    case StoreErrorCode::account_mismatch:
    case StoreErrorCode::stale_fence:
    case StoreErrorCode::invalid_transition:
    case StoreErrorCode::invalid_record:
    case StoreErrorCode::divergent_outcome: return FailureClass::permanent;
  }
  return FailureClass::permanent;
}


}  // namespace detail

class Coordinator final {
 public:
  Coordinator(Config config, Dependencies dependencies)
      : config_(std::move(config)), dependencies_(std::move(dependencies)),
        current_fence_(config_.fence_token) {}

  [[nodiscard]] RunResult run() noexcept {
    RunResult result;
    try {
      if (is_canceled()) return canceled(std::move(result));
      if (!valid_configuration())
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::invalid_configuration);
      if (dependencies_.store.account_binding() != config_.account_binding)
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::account_binding_mismatch);
      if (!current_dependencies())
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::writer_not_current);

      auto pending = dependencies_.audit.pending_recovery_projection(
          config_.account_binding,
          AuditFailureSemantics::remove_readiness_until_recovered);
      if (!pending) {
        return fail(std::move(result), FailureClass::transient,
                    FailureCode::projection_failed);
      }
      if (pending->checkpoint_fence != central::FenceToken{}) {
        std::uint64_t durable_sequence = 0U;
        for (const auto& outcome : pending->outcomes) {
          const ProjectionApplyResult disposition =
              dependencies_.order_projection.apply(outcome);
          if (disposition != ProjectionApplyResult::applied &&
              disposition != ProjectionApplyResult::duplicate) {
            return fail(std::move(result), FailureClass::permanent,
                        FailureCode::projection_failed);
          }
          durable_sequence =
              std::max(durable_sequence, outcome.durable_sequence);
          ++result.projections_applied;
        }
        auto acknowledged =
            dependencies_.audit.acknowledge_recovery_projection(
                config_.account_binding, pending->checkpoint_fence,
                pending->snapshot_generation, durable_sequence,
                AuditFailureSemantics::remove_readiness_until_recovered);
        if (!acknowledged) {
          return fail(std::move(result), FailureClass::transient,
                      FailureCode::projection_failed);
        }
      }

      std::vector<RecoveryRecord> owned;
      bool unowned = false;
      bool attempt_exhausted = false;
      RecoveryCursor cursor;
      std::optional<RecoveryPosition> prior_position;

      while (true) {
        if (is_canceled()) return canceled(std::move(result));
        if (result.pages_scanned == config_.maximum_pages) {
          return fail(std::move(result), FailureClass::permanent,
                      FailureCode::page_cap_exceeded);
        }
        auto page = dependencies_.store.list_recovery_work(
            config_.account_binding, cursor, config_.page_limit);
        ++result.pages_scanned;
        if (!page) {
          return fail(std::move(result),
                      detail::store_failure_class(page.error().code),
                      FailureCode::store_list_failed);
        }
        if (page->records.size() > config_.page_limit ||
            (page->records.empty() && page->next)) {
          return fail(std::move(result), FailureClass::permanent,
                      FailureCode::pagination_contract);
        }

        for (const RecoveryRecord& record : page->records) {
          ++result.records_scanned;
          const RecoveryPosition position = detail::position_of(record);
          if ((prior_position &&
               !(detail::position_key(*prior_position) <
                 detail::position_key(position))) ||
              !detail::eligible(record)) {
            return fail(std::move(result), FailureClass::permanent,
                        FailureCode::pagination_contract);
          }
          prior_position = position;
          if (record.reconcile_attempts >=
              config_.maximum_reconcile_attempts) {
            attempt_exhausted = true;
            unowned = true;
            continue;
          }
          if (is_canceled()) return canceled(std::move(result));
          const std::int64_t now_ms = dependencies_.unix_now_ms();
          if (now_ms > std::numeric_limits<std::int64_t>::max() -
                           config_.claim_duration.count()) {
            return fail(std::move(result), FailureClass::permanent,
                        FailureCode::invalid_configuration);
          }
          auto claimed = dependencies_.store.claim_reconciliation(
              config_.account_binding, record.request, record.fence, now_ms,
              now_ms + config_.claim_duration.count());
          if (!claimed) {
            return fail(std::move(result),
                        detail::store_failure_class(claimed.error().code),
                        FailureCode::store_claim_failed);
          }
          if (claimed->code != ClaimCode::claimed) {
            unowned = true;
            continue;
          }
          ++result.records_claimed;
          // A reconciliation claim is request-local bounded ownership. It does
          // not advance the account lifecycle/lease fence.
          const StoreHealth after_claim = dependencies_.store.health();
          if (!healthy_at_fence(after_claim, current_fence_)) {
            return fail(std::move(result), FailureClass::permanent,
                        FailureCode::writer_not_current);
          }
          owned.push_back(std::move(claimed->current));
        }

        if (!page->next) break;
        if (page->records.empty() ||
            page->next->after !=
                std::optional<RecoveryPosition>{
                    detail::position_of(page->records.back())}) {
          return fail(std::move(result), FailureClass::permanent,
                      FailureCode::pagination_contract);
        }
        cursor = *page->next;
      }
      result.complete_scan = true;

      if (unowned) {
        result.unresolved_blocking = true;
        (void)publish(central::DependencyEvent::Kind::recovery_work_unowned,
                      central::ReadinessReason::recovery_work_unowned);
        return fail(std::move(result),
                    attempt_exhausted ? FailureClass::blocking_uncertainty
                                      : FailureClass::transient,
                    attempt_exhausted ? FailureCode::attempt_cap_exceeded
                                      : FailureCode::recovery_unowned,
                    false);
      }
      if (is_canceled()) return canceled(std::move(result));

      auto bundle = dependencies_.query(
          config_.account, config_.account_binding, owned,
          config_.transport_generation, reconciliation_max_page_limit,
          reconciliation_max_pages);
      if (!bundle) {
        return fail(std::move(result), query_failure_class(bundle.error().code),
                    FailureCode::query_failed);
      }
      if (is_canceled()) return canceled(std::move(result));

      const ReconciliationBinding expected{
          config_.account, config_.account_binding,
          config_.transport_generation, config_.snapshot_generation};
      auto prepared = dependencies_.reconcile
                          ? dependencies_.reconcile(*bundle, owned, expected)
                          : prepare_initial_reconciliation(*bundle, owned,
                                                           expected);
      if (!prepared) {
        return fail(std::move(result),
                    reconciliation_failure_class(prepared.error().code),
                    FailureCode::reconciliation_failed);
      }
      if (prepared->recovered_requests.size() != owned.size() ||
          prepared->snapshot_generation != config_.snapshot_generation) {
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::reconciliation_failed);
      }

      std::vector<RecoveryOutcomeWrite> definitive;
      std::vector<RecoveryAmbiguityWrite> ambiguities;
      std::vector<AuditEvent> definitive_audits;
      std::vector<AuditEvent> ambiguity_audits;
      definitive.reserve(owned.size());
      ambiguities.reserve(owned.size());
      definitive_audits.reserve(owned.size());
      ambiguity_audits.reserve(owned.size());
      bool unresolved = !prepared->reconciliation_complete;
      for (std::size_t index = 0U; index < owned.size(); ++index) {
        if (is_canceled()) return canceled(std::move(result));
        const auto& reconciled = prepared->recovered_requests[index];
        if (reconciled.request != owned[index].request ||
            reconciled.client_order != owned[index].client_order) {
          return fail(std::move(result), FailureClass::permanent,
                      FailureCode::reconciliation_failed);
        }
        const bool terminal_definitive =
            reconciled.definitive && reconciled.durable_evidence &&
            reconciled.outcome.outcome != CanonicalOrderOutcome::accepted &&
            reconciled.outcome.outcome != CanonicalOrderOutcome::indeterminate;
        unresolved = unresolved || !terminal_definitive;
        if (terminal_definitive) {
          definitive.push_back(
              {owned[index].request, owned[index].fence, reconciled.outcome,
               *reconciled.durable_evidence});
          definitive_audits.push_back(audit_event(owned[index], reconciled));
        } else {
          ambiguities.push_back(
              {owned[index].request, owned[index].fence,
               reconciled.durable_evidence, dependencies_.unix_now_ms()});
          ambiguity_audits.push_back(audit_event(owned[index], reconciled));
        }
      }

      if (!current_dependencies())
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::writer_not_current);
      if (!publish(central::DependencyEvent::Kind::recovery_scan_completed,
                   std::nullopt)) {
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::stale_lifecycle_generation, false);
      }

      std::vector<AuditEvent> audits;
      audits.reserve(definitive_audits.size() + ambiguity_audits.size());
      audits.insert(audits.end(),
                    std::make_move_iterator(definitive_audits.begin()),
                    std::make_move_iterator(definitive_audits.end()));
      audits.insert(audits.end(),
                    std::make_move_iterator(ambiguity_audits.begin()),
                    std::make_move_iterator(ambiguity_audits.end()));
      RecoveryCheckpointWrite recovery{
          .account = config_.account_binding,
          .full_fence = current_fence_,
          .lifecycle_generation = config_.lifecycle_generation,
          .transport_generation = config_.transport_generation,
          .snapshot_generation = config_.snapshot_generation,
          .exchange_watermark = bundle->exchange_watermark,
          .fetched_at = bundle->fetched_at,
          .account_state = prepared->account_state,
          .reconciliation_complete = !unresolved,
          .baseline = owned,
          .outcomes = std::move(definitive),
          .ambiguities = std::move(ambiguities)};
      auto committed = dependencies_.audit.append_recovery(
          recovery, audits,
          AuditFailureSemantics::remove_readiness_until_recovered);
      if (!committed) {
        (void)publish(central::DependencyEvent::Kind::snapshot_failed,
                      central::ReadinessReason::recovery_checkpoint_failed);
        return fail(
            std::move(result),
            committed.error().code == AuditFailureCode::sink_unavailable
                ? FailureClass::transient
                : FailureClass::permanent,
            FailureCode::checkpoint_failed, false);
      }
      result.outcomes_committed = committed->outcomes.size();
      result.checkpoint_committed = true;

      std::uint64_t projection_watermark = 0U;
      for (const PersistedOrderOutcome& outcome : committed->outcomes) {
        const ProjectionApplyResult disposition =
            dependencies_.order_projection.apply(outcome);
        if (disposition != ProjectionApplyResult::applied &&
            disposition != ProjectionApplyResult::duplicate) {
          (void)publish(central::DependencyEvent::Kind::projection_lagged,
                        central::ReadinessReason::projection_lagged);
          return fail(std::move(result), FailureClass::permanent,
                      FailureCode::projection_failed, false);
        }
        projection_watermark =
            std::max(projection_watermark, outcome.durable_sequence);
        ++result.projections_applied;
      }
      auto account_applied = dependencies_.account_projection.apply(
          prepared->account_state, dependencies_.steady_now());
      if (!account_applied) {
        (void)publish(central::DependencyEvent::Kind::projection_lagged,
                      central::ReadinessReason::projection_lagged);
        return fail(std::move(result), FailureClass::transient,
                    FailureCode::projection_failed, false);
      }
      auto projection_acknowledged =
          dependencies_.audit.acknowledge_recovery_projection(
              config_.account_binding, current_fence_,
              config_.snapshot_generation, projection_watermark,
              AuditFailureSemantics::remove_readiness_until_recovered);
      if (!projection_acknowledged) {
        (void)publish(central::DependencyEvent::Kind::projection_lagged,
                      central::ReadinessReason::projection_lagged);
        return fail(std::move(result), FailureClass::transient,
                    FailureCode::projection_failed, false);
      }

      if (unresolved) {
        result.unresolved_blocking = true;
        (void)publish(
            central::DependencyEvent::Kind::recovery_work_unresolved,
            central::ReadinessReason::recovery_work_unresolved);
        result.classification = FailureClass::blocking_uncertainty;
        result.code = FailureCode::unresolved_evidence;
        return result;
      }

      if (!publish(central::DependencyEvent::Kind::projection_current,
                   std::nullopt) ||
          !publish(central::DependencyEvent::Kind::snapshot_committed,
                   std::nullopt)) {
        return fail(std::move(result), FailureClass::permanent,
                    FailureCode::stale_lifecycle_generation, false);
      }
      return result;
    } catch (...) {
      return fail(std::move(result), FailureClass::transient,
                  FailureCode::dependency_exception);
    }
  }

 private:
  [[nodiscard]] bool valid_configuration() const noexcept {
    return !config_.account.empty() && detail::nonzero(config_.fence_token) &&
           config_.lifecycle_generation != 0U &&
           config_.recovery_generation != 0U &&
           config_.transport_generation != 0U &&
           config_.snapshot_generation != 0U && config_.page_limit != 0U &&
           config_.page_limit <= reconciliation_max_page_limit &&
           config_.maximum_pages != 0U &&
           config_.maximum_pages <= reconciliation_max_pages &&
           config_.maximum_reconcile_attempts != 0U &&
           config_.claim_duration.count() > 0 &&
           config_.claim_duration <= std::chrono::hours{24} &&
           !config_.deployment_id.empty() && dependencies_.query &&
           dependencies_.lifecycle_snapshot &&
           dependencies_.publish_lifecycle && dependencies_.steady_now &&
           dependencies_.unix_now_ms && dependencies_.next_audit_id;
  }

  [[nodiscard]] bool healthy_at_fence(
      const StoreHealth& health,
      const central::FenceToken& expected_fence) const noexcept {
    return health.writer_lock_held && health.account_binding_valid &&
           health.epoch_ledger_valid && health.schema_valid && health.writable &&
           !health.failure && health.current_fence == expected_fence;
  }

  [[nodiscard]] bool current_dependencies(bool require_lifecycle_fence = true) {
    const StoreHealth health = dependencies_.store.health();
    if (!healthy_at_fence(health, current_fence_)) return false;
    const central::LifecycleSnapshot lifecycle =
        dependencies_.lifecycle_snapshot();
    if (lifecycle.guards.lifecycle_generation !=
            config_.lifecycle_generation ||
        lifecycle.guards.transport_generation !=
            config_.transport_generation ||
        !lifecycle.guards.writer_lock_held ||
        !lifecycle.guards.writer_lease_held ||
        !lifecycle.guards.fence_current ||
        !lifecycle.guards.store_healthy) {
      return false;
    }
    return !require_lifecycle_fence ||
           lifecycle.guards.fence_token == current_fence_;
  }

  [[nodiscard]] bool is_canceled() const {
    return dependencies_.canceled && dependencies_.canceled();
  }

  [[nodiscard]] static FailureClass query_failure_class(
      ReconciliationErrorCode code) noexcept {
    switch (code) {
      case ReconciliationErrorCode::incomplete_snapshot:
        return FailureClass::transient;
      case ReconciliationErrorCode::invalid_binding:
      case ReconciliationErrorCode::account_mismatch:
      case ReconciliationErrorCode::stale_transport_generation:
      case ReconciliationErrorCode::invalid_snapshot_generation:
      case ReconciliationErrorCode::pagination_limit_exceeded:
      case ReconciliationErrorCode::oversized_bundle:
      case ReconciliationErrorCode::invalid_recovery_record:
      case ReconciliationErrorCode::duplicate_recovery_record:
      case ReconciliationErrorCode::invalid_snapshot_identity:
      case ReconciliationErrorCode::contradictory_evidence:
      case ReconciliationErrorCode::invalid_sequence:
      case ReconciliationErrorCode::normalization_failure:
        return FailureClass::permanent;
    }
    return FailureClass::permanent;
  }

  [[nodiscard]] static FailureClass reconciliation_failure_class(
      ReconciliationErrorCode code) noexcept {
    return query_failure_class(code);
  }

  [[nodiscard]] AuditEvent audit_event(
      const RecoveryRecord& record,
      const ReconciledRecoveryRecord& reconciled) const {
    const bool terminal_definitive =
        reconciled.definitive && reconciled.durable_evidence &&
        reconciled.outcome.outcome != CanonicalOrderOutcome::accepted &&
        reconciled.outcome.outcome != CanonicalOrderOutcome::indeterminate;
    std::optional<NormalizedOrderOutcome> audited_outcome;
    if (terminal_definitive) {
      audited_outcome = reconciled.outcome;
    } else {
      auto ambiguity = reconciled.outcome;
      ambiguity.outcome = CanonicalOrderOutcome::indeterminate;
      ambiguity.source = OutcomeSource::reconciliation;
      ambiguity.failure_category = OutcomeFailureCategory::reconciliation;
      ambiguity.reason = OutcomeReason::reconciliation_unresolved;
      ambiguity.retryable = false;
      ambiguity.reconciliation_required = true;
      ambiguity.simulated = false;
      audited_outcome = std::move(ambiguity);
    }
    AuditEvent event{
        .audit_id = dependencies_.next_audit_id(),
        .event_type = terminal_definitive
                          ? AuditEventType::reconciliation_correction
                          : AuditEventType::reconciliation_ambiguity,
        .account = config_.account_binding,
        .principal_id = record.request.principal_id,
        .request_id = record.request.request_id,
        .client_order_id = record.client_order.client_order_id,
        .reservation_id = std::nullopt,
        .fence = record.fence,
        .lease_holder = std::nullopt,
        .host_boot = std::nullopt,
        .lease_release_reason = std::nullopt,
        .action = detail::audit_action(record.operation),
        .decision = terminal_definitive ? AuditDecision::completed
                                        : AuditDecision::failed,
        .risk_code = std::nullopt,
        .policy_generation = std::nullopt,
        .lifecycle_generation = config_.lifecycle_generation,
        .lease_generation = std::nullopt,
        // Audit transport_generation is correlated to transport request ID by
        // the frozen audit contract, not to the upstream connection generation.
        .transport_generation = std::nullopt,
        .snapshot_generation = config_.snapshot_generation,
        .request_state_before = record.status,
        .request_state_after =
            terminal_definitive
                ? std::optional{detail::outcome_status(
                      reconciled.outcome.outcome)}
                : std::optional{record.status},
        .client_order_state_before = std::nullopt,
        .client_order_state_after = std::nullopt,
        .risk_state_before = std::nullopt,
        .risk_state_after = std::nullopt,
        .canonical_outcome = std::move(audited_outcome),
        .service_version = config_.service_version,
        .deployment_id = config_.deployment_id,
        .details = {{AuditDetailKey::recovery_source, "startup"},
                    {AuditDetailKey::reconciliation_result,
                     terminal_definitive ? "definitive" : "unresolved"}},
    };
    return event;
  }

  [[nodiscard]] bool publish(
      central::DependencyEvent::Kind kind,
      std::optional<central::ReadinessReason> reason) noexcept {
    if (!dependencies_.publish_lifecycle) return false;
    central::DependencyEvent event{
        .kind = kind,
        .lifecycle_generation = config_.lifecycle_generation,
        .dependency_generation = config_.recovery_generation,
        .fence_token = current_fence_,
        .transport_generation = config_.transport_generation,
        .snapshot_generation = config_.snapshot_generation,
        .reason = reason,
    };
    try {
      return dependencies_.publish_lifecycle(event) ==
             central::EventDisposition::applied;
    } catch (...) {
      return false;
    }
  }

  [[nodiscard]] RunResult canceled(RunResult result) {
    result.classification = FailureClass::canceled;
    result.code = FailureCode::canceled;
    return result;
  }

  [[nodiscard]] RunResult fail(RunResult result, FailureClass classification,
                               FailureCode code,
                               bool publish_failure = true) {
    result.classification = classification;
    result.code = code;
    if (publish_failure) {
      (void)publish(central::DependencyEvent::Kind::recovery_failed,
                    central::ReadinessReason::recovery_failed);
    }
    return result;
  }

  Config config_;
  Dependencies dependencies_;
  central::FenceToken current_fence_;
};

}  // namespace hyperliquid::runtime::startup_recovery

#endif
