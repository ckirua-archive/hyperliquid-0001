#include "startup_recovery.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <iterator>
#include <optional>
#include <tuple>
#include <string>
#include <utility>
#include <nlohmann/json.hpp>
#include <openssl/sha.h>

#include <vector>

namespace hyperliquid::runtime::startup_recovery {
bool RunResult::succeeded() const noexcept {
  return classification == FailureClass::none && complete_scan &&
         checkpoint_committed && !unresolved_blocking;
}

bool RunResult::retryable() const noexcept {
  return classification == FailureClass::transient ||
         classification == FailureClass::blocking_uncertainty;
}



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


namespace {

using Json = nlohmann::json;

ReconciliationError snapshot_failure(ReconciliationErrorCode code,
                                     std::string_view message) {
  return ReconciliationError{code, std::nullopt, std::string{message}};
}

std::optional<std::string> exact_string(const Json& object,
                                        std::string_view key) {
  const auto found = object.find(key);
  if (found == object.end() || !found->is_string()) return std::nullopt;
  return found->get<std::string>();
}

std::optional<std::uint64_t> exact_u64(const Json& object,
                                       std::string_view key) {
  const auto found = object.find(key);
  if (found == object.end() || !found->is_number_unsigned()) return std::nullopt;
  const auto value = found->get<std::uint64_t>();
  return value == 0U ? std::nullopt : std::optional{value};
}

std::optional<risk::SignedDecimal18> signed_decimal(std::string_view text) {
  risk::DecimalSign sign = risk::DecimalSign::positive;
  if (!text.empty() && text.front() == '-') {
    sign = risk::DecimalSign::negative;
    text.remove_prefix(1U);
  }
  auto magnitude = risk::parse_nonnegative_decimal18(text);
  if (!magnitude) return std::nullopt;
  if (magnitude->units == 0U) sign = risk::DecimalSign::zero;
  auto result =
      risk::SignedDecimal18::from_sign_and_magnitude(sign, *magnitude);
  if (!result) return std::nullopt;
  return *result;
}

std::string canonical_decimal(risk::Decimal18 value) {
  std::string digits = value.units.convert_to<std::string>();
  if (digits.size() <= 18U)
    digits.insert(0U, 19U - digits.size(), '0');
  digits.insert(digits.size() - 18U, 1U, '.');
  while (digits.back() == '0') digits.pop_back();
  if (digits.back() == '.') digits.pop_back();
  const auto first = digits.find_first_not_of('0');
  if (first == std::string::npos) return "0";
  if (digits[first] == '.') return "0" + digits.substr(first);
  return digits.substr(first);
}

std::optional<OutcomeQuantities> exact_quantities(const Json& order) {
  const auto quantity_text = exact_string(order, "origSz");
  const auto remaining_text = exact_string(order, "sz");
  if (!quantity_text || !remaining_text) return std::nullopt;
  const auto quantity = risk::parse_nonnegative_decimal18(*quantity_text);
  const auto remaining = risk::parse_nonnegative_decimal18(*remaining_text);
  if (!quantity || !remaining || *remaining > *quantity) return std::nullopt;
  const auto filled = risk::checked_subtract(*quantity, *remaining);
  if (!filled) return std::nullopt;
  auto canonical_quantity = parse_decimal_quantity(canonical_decimal(*quantity));
  auto canonical_filled = parse_decimal_quantity(canonical_decimal(*filled));
  auto canonical_remaining =
      parse_decimal_quantity(canonical_decimal(*remaining));
  if (!canonical_quantity || !canonical_filled || !canonical_remaining)
    return std::nullopt;
  return OutcomeQuantities{std::move(*canonical_quantity),
                           std::move(*canonical_filled),
                           std::move(*canonical_remaining)};
}

Sha256Digest evidence_hash(std::string_view body) {
  Sha256Digest::Bytes bytes{};
  SHA256(reinterpret_cast<const unsigned char*>(body.data()), body.size(),
         reinterpret_cast<unsigned char*>(bytes.data()));
  return Sha256Digest{bytes};
}

std::optional<ExchangeOrderId> exchange_id(const Json& order) {
  const auto found = order.find("oid");
  if (found == order.end()) return std::nullopt;
  std::string value;
  if (found->is_number_unsigned())
    value = std::to_string(found->get<std::uint64_t>());
  else if (found->is_string())
    value = found->get<std::string>();
  else
    return std::nullopt;
  auto parsed = ExchangeOrderId::parse(value);
  return parsed ? std::optional{std::move(*parsed)} : std::nullopt;
}

struct ParsedMarket {
  std::map<std::string, std::int64_t, std::less<>> assets;
  risk::MarketStateSnapshot snapshot;
};

std::optional<ParsedMarket> parse_market(
    std::string_view body, std::uint64_t generation,
    std::chrono::steady_clock::time_point fetched_at,
    std::int64_t observed_at_ms) {
  const Json root = Json::parse(body, nullptr, false);
  if (root.is_discarded() || !root.is_array() || root.size() != 2U ||
      !root[0].is_object() || !root[1].is_array())
    return std::nullopt;
  const auto universe = root[0].find("universe");
  if (universe == root[0].end() || !universe->is_array() ||
      universe->size() != root[1].size() ||
      universe->size() > reconciliation_max_records)
    return std::nullopt;

  ParsedMarket result;
  result.snapshot.generation = generation;
  result.snapshot.prices.reserve(universe->size());
  for (std::size_t index = 0; index < universe->size(); ++index) {
    if (!(*universe)[index].is_object() || !root[1][index].is_object())
      return std::nullopt;
    const auto name = exact_string((*universe)[index], "name");
    // Testnet (and thin mainnet books) often omit midPx; fall back to mark/oracle.
    std::optional<std::string> px = exact_string(root[1][index], "midPx");
    if (!px) px = exact_string(root[1][index], "markPx");
    if (!px) px = exact_string(root[1][index], "oraclePx");
    if (!name || name->empty() || !px || index >
        static_cast<std::size_t>((std::numeric_limits<std::int64_t>::max)()))
      return std::nullopt;
    auto price = risk::parse_positive_decimal18(*px);
    if (!price) return std::nullopt;
    const auto asset = static_cast<std::int64_t>(index);
    if (!result.assets.emplace(*name, asset).second) return std::nullopt;
    result.snapshot.prices.push_back(risk::MarketPrice{
        asset, *price, fetched_at,
        std::chrono::system_clock::time_point{
            std::chrono::milliseconds{observed_at_ms}},
        generation, true});
  }
  return result;
}

const RecoveryRecord* recovery_for(std::span<const RecoveryRecord> recovery,
                                   const ClientOrderId& client_order_id) {
  const RecoveryRecord* matched = nullptr;
  for (const auto& record : recovery) {
    if (record.client_order.client_order_id != client_order_id) continue;
    if (matched != nullptr) return nullptr;
    matched = &record;
  }
  return matched;
}

struct ParsedOpen {
  std::vector<AccountOpenOrderState> account_orders;
  std::vector<OpenOrderQuantityFact> quantities;
  std::uint64_t watermark{};
};

std::optional<ParsedOpen> parse_exact_open_orders(
    std::string_view body, std::span<const RecoveryRecord> recovery,
    const ParsedMarket& market, bool require_owners = true) {
  const Json root = Json::parse(body, nullptr, false);
  if (root.is_discarded() || !root.is_array() ||
      root.size() > reconciliation_max_records)
    return std::nullopt;
  ParsedOpen result;
  for (const Json& row : root) {
    if (!row.is_object()) return std::nullopt;
    const auto cloid_text = exact_string(row, "cloid");
    const auto coin = exact_string(row, "coin");
    const auto side = exact_string(row, "side");
    const auto reduce = row.find("reduceOnly");
    const auto timestamp = exact_u64(row, "timestamp");
    const auto quantities = exact_quantities(row);
    const auto oid = exchange_id(row);
    if (!cloid_text || !coin || !side)
      return std::nullopt;
    if (reduce == row.end() || !reduce->is_boolean() || !timestamp ||
        !quantities || !oid)
      return std::nullopt;
    auto cloid = ClientOrderId::parse(*cloid_text);
    if (!cloid) return std::nullopt;
    const RecoveryRecord* owner = recovery_for(recovery, *cloid);
    const auto asset = market.assets.find(*coin);
    if (asset == market.assets.end() || (require_owners && owner == nullptr))
      return std::nullopt;
    const auto remaining_text = exact_string(row, "sz");
    if (!remaining_text) return std::nullopt;
    auto remaining = risk::parse_positive_decimal18(*remaining_text);
    if (!remaining || (*side != "B" && *side != "A"))
      return std::nullopt;
    auto signed_remaining = risk::SignedDecimal18::from_sign_and_magnitude(
        *side == "B" ? risk::DecimalSign::positive
                      : risk::DecimalSign::negative,
        *remaining);
    if (!signed_remaining) return std::nullopt;
    const auto& price =
        market.snapshot.prices[static_cast<std::size_t>(asset->second)]
            .reference_price;
    if (owner != nullptr) {
      result.account_orders.push_back(AccountOpenOrderState{
          owner->client_order, *oid, asset->second, *signed_remaining,
          risk::multiply(*remaining, price), reduce->get<bool>()});
    }
    result.quantities.push_back(
        OpenOrderQuantityFact{*cloid, *oid, *quantities});
    result.watermark = std::max(result.watermark, *timestamp);
  }
  std::sort(result.account_orders.begin(), result.account_orders.end(),
            [](const auto& left, const auto& right) {
              return left.client_order < right.client_order;
            });
  std::sort(result.quantities.begin(), result.quantities.end(),
            [](const auto& left, const auto& right) {
              return left.client_order_id < right.client_order_id;
            });
  return result;
}

std::optional<CanonicalOrderOutcome> status_outcome(std::string_view status) {
  if (status == "open") return CanonicalOrderOutcome::open;
  if (status == "filled") return CanonicalOrderOutcome::filled;
  if (status == "canceled" || status == "cancelled")
    return CanonicalOrderOutcome::canceled;
  if (status == "rejected") return CanonicalOrderOutcome::rejected;
  return std::nullopt;
}

std::optional<OrderEvidence> parse_order_status(
    std::string_view body, std::string_view account,
    const RecoveryRecord& recovery, std::int64_t observed_at_ms,
    std::uint64_t& watermark) {
  const Json root = Json::parse(body, nullptr, false);
  if (root.is_discarded() || !root.is_object()) return std::nullopt;
  const auto top_status = exact_string(root, "status");
  if (!top_status) return std::nullopt;
  const ReconciliationEvidence evidence{
      EvidenceSource::startup_order_history, observed_at_ms,
      evidence_hash(body)};
  if (*top_status == "unknownOid") {
    return OrderEvidence{std::string{account},
                         recovery.client_order.client_order_id, std::nullopt,
                         std::nullopt, {}, std::nullopt, true, evidence};
  }
  if (*top_status != "order") return std::nullopt;
  const auto container = root.find("order");
  if (container == root.end() || !container->is_object()) return std::nullopt;
  const auto status = exact_string(*container, "status");
  const auto timestamp = exact_u64(*container, "statusTimestamp");
  const auto order_entry = container->find("order");
  if (!status || !timestamp || order_entry == container->end() ||
      !order_entry->is_object())
    return std::nullopt;
  const auto cloid_text = exact_string(*order_entry, "cloid");
  const auto quantities = exact_quantities(*order_entry);
  const auto oid = exchange_id(*order_entry);
  const auto outcome = status_outcome(*status);
  if (!cloid_text || !quantities || !oid || !outcome ||
      *cloid_text != recovery.client_order.client_order_id.value())
    return std::nullopt;
  watermark = std::max(watermark, *timestamp);
  return OrderEvidence{std::string{account},
                       recovery.client_order.client_order_id, *oid, *outcome,
                       *quantities, *timestamp, true, evidence};
}

std::optional<AccountStateSnapshot> parse_account(
    std::string_view clearing_body, std::string_view spot_body,
    std::string_view account, std::uint64_t generation,
    std::uint64_t watermark,
    std::chrono::steady_clock::time_point fetched_at,
    const ParsedMarket& market, ParsedOpen open) {
  const Json clearing = Json::parse(clearing_body, nullptr, false);
  const Json spot = Json::parse(spot_body, nullptr, false);
  if (clearing.is_discarded() || spot.is_discarded() ||
      !clearing.is_object() || !spot.is_object())
    return std::nullopt;
  const auto margin_summary = clearing.find("marginSummary");
  const auto positions = clearing.find("assetPositions");
  const auto balances = spot.find("balances");
  const auto withdrawable_text = exact_string(clearing, "withdrawable");
  if (margin_summary == clearing.end() || !margin_summary->is_object() ||
      positions == clearing.end() || !positions->is_array() ||
      balances == spot.end() || !balances->is_array() ||
      !withdrawable_text)
    return std::nullopt;
  const auto account_value_text =
      exact_string(*margin_summary, "accountValue");
  const auto margin_used_text =
      exact_string(*margin_summary, "totalMarginUsed");
  if (!account_value_text || !margin_used_text) return std::nullopt;
  const auto account_value = signed_decimal(*account_value_text);
  const auto withdrawable =
      risk::parse_nonnegative_decimal18(*withdrawable_text);
  const auto margin_used =
      risk::parse_nonnegative_decimal18(*margin_used_text);
  if (!account_value || !withdrawable || !margin_used) return std::nullopt;

  std::map<std::int64_t, AccountAssetExposure> exposure;
  std::vector<AccountPositionState> position_rows;
  for (const Json& wrapper : *positions) {
    if (!wrapper.is_object()) return std::nullopt;
    const auto position = wrapper.find("position");
    if (position == wrapper.end() || !position->is_object())
      return std::nullopt;
    const auto coin = exact_string(*position, "coin");
    const auto size_text = exact_string(*position, "szi");
    const auto value_text = exact_string(*position, "positionValue");
    if (!coin || !size_text || !value_text) return std::nullopt;
    const auto asset = market.assets.find(*coin);
    const auto size = signed_decimal(*size_text);
    const auto value = signed_decimal(*value_text);
    if (asset == market.assets.end() || !size || !value ||
        exposure.contains(asset->second))
      return std::nullopt;
    const risk::NotionalUnits position_notional =
        risk::as_notional(value->magnitude());
    exposure.emplace(asset->second,
                     AccountAssetExposure{asset->second, position_notional,
                                          {}, {}, position_notional});
    position_rows.push_back(AccountPositionState{asset->second, *size});
  }

  for (const auto& order : open.account_orders) {
    auto [entry, inserted] = exposure.try_emplace(
        order.asset, AccountAssetExposure{order.asset, {}, {}, {}, {}});
    auto& row = entry->second;
    const auto added =
        risk::checked_add_notional(row.open_order_reference_notional,
                                   order.reserved_reference_notional);
    const auto total =
        risk::checked_add_notional(row.total_reference_notional,
                                   order.reserved_reference_notional);
    if (!added || !total) return std::nullopt;
    row.open_order_reference_notional = *added;
    row.total_reference_notional = *total;
    (void)inserted;
  }

  std::vector<AccountBalanceState> balance_rows;
  for (const Json& balance : *balances) {
    if (!balance.is_object()) return std::nullopt;
    const auto coin = exact_string(balance, "coin");
    const auto total_text = exact_string(balance, "total");
    const auto hold_text = exact_string(balance, "hold");
    if (!coin || coin->empty() || !total_text || !hold_text)
      return std::nullopt;
    const auto total = risk::parse_nonnegative_decimal18(*total_text);
    const auto hold = risk::parse_nonnegative_decimal18(*hold_text);
    if (!total || !hold || *hold > *total) return std::nullopt;
    const auto available = risk::checked_subtract(*total, *hold);
    if (!available) return std::nullopt;
    balance_rows.push_back(AccountBalanceState{*coin, *total, *hold,
                                               *available});
  }
  std::sort(position_rows.begin(), position_rows.end(),
            [](const auto& left, const auto& right) {
              return left.asset < right.asset;
            });
  std::sort(balance_rows.begin(), balance_rows.end(),
            [](const auto& left, const auto& right) {
              return left.asset < right.asset;
            });

  std::vector<AccountAssetExposure> exposure_rows;
  risk::NotionalUnits total_exposure{};
  for (auto& [asset, row] : exposure) {
    (void)asset;
    auto next = risk::checked_add_notional(total_exposure,
                                           row.total_reference_notional);
    if (!next) return std::nullopt;
    total_exposure = *next;
    exposure_rows.push_back(std::move(row));
  }
  return AccountStateSnapshot{
      std::string{account}, generation, watermark, fetched_at,
      AccountSnapshotCoverage{true, true, true, true, true, true},
      std::move(position_rows), std::move(balance_rows),
      AccountMarginState{*account_value, *withdrawable, *margin_used,
                         total_exposure},
      std::move(exposure_rows), std::move(open.account_orders), {}};
}

}  // namespace

struct RecoverySnapshotSource::State final {
  State(AccountBinding account_binding, std::string configured_account,
        InfoPost post,
        std::function<std::chrono::steady_clock::time_point()> steady_clock,
        std::function<std::int64_t()> unix_clock)
      : binding(std::move(account_binding)),
        account(std::move(configured_account)),
        info_post(std::move(post)),
        steady_now(std::move(steady_clock)),
        unix_now_ms(std::move(unix_clock)) {}

  AccountBinding binding;
  std::string account;
  InfoPost info_post;
  std::function<std::chrono::steady_clock::time_point()> steady_now;
  std::function<std::int64_t()> unix_now_ms;
  mutable std::mutex mutex;
  std::uint64_t generation{};
  std::shared_ptr<const AccountStateSnapshot> account_snapshot;
  std::shared_ptr<const risk::MarketStateSnapshot> market_snapshot;
};

RecoverySnapshotSource::RecoverySnapshotSource(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

SnapshotQuery RecoverySnapshotSource::query() {
  const std::shared_ptr<State> state = state_;
  return [state](std::string_view account, const AccountBinding& binding,
                 std::span<const RecoveryRecord> recovery,
                 std::uint64_t transport_generation, std::size_t page_limit,
                 std::size_t maximum_pages)
             -> std::expected<SnapshotBundle, ReconciliationError> {
    if (account != state->account || binding != state->binding ||
        transport_generation == 0U)
      return std::unexpected(snapshot_failure(
          ReconciliationErrorCode::invalid_binding,
          "snapshot account binding is invalid"));
    if (page_limit == 0U || page_limit > reconciliation_max_page_limit ||
        maximum_pages == 0U || maximum_pages > reconciliation_max_pages)
      return std::unexpected(snapshot_failure(
          ReconciliationErrorCode::pagination_limit_exceeded,
          "snapshot pagination bounds are invalid"));
    if (recovery.size() > page_limit * maximum_pages)
      return std::unexpected(snapshot_failure(
          ReconciliationErrorCode::oversized_bundle,
          "recovery evidence request exceeds bounds"));
    try {
      const auto fetched_at = state->steady_now();
      const auto observed_at_ms = state->unix_now_ms();
      if (observed_at_ms <= 0)
        return std::unexpected(snapshot_failure(
            ReconciliationErrorCode::invalid_sequence,
            "snapshot clock is invalid"));
      std::uint64_t generation;
      {
        std::lock_guard lock{state->mutex};
        if (state->generation == (std::numeric_limits<std::uint64_t>::max)())
          return std::unexpected(snapshot_failure(
              ReconciliationErrorCode::invalid_snapshot_generation,
              "snapshot generation exhausted"));
        generation = state->generation + 1U;
      }

      const std::string market_body =
          state->info_post(Json{{"type", "metaAndAssetCtxs"}}.dump());
      auto market =
          parse_market(market_body, generation, fetched_at, observed_at_ms);
      if (!market)
        return std::unexpected(snapshot_failure(
            ReconciliationErrorCode::incomplete_snapshot,
            "authoritative market response is invalid"));

      const std::string open_body = state->info_post(
          Json{{"type", "frontendOpenOrders"}, {"user", account}}.dump());
      auto legacy_open = parse_open_orders_snapshot(open_body, account);
      auto exact_open = parse_exact_open_orders(open_body, recovery, *market);
      if (!legacy_open || !exact_open ||
          legacy_open->size() > page_limit * maximum_pages)
        return std::unexpected(snapshot_failure(
            ReconciliationErrorCode::incomplete_snapshot,
            "authoritative open-orders response is invalid"));
      auto open_quantity_facts = exact_open->quantities;

      std::vector<OrderEvidence> evidence;
      evidence.reserve(recovery.size());
      std::uint64_t watermark =
          std::max<std::uint64_t>(exact_open->watermark,
                                 static_cast<std::uint64_t>(observed_at_ms));
      for (const RecoveryRecord& record : recovery) {
        const std::string status_body = state->info_post(
            Json{{"type", "orderStatus"},
                 {"user", account},
                 {"oid", record.client_order.client_order_id.value()}}
                .dump());
        auto parsed = parse_order_status(status_body, account, record,
                                         observed_at_ms, watermark);
        if (!parsed)
          return std::unexpected(snapshot_failure(
              ReconciliationErrorCode::incomplete_snapshot,
              "authoritative order-status response is invalid"));
        evidence.push_back(std::move(*parsed));
      }

      const std::string clearing_body = state->info_post(
          Json{{"type", "clearinghouseState"}, {"user", account}}.dump());
      const std::string spot_body = state->info_post(
          Json{{"type", "spotClearinghouseState"}, {"user", account}}.dump());
      auto account_snapshot =
          parse_account(clearing_body, spot_body, account, generation,
                        watermark, fetched_at, *market, std::move(*exact_open));
      if (!account_snapshot)
        return std::unexpected(snapshot_failure(
            ReconciliationErrorCode::incomplete_snapshot,
            "authoritative account response is invalid"));

      const auto open_pages = std::max<std::size_t>(
          1U, (legacy_open->size() + page_limit - 1U) / page_limit);
      const auto history_pages = std::max<std::size_t>(
          1U, (evidence.size() + page_limit - 1U) / page_limit);
      auto account_shared =
          std::make_shared<const AccountStateSnapshot>(*account_snapshot);
      auto market_shared =
          std::make_shared<const risk::MarketStateSnapshot>(
              std::move(market->snapshot));
      {
        std::lock_guard lock{state->mutex};
        if (generation <= state->generation)
          return std::unexpected(snapshot_failure(
              ReconciliationErrorCode::invalid_snapshot_generation,
              "snapshot publication raced a newer generation"));
        state->generation = generation;
        state->account_snapshot = account_shared;
        state->market_snapshot = market_shared;
      }
      return SnapshotBundle{
          std::string{account},
          binding,
          transport_generation,
          watermark,
          fetched_at,
          std::move(*legacy_open),
          std::move(evidence),
          std::move(*account_snapshot),
          SnapshotQueryCoverage{page_limit, open_pages, true},
          SnapshotQueryCoverage{page_limit, history_pages, true},
          ReconciliationEvidence{EvidenceSource::startup_open_orders,
                                 observed_at_ms, evidence_hash(open_body)},
          std::move(open_quantity_facts)};
    } catch (...) {
      return std::unexpected(snapshot_failure(
          ReconciliationErrorCode::incomplete_snapshot,
          "authoritative snapshot dependency failed"));
    }
  };
}
std::expected<void, risk::SnapshotError>
RecoverySnapshotSource::refresh() {
  try {
    const auto fetched_at = state_->steady_now();
    const auto observed_at_ms = state_->unix_now_ms();
    if (observed_at_ms <= 0)
      return std::unexpected(risk::SnapshotError::internal);
    std::uint64_t generation;
    {
      std::lock_guard lock{state_->mutex};
      if (state_->generation ==
          (std::numeric_limits<std::uint64_t>::max)())
        return std::unexpected(risk::SnapshotError::internal);
      generation = state_->generation + 1U;
    }

    const std::string market_body =
        state_->info_post(Json{{"type", "metaAndAssetCtxs"}}.dump());
    auto market =
        parse_market(market_body, generation, fetched_at, observed_at_ms);
    if (!market)
      return std::unexpected(risk::SnapshotError::market_unavailable);

    const std::string open_body = state_->info_post(
        Json{{"type", "frontendOpenOrders"}, {"user", state_->account}}
            .dump());
    auto legacy_open =
        parse_open_orders_snapshot(open_body, state_->account);
    auto exact_open = parse_exact_open_orders(
        open_body, std::span<const RecoveryRecord>{}, *market, false);
    if (!legacy_open || !exact_open ||
        legacy_open->size() > reconciliation_max_records)
      return std::unexpected(risk::SnapshotError::account_unavailable);
    const auto watermark = std::max<std::uint64_t>(
        exact_open->watermark, static_cast<std::uint64_t>(observed_at_ms));

    const std::string clearing_body = state_->info_post(
        Json{{"type", "clearinghouseState"}, {"user", state_->account}}
            .dump());
    const std::string spot_body = state_->info_post(
        Json{{"type", "spotClearinghouseState"}, {"user", state_->account}}
            .dump());
    auto account =
        parse_account(clearing_body, spot_body, state_->account, generation,
                      watermark, fetched_at, *market, std::move(*exact_open));
    if (!account)
      return std::unexpected(risk::SnapshotError::account_unavailable);

    auto account_shared =
        std::make_shared<const AccountStateSnapshot>(std::move(*account));
    auto market_shared =
        std::make_shared<const risk::MarketStateSnapshot>(
            std::move(market->snapshot));
    {
      std::lock_guard lock{state_->mutex};
      if (generation <= state_->generation)
        return std::unexpected(risk::SnapshotError::internal);
      state_->generation = generation;
      state_->account_snapshot = std::move(account_shared);
      state_->market_snapshot = std::move(market_shared);
    }
    return {};
  } catch (...) {
    return std::unexpected(risk::SnapshotError::unavailable);
  }
}


std::expected<std::shared_ptr<const AccountStateSnapshot>,
              risk::SnapshotError>
RecoverySnapshotSource::account_risk_snapshot(
    std::string_view account) const {
  if (account != state_->account)
    return std::unexpected(risk::SnapshotError::account_unavailable);
  std::lock_guard lock{state_->mutex};
  if (!state_->account_snapshot)
    return std::unexpected(risk::SnapshotError::account_unavailable);
  return state_->account_snapshot;
}

std::expected<std::shared_ptr<const risk::MarketStateSnapshot>,
              risk::SnapshotError>
RecoverySnapshotSource::market_risk_snapshot(
    std::span<const std::int64_t> assets) const {
  std::lock_guard lock{state_->mutex};
  if (!state_->market_snapshot)
    return std::unexpected(risk::SnapshotError::market_unavailable);
  risk::MarketStateSnapshot filtered{state_->market_snapshot->generation, {}};
  filtered.prices.reserve(assets.size());
  for (const std::int64_t asset : assets) {
    const auto found = std::lower_bound(
        state_->market_snapshot->prices.begin(),
        state_->market_snapshot->prices.end(), asset,
        [](const risk::MarketPrice& price, std::int64_t wanted) {
          return price.asset < wanted;
        });
    if (found == state_->market_snapshot->prices.end() ||
        found->asset != asset)
      return std::unexpected(risk::SnapshotError::market_unavailable);
    if (!filtered.prices.empty() &&
        filtered.prices.back().asset >= found->asset)
      return std::unexpected(risk::SnapshotError::internal);
    filtered.prices.push_back(*found);
  }
  return std::make_shared<const risk::MarketStateSnapshot>(
      std::move(filtered));
}

std::expected<std::shared_ptr<RecoverySnapshotSource>, FailureCode>
make_authoritative_recovery_snapshot_source(
    AccountBinding account_binding, std::string configured_account,
    InfoPost info_post,
    std::function<std::chrono::steady_clock::time_point()> steady_now,
    std::function<std::int64_t()> unix_now_ms) {
  if (configured_account.empty() || account_binding.network.value().empty() ||
      !info_post || !steady_now || !unix_now_ms)
    return std::unexpected(FailureCode::invalid_configuration);
  auto state = std::make_shared<RecoverySnapshotSource::State>(
      std::move(account_binding), std::move(configured_account),
      std::move(info_post), std::move(steady_now), std::move(unix_now_ms));
  return std::shared_ptr<RecoverySnapshotSource>(
      new RecoverySnapshotSource{std::move(state)});
}
Invocation make_startup_recovery_invocation(Config config,
                                            Dependencies dependencies) {
  return [coordinator = Coordinator{std::move(config),
                                    std::move(dependencies)}]() mutable {
    return coordinator.run();
  };
}

}  // namespace hyperliquid::runtime::startup_recovery

