#include "command_router.hpp"
#include "client_outcome_serializer.hpp"
#include "durable_order_store.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

namespace hl = hyperliquid;

using hyperliquid::CommandErrorCode;
using hyperliquid::CommandRouter;

constexpr std::string_view place_prefix =
    R"({"op":"place_order","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})";

void test_parser_preserves_write_identity_metadata() {
  CommandRouter router;
  const auto placed = router.parse(
      R"({"op":"place_order","request_id":"req-7","client_order_id":"coid-7","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(placed.has_value());
  assert(placed->request_id == "req-7");
  assert(placed->client_order_id == "coid-7");
  assert(placed->order() != nullptr);

  const auto canceled = router.parse(
      R"({"op":"cancel_order","request_id":"req-cancel","client_order_id":"coid-cancel","asset":3,"order_id":42})");
  assert(canceled.has_value());
  assert(canceled->request_id == "req-cancel");
  assert(canceled->client_order_id == "coid-cancel");
  assert(canceled->cancel() != nullptr);

  const auto read_only = router.parse(R"({"op":"balances"})");
  assert(read_only.has_value());
  assert(read_only->request_id.empty());
  assert(read_only->client_order_id.empty());
  const auto read_only_metadata = router.parse(
      R"({"op":"balances","request_id":"read-only-must-remain-unchanged"})");
  assert(!read_only_metadata.has_value());
  assert(read_only_metadata.error().code == CommandErrorCode::invalid_field);

}

void test_parser_identity_bounds_and_strict_fields() {
  CommandRouter router;
  const auto missing = router.parse(place_prefix);
  assert(missing.has_value());
  assert(missing->request_id.empty());
  assert(missing->client_order_id.empty());

  const auto duplicate = router.parse(
      R"({"op":"place_order","request_id":"a","request_id":"b","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!duplicate.has_value());
  assert(duplicate.error().code == CommandErrorCode::duplicate_field);
  assert(duplicate.error().field == "request_id");

  const auto unknown = router.parse(
      R"({"op":"place_order","request_id":"a","client_order_id":"coid","payload":"must-be-rejected","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!unknown.has_value());
  assert(unknown.error().code == CommandErrorCode::invalid_field);

  const auto wrong_type = router.parse(
      R"({"op":"place_order","request_id":7,"client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!wrong_type.has_value());
  assert(wrong_type.error().code == CommandErrorCode::invalid_type);
  assert(wrong_type.error().field == "request_id");

  const auto empty = router.parse(
      R"({"op":"place_order","request_id":"","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!empty.has_value());
  assert(empty.error().code == CommandErrorCode::invalid_field);
  assert(empty.error().field == "request_id");

  const std::string too_long(257U, 'x');
  const auto oversized = router.parse(
      std::string(R"({"op":"place_order","request_id":")") + too_long +
      R"(","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!oversized.has_value());
  assert(oversized.error().code == CommandErrorCode::invalid_field);
  assert(oversized.error().field == "request_id");

  const auto control = router.parse(
      R"({"op":"place_order","request_id":"ok\u0001","client_order_id":"coid","asset":3,"is_buy":true,"price":"100.5","size":"2","reduce_only":false,"time_in_force":"Gtc"})");
  assert(!control.has_value());
  assert(control.error().code == CommandErrorCode::invalid_field);
  assert(control.error().field == "request_id");
}

template <typename Identifier>
Identifier identifier(std::string_view value) {
  auto parsed = Identifier::parse(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

central::PrincipalId principal(std::string_view value) {
  auto parsed = central::PrincipalId::parse(value);
  assert(parsed.has_value());
  return std::move(*parsed);
}

hl::Sha256Digest digest(unsigned char seed) {
  hl::Sha256Digest::Bytes bytes{};
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    bytes[index] = static_cast<std::byte>(seed + index);
  }
  return hl::Sha256Digest{bytes};
}

hl::AccountBinding account_binding() {
  return {identifier<hl::NetworkId>("mainnet"), digest(0x40U)};
}

hl::RequestKey request_key(std::string_view principal_id,
                           std::string_view request_id) {
  return {principal(principal_id), identifier<hl::RequestId>(request_id)};
}

hl::ClientOrderKey client_order_key(std::string_view principal_id,
                                    std::string_view client_order_id) {
  return {principal(principal_id),
          identifier<hl::ClientOrderId>(client_order_id)};
}

hl::NormalizedOrderOutcome make_outcome(
    const hl::RequestKey& request, const hl::ClientOrderKey& client_order,
    hl::CanonicalOrderOutcome outcome, hl::OutcomeReason reason) {
  const bool uncertain = outcome == hl::CanonicalOrderOutcome::indeterminate;
  const bool rejected = outcome == hl::CanonicalOrderOutcome::rejected;
  return {
      outcome,
      uncertain ? hl::OutcomeSource::timeout
                : hl::OutcomeSource::exchange_response,
      uncertain ? hl::OutcomeFailureCategory::timeout
                : rejected ? hl::OutcomeFailureCategory::exchange_rejection
                           : hl::OutcomeFailureCategory::none,
      reason,
      {request.principal_id, std::string(request.request_id.value()),
       std::string(client_order.client_order_id.value()),
       uncertain ? std::nullopt
                 : std::optional<std::string>{"exchange-order-1"},
       77U},
      {},
      uncertain ? std::nullopt : std::optional<std::uint64_t>{9001U},
      hl::SubmissionPhase::awaiting_reply,
      false,
      uncertain || outcome == hl::CanonicalOrderOutcome::accepted,
      false,
  };
}
hl::NormalizedOrderOutcome make_local_rejection(
    const hl::RequestKey& request, const hl::ClientOrderKey& client_order,
    hl::OutcomeFailureCategory category, hl::OutcomeReason reason,
    bool retryable = false) {
  return {
      hl::CanonicalOrderOutcome::rejected,
      hl::OutcomeSource::local_pre_submit,
      category,
      reason,
      {request.principal_id, std::string(request.request_id.value()),
       std::string(client_order.client_order_id.value()), std::nullopt, 0U},
      {},
      std::nullopt,
      hl::SubmissionPhase::reserved,
      retryable,
      false,
      false,
  };
}

hl::ReserveCommand reserve_command(
    const hl::RequestKey& request, const hl::ClientOrderKey& client_order,
    hl::Operation operation, hl::Sha256Digest fingerprint) {
  return {
      request,
      client_order,
      operation,
      std::move(fingerprint),
      {
          make_local_rejection(request, client_order,
                               hl::OutcomeFailureCategory::reservation,
                               hl::OutcomeReason::duplicate_request),
          make_local_rejection(request, client_order,
                               hl::OutcomeFailureCategory::reservation,
                               hl::OutcomeReason::ownership_conflict),
          make_local_rejection(request, client_order,
                               hl::OutcomeFailureCategory::validation,
                               hl::OutcomeReason::invalid_request),
      },
  };
}
hl::RiskDecisionRecord risk_approval(std::string_view reservation_id) {
  return {
      hl::RiskDecision::approved,
      hl::RiskReservationRecord{
          identifier<hl::RiskReservationId>(reservation_id), 1U, 1U,
          hl::RiskDisposition::reserved},
      std::nullopt,
  };
}



struct FakeDurableState {
  explicit FakeDurableState(hl::AccountBinding configured_account)
      : account(std::move(configured_account)) {}

  hl::AccountBinding account;
  central::FenceToken current_fence{7U, 0U};
  std::uint64_t durable_sequence{};
  std::map<hl::RequestKey, hl::RequestRecord> requests;
  std::map<hl::ClientOrderKey, hl::ClientOrderRecord> client_orders;
  std::map<std::string, hl::ClientOrderKey> client_order_owners;
  bool quarantined{};
};

class FakeDurableOrderStore final : public hl::DurableOrderStore {
 public:
  explicit FakeDurableOrderStore(FakeDurableState& state) : state_(state) {}

  const hl::AccountBinding& account_binding() const noexcept override {
    return state_.account;
  }

  hl::StoreResult<central::FenceToken> install_epoch(
      const hl::AccountBinding& account, std::uint64_t new_epoch) override {
    if (const auto error =
            account_error(account, hl::TransactionBoundary::epoch_install)) {
      return std::unexpected(*error);
    }
    if (new_epoch <= state_.current_fence.fence_epoch) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::stale_fence,
          hl::TransactionBoundary::epoch_install});
    }
    state_.current_fence = {new_epoch, 0U};
    return state_.current_fence;
  }

  hl::StoreResult<hl::ReserveResult> reserve(
      const hl::AccountBinding& account,
      const hl::ReserveCommand& command) override {
    if (const auto error =
            account_error(account, hl::TransactionBoundary::reserve)) {
      return std::unexpected(*error);
    }
    if (command.request.principal_id != command.client_order.principal_id) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record, hl::TransactionBoundary::reserve});
    }
    if (!valid_reserve_rejection(
            command, command.rejection_outcomes.client_order_exists,
            hl::OutcomeFailureCategory::reservation,
            hl::OutcomeReason::duplicate_request) ||
        !valid_reserve_rejection(
            command, command.rejection_outcomes.ownership_conflict,
            hl::OutcomeFailureCategory::reservation,
            hl::OutcomeReason::ownership_conflict) ||
        !valid_reserve_rejection(
            command, command.rejection_outcomes.cancel_target_missing,
            hl::OutcomeFailureCategory::validation,
            hl::OutcomeReason::invalid_request)) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record, hl::TransactionBoundary::reserve});
    }


    if (const auto existing = state_.requests.find(command.request);
        existing != state_.requests.end()) {
      if (existing->second.request_fingerprint !=
          command.request_fingerprint) {
        return hl::ReserveResult{
            .code = hl::ReserveCode::idempotency_conflict,
            .ownership = hl::OwnershipCode::owned_by_request_principal,
            .request = existing->second,
            .client_order = client_order_record(existing->second.client_order),
            .replay = std::nullopt,
        };
      }
      if (existing->second.outcome) {
        return hl::ReserveResult{
            .code = hl::ReserveCode::replay,
            .ownership = hl::OwnershipCode::owned_by_request_principal,
            .request = existing->second,
            .client_order = client_order_record(existing->second.client_order),
            .replay = existing->second.outcome,
        };
      }
      const auto code =
          existing->second.status == hl::DurableRequestStatus::submit_armed ||
                  existing->second.status == hl::DurableRequestStatus::uncertain
              ? hl::ReserveCode::uncertain
              : hl::ReserveCode::in_progress;
      return hl::ReserveResult{
          .code = code,
          .ownership = hl::OwnershipCode::owned_by_request_principal,
          .request = existing->second,
          .client_order = client_order_record(existing->second.client_order),
          .replay = std::nullopt,
      };
    }

    const std::string order_id{command.client_order.client_order_id.value()};
    const auto owner = state_.client_order_owners.find(order_id);
    if (command.operation == hl::Operation::cancel_order) {
      if (owner == state_.client_order_owners.end()) {
        return reject_reservation(
            command, hl::ReserveCode::cancel_target_missing,
            hl::OwnershipCode::target_missing,
            command.rejection_outcomes.cancel_target_missing);
      }
      if (owner->second.principal_id != command.request.principal_id) {
        return reject_reservation(
            command, hl::ReserveCode::ownership_conflict,
            hl::OwnershipCode::ownership_conflict,
            command.rejection_outcomes.ownership_conflict);
      }

      ++state_.current_fence.fence_counter;
      hl::RequestRecord request{
          command.request,
          owner->second,
          command.operation,
          command.request_fingerprint,
          hl::DurableRequestStatus::reserved,
          state_.current_fence,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
      };
      state_.requests.emplace(request.key, request);
      auto& target = state_.client_orders.at(owner->second);
      target.last_request = request.key;
      return hl::ReserveResult{
          .code = hl::ReserveCode::reserved,
          .ownership = hl::OwnershipCode::owned_by_request_principal,
          .request = std::move(request),
          .client_order = target,
          .replay = std::nullopt,
      };
    }

    if (owner != state_.client_order_owners.end()) {
      const bool same_principal =
          owner->second.principal_id == command.request.principal_id;
      return reject_reservation(
          command,
          same_principal ? hl::ReserveCode::client_order_exists
                         : hl::ReserveCode::ownership_conflict,
          same_principal ? hl::OwnershipCode::owned_by_request_principal
                         : hl::OwnershipCode::ownership_conflict,
          same_principal
              ? command.rejection_outcomes.client_order_exists
              : command.rejection_outcomes.ownership_conflict);
    }

    ++state_.current_fence.fence_counter;
    hl::RequestRecord request{
        command.request,
        command.client_order,
        command.operation,
        command.request_fingerprint,
        hl::DurableRequestStatus::reserved,
        state_.current_fence,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
    };
    hl::ClientOrderRecord client_order{
        command.client_order,
        command.request,
        command.request,
        command.request_fingerprint,
        hl::DurableClientOrderStatus::reserved,
        std::nullopt,
    };
    state_.requests.emplace(request.key, request);
    state_.client_orders.emplace(client_order.key, client_order);
    state_.client_order_owners.emplace(order_id, client_order.key);
    return hl::ReserveResult{
        .code = hl::ReserveCode::reserved,
        .ownership = hl::OwnershipCode::created,
        .request = std::move(request),
        .client_order = std::move(client_order),
        .replay = std::nullopt,
    };
  }

  hl::StoreResult<hl::MutationResult> record_risk_decision(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence,
      const hl::RiskDecisionRecord& decision) override {
    auto record = mutable_request(account, request, expected_fence,
                                  hl::TransactionBoundary::risk);
    if (!record) return std::unexpected(record.error());
    if ((*record)->status != hl::DurableRequestStatus::reserved &&
        (*record)->status !=
            hl::DurableRequestStatus::retryable_pre_submit) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_transition,
          hl::TransactionBoundary::risk});
    }

    if (decision.decision == hl::RiskDecision::approved) {
      if (!decision.reservation || decision.rejection) {
        return std::unexpected(hl::StoreError{
            hl::StoreErrorCode::invalid_record, hl::TransactionBoundary::risk});
      }
      (*record)->risk = decision.reservation;
      (*record)->status = hl::DurableRequestStatus::risk_approved;
      state_.client_orders.at((*record)->client_order).status =
          hl::DurableClientOrderStatus::risk_approved;
      return hl::MutationResult{hl::MutationCode::committed, **record,
                                std::nullopt};
    }

    if (decision.reservation || !decision.rejection ||
        !valid_correlation(**record, *decision.rejection) ||
        decision.rejection->outcome != hl::CanonicalOrderOutcome::rejected ||
        decision.rejection->source != hl::OutcomeSource::local_pre_submit ||
        decision.rejection->failure_category !=
            hl::OutcomeFailureCategory::risk ||
        decision.rejection->reason != hl::OutcomeReason::risk_rejected ||
        decision.rejection->retryable ||
        decision.rejection->reconciliation_required) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record, hl::TransactionBoundary::risk});
    }
    (*record)->risk.reset();
    auto persisted = persist(**record, *decision.rejection);
    return hl::MutationResult{hl::MutationCode::committed, **record,
                              std::move(persisted)};
  }

  hl::StoreResult<hl::MutationResult> record_pre_submit_failure(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence,
      const hl::NormalizedOrderOutcome& rejection) override {
    auto record = mutable_request(account, request, expected_fence,
                                  hl::TransactionBoundary::terminal_commit);
    if (!record) return std::unexpected(record.error());
    if ((*record)->outcome) {
      if ((*record)->outcome->normalized == rejection) {
        return hl::MutationResult{hl::MutationCode::idempotent_replay, **record,
                                  (*record)->outcome};
      }
      quarantine();
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::divergent_outcome,
          hl::TransactionBoundary::terminal_commit});
    }
    if (((*record)->status != hl::DurableRequestStatus::risk_approved &&
         (*record)->status !=
             hl::DurableRequestStatus::retryable_pre_submit) ||
        !valid_correlation(**record, rejection) ||
        rejection.outcome != hl::CanonicalOrderOutcome::rejected ||
        rejection.source != hl::OutcomeSource::local_pre_submit ||
        rejection.reconciliation_required) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record,
          hl::TransactionBoundary::terminal_commit});
    }
    if (rejection.retryable) {
      if (rejection.failure_category !=
              hl::OutcomeFailureCategory::signing ||
          (rejection.reason != hl::OutcomeReason::signer_unavailable &&
           rejection.reason != hl::OutcomeReason::signing_failed)) {
        return std::unexpected(hl::StoreError{
            hl::StoreErrorCode::invalid_record,
            hl::TransactionBoundary::terminal_commit});
      }
      (*record)->status = hl::DurableRequestStatus::retryable_pre_submit;
      return hl::MutationResult{hl::MutationCode::committed, **record,
                                std::nullopt};
    }
    auto persisted = persist(**record, rejection);
    return hl::MutationResult{hl::MutationCode::committed, **record,
                              std::move(persisted)};
  }

  hl::StoreResult<hl::ArmResult> arm_submission(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence, hl::Sha256Digest action_hash,
      std::uint64_t nonce) override {
    auto record = mutable_request(account, request, expected_fence,
                                  hl::TransactionBoundary::arm);
    if (!record) return std::unexpected(record.error());
    if ((*record)->status != hl::DurableRequestStatus::risk_approved) {
      return std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_transition,
          hl::TransactionBoundary::arm});
    }
    (*record)->status = hl::DurableRequestStatus::submit_armed;
    (*record)->action_hash = std::move(action_hash);
    (*record)->nonce = nonce;
    (*record)->attempt_no = 1U;
    (*record)->submit_armed_at_ms = 1'700'000'000'000LL;
    state_.client_orders.at((*record)->client_order).status =
        hl::DurableClientOrderStatus::submit_armed;
    auto token = mint_submission_token(state_.account, (*record)->key, 1U,
                                       (*record)->fence);
    return hl::ArmResult{
        hl::ArmCode::armed, **record,
        std::optional<hl::SubmissionToken>{std::move(token)}};
  }

  hl::StoreResult<hl::LookupResult> lookup(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const hl::Sha256Digest& request_fingerprint) const override {
    if (const auto error =
            account_error(account, hl::TransactionBoundary::reserve)) {
      return std::unexpected(*error);
    }
    const auto found = state_.requests.find(request);
    if (found == state_.requests.end()) {
      return hl::LookupResult{hl::LookupCode::absent, std::nullopt,
                              std::nullopt};
    }
    if (found->second.request_fingerprint != request_fingerprint) {
      return hl::LookupResult{hl::LookupCode::idempotency_conflict,
                              found->second, std::nullopt};
    }
    if (found->second.outcome) {
      return hl::LookupResult{hl::LookupCode::replay, found->second,
                              found->second.outcome};
    }
    const auto code =
        found->second.status == hl::DurableRequestStatus::submit_armed ||
                found->second.status == hl::DurableRequestStatus::uncertain
            ? hl::LookupCode::uncertain
            : hl::LookupCode::in_progress;
    return hl::LookupResult{code, found->second, std::nullopt};
  }

  hl::StoreResult<hl::RecoveryPage> list_recovery_work(
      const hl::AccountBinding& account, const hl::RecoveryCursor& cursor,
      std::size_t limit) const override {
    if (const auto error =
            account_error(account, hl::TransactionBoundary::recovery_claim)) {
      return std::unexpected(*error);
    }
    hl::RecoveryPage page;
    for (const auto& [key, record] : state_.requests) {
      if (record.outcome &&
          record.outcome->normalized.outcome !=
              hl::CanonicalOrderOutcome::indeterminate) {
        continue;
      }
      if (cursor.after && !(cursor.after->request < key)) continue;
      if (page.records.size() == limit) {
        const auto& last = page.records.back();
        page.next = hl::RecoveryCursor{hl::RecoveryPosition{
            last.status, last.next_reconcile_at_ms, last.request}};
        break;
      }
      page.records.push_back(
          {record.key,
           record.client_order,
           record.status,
           record.operation,
           record.request_fingerprint,
           record.fence,
           record.action_hash,
           record.attempt_no,
           record.submit_armed_at_ms,
           record.status == hl::DurableRequestStatus::uncertain
               ? std::optional<std::int64_t>{1'700'000'001'000LL}
               : std::nullopt,
           record.status == hl::DurableRequestStatus::uncertain ? 1U : 0U,
           record.outcome});
    }
    return page;
  }

  hl::StoreResult<hl::ClaimResult> claim_reconciliation(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence, std::int64_t,
      std::int64_t) override {
    auto record = mutable_request(account, request, expected_fence,
                                  hl::TransactionBoundary::recovery_claim);
    if (!record) return std::unexpected(record.error());
    ++state_.current_fence.fence_counter;
    (*record)->fence = state_.current_fence;
    return hl::ClaimResult{
        hl::ClaimCode::claimed,
        {(*record)->key, (*record)->client_order, (*record)->status,
         (*record)->operation, (*record)->request_fingerprint, (*record)->fence,
         (*record)->action_hash, (*record)->attempt_no,
         (*record)->submit_armed_at_ms,
         std::optional<std::int64_t>{1'700'000'001'000LL}, 1U,
         (*record)->outcome}};
  }

  hl::StoreResult<hl::OutcomeCommitResult> record_reconciled_outcome(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence,
      const hl::NormalizedOrderOutcome& outcome,
      const hl::ReconciliationEvidence&) override {
    auto record = mutable_request(account, request, expected_fence,
                                  hl::TransactionBoundary::recovery_commit);
    if (!record) return std::unexpected(record.error());
    if ((*record)->outcome) {
      if ((*record)->outcome->normalized == outcome) {
        return hl::OutcomeCommitResult{
            hl::OutcomeCommitCode::idempotent_replay, *(*record)->outcome};
      }
      if ((*record)->outcome->normalized.outcome !=
          hl::CanonicalOrderOutcome::indeterminate) {
        quarantine();
        return std::unexpected(hl::StoreError{
            hl::StoreErrorCode::divergent_outcome,
            hl::TransactionBoundary::recovery_commit});
      }
    }
    auto persisted = persist(**record, outcome);
    return hl::OutcomeCommitResult{hl::OutcomeCommitCode::committed,
                                   std::move(persisted)};
  }

  hl::StoreHealth health() const override {
    return {true,
            true,
            true,
            true,
            !state_.quarantined,
            state_.current_fence,
            unresolved_count(),
            state_.quarantined
                ? std::optional<hl::StoreErrorCode>{
                      hl::StoreErrorCode::divergent_outcome}
                : std::nullopt};
  }

  void commit(const hl::AccountBinding& account,
              const central::FenceToken& fence,
              hl::NormalizedOrderOutcome outcome,
              Completion completion) override {
    if (const auto error =
            account_error(account, hl::TransactionBoundary::terminal_commit)) {
      completion(std::unexpected(*error));
      return;
    }
    const auto request_id = hl::RequestId::parse(outcome.correlation.request_id);
    if (!request_id) {
      completion(std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record,
          hl::TransactionBoundary::terminal_commit}));
      return;
    }
    const hl::RequestKey key{outcome.correlation.principal_id, *request_id};
    auto record =
        mutable_request(account, key, fence,
                        hl::TransactionBoundary::terminal_commit);
    if (!record) {
      completion(std::unexpected(record.error()));
      return;
    }
    if ((*record)->outcome) {
      if ((*record)->outcome->normalized == outcome) {
        completion(hl::OutcomeCommitResult{
            hl::OutcomeCommitCode::idempotent_replay, *(*record)->outcome});
      } else {
        quarantine();
        completion(std::unexpected(hl::StoreError{
            hl::StoreErrorCode::divergent_outcome,
            hl::TransactionBoundary::terminal_commit}));
      }
      return;
    }
    if ((*record)->status != hl::DurableRequestStatus::submit_armed &&
        (*record)->status != hl::DurableRequestStatus::uncertain) {
      completion(std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_transition,
          hl::TransactionBoundary::terminal_commit}));
      return;
    }
    if (!valid_correlation(**record, outcome)) {
      completion(std::unexpected(hl::StoreError{
          hl::StoreErrorCode::invalid_record,
          hl::TransactionBoundary::terminal_commit}));
      return;
    }
    auto persisted = persist(**record, outcome);
    completion(hl::OutcomeCommitResult{hl::OutcomeCommitCode::committed,
                                       std::move(persisted)});
  }

 private:
  std::optional<hl::StoreError> account_error(
      const hl::AccountBinding& account,
      hl::TransactionBoundary boundary) const {
    if (account == state_.account) return std::nullopt;
    return hl::StoreError{hl::StoreErrorCode::account_mismatch, boundary};
  }

  hl::StoreResult<hl::RequestRecord*> mutable_request(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected_fence,
      hl::TransactionBoundary boundary) {
    if (const auto error = account_error(account, boundary)) {
      return std::unexpected(*error);
    }
    const auto found = state_.requests.find(request);
    if (found == state_.requests.end()) {
      return std::unexpected(
          hl::StoreError{hl::StoreErrorCode::invalid_record, boundary});
    }
    if (found->second.fence != expected_fence ||
        expected_fence.fence_epoch !=
            state_.current_fence.fence_epoch) {
      return std::unexpected(
          hl::StoreError{hl::StoreErrorCode::stale_fence, boundary});
    }
    return &found->second;
  }

  std::optional<hl::ClientOrderRecord> client_order_record(
      const hl::ClientOrderKey& key) const {
    const auto found = state_.client_orders.find(key);
    return found == state_.client_orders.end()
               ? std::nullopt
               : std::optional<hl::ClientOrderRecord>{found->second};
  }

  bool valid_correlation(
      const hl::RequestRecord& record,
      const hl::NormalizedOrderOutcome& outcome) const {
    return outcome.correlation.principal_id == record.key.principal_id &&
           outcome.correlation.request_id == record.key.request_id.value() &&
           outcome.correlation.client_order_id ==
               record.client_order.client_order_id.value();
  }

  bool valid_reserve_rejection(
      const hl::ReserveCommand& command,
      const hl::NormalizedOrderOutcome& outcome,
      hl::OutcomeFailureCategory category, hl::OutcomeReason reason) const {
    return outcome.outcome == hl::CanonicalOrderOutcome::rejected &&
           outcome.source == hl::OutcomeSource::local_pre_submit &&
           outcome.failure_category == category && outcome.reason == reason &&
           !outcome.retryable && !outcome.reconciliation_required &&
           outcome.correlation.principal_id == command.request.principal_id &&
           outcome.correlation.request_id ==
               command.request.request_id.value() &&
           outcome.correlation.client_order_id ==
               command.client_order.client_order_id.value();
  }

  hl::ReserveResult reject_reservation(
      const hl::ReserveCommand& command, hl::ReserveCode code,
      hl::OwnershipCode ownership,
      const hl::NormalizedOrderOutcome& rejection) {
    ++state_.current_fence.fence_counter;
    hl::RequestRecord request{
        command.request,
        command.client_order,
        command.operation,
        command.request_fingerprint,
        hl::DurableRequestStatus::invalid_rejected,
        state_.current_fence,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
    };
    auto persisted =
        persist_request_only(request, rejection,
                             hl::DurableRequestStatus::invalid_rejected);
    state_.requests.emplace(request.key, request);
    return {
        .code = code,
        .ownership = ownership,
        .request = std::move(request),
        .client_order = client_order_record(command.client_order),
        .replay = std::move(persisted),
    };
  }

  hl::PersistedOrderOutcome persist_request_only(
      hl::RequestRecord& record,
      const hl::NormalizedOrderOutcome& normalized,
      hl::DurableRequestStatus status) {
    hl::PersistedOrderOutcome persisted{normalized, ++state_.durable_sequence,
                                        {}};
    persisted.response_json = serialize_client_outcome(persisted);
    record.outcome = persisted;
    record.status = status;
    return persisted;
  }

  void quarantine() { state_.quarantined = true; }

  hl::PersistedOrderOutcome persist(
      hl::RequestRecord& record,
      const hl::NormalizedOrderOutcome& normalized) {
    hl::PersistedOrderOutcome persisted{normalized, ++state_.durable_sequence,
                                        {}};
    persisted.response_json = serialize_client_outcome(persisted);
    record.outcome = persisted;
    if (normalized.outcome == hl::CanonicalOrderOutcome::indeterminate) {
      record.status = hl::DurableRequestStatus::uncertain;
      state_.client_orders.at(record.client_order).status =
          hl::DurableClientOrderStatus::uncertain;
    } else if (normalized.outcome == hl::CanonicalOrderOutcome::rejected) {
      if (normalized.source == hl::OutcomeSource::exchange_response ||
          normalized.source == hl::OutcomeSource::reconciliation) {
        record.status = hl::DurableRequestStatus::upstream_rejected;
      } else if (normalized.failure_category ==
                 hl::OutcomeFailureCategory::risk) {
        record.status = hl::DurableRequestStatus::risk_rejected;
      } else {
        record.status = hl::DurableRequestStatus::invalid_rejected;
      }
      state_.client_orders.at(record.client_order).status =
          hl::DurableClientOrderStatus::rejected;
    } else {
      record.status = hl::DurableRequestStatus::accepted;
      state_.client_orders.at(record.client_order).status =
          normalized.outcome == hl::CanonicalOrderOutcome::filled
              ? hl::DurableClientOrderStatus::filled
              : normalized.outcome == hl::CanonicalOrderOutcome::canceled
                    ? hl::DurableClientOrderStatus::canceled
                    : hl::DurableClientOrderStatus::open;
    }
    return persisted;
  }

  std::size_t unresolved_count() const {
    return static_cast<std::size_t>(std::count_if(
        state_.requests.begin(), state_.requests.end(),
        [](const auto& entry) {
          return !entry.second.outcome ||
                 entry.second.outcome->normalized.outcome ==
                     hl::CanonicalOrderOutcome::indeterminate;
        }));
  }

  FakeDurableState& state_;
};

static_assert(!std::is_copy_constructible_v<hl::SubmissionToken>);
static_assert(!std::is_copy_assignable_v<hl::SubmissionToken>);
static_assert(std::is_move_constructible_v<hl::SubmissionToken>);

void test_durable_identifier_exact_bounds() {
  const std::string maximum(hl::durable_identifier_max_size, 'x');
  assert(hl::RequestId::parse(maximum).has_value());
  assert(hl::ClientOrderId::parse(maximum).has_value());
  assert(central::PrincipalId::parse(maximum).has_value());

  assert(hl::RequestId::parse("").error() ==
         hl::DurableIdentifierError::empty);
  assert(hl::ClientOrderId::parse("").error() ==
         hl::DurableIdentifierError::empty);
  assert(hl::RequestId::parse(std::string(maximum.size() + 1U, 'x')).error() ==
         hl::DurableIdentifierError::too_long);
  assert(hl::ClientOrderId::parse(std::string(maximum.size() + 1U, 'x'))
             .error() == hl::DurableIdentifierError::too_long);
  assert(hl::RequestId::parse("request\nid").error() ==
         hl::DurableIdentifierError::control_character);
  assert(hl::ClientOrderId::parse("client\norder").error() ==
         hl::DurableIdentifierError::control_character);
  assert(!central::PrincipalId::parse(
              std::string(central::PrincipalId::max_size + 1U, 'p'))
              .has_value());
}

void test_principal_bound_permanent_identity_and_replay() {
  const auto account = account_binding();
  FakeDurableState durable_state{account};
  FakeDurableOrderStore first_process{durable_state};
  const auto request = request_key("principal-a", "request-permanent");
  const auto order = client_order_key("principal-a", "client-order-permanent");
  const auto fingerprint = digest(1U);
  const auto command = reserve_command(
      request, order, hl::Operation::place_order, fingerprint);

  const auto reserved = first_process.reserve(account, command);
  assert(reserved.has_value());
  assert(reserved->code == hl::ReserveCode::reserved);
  assert(reserved->request->key.principal_id == principal("principal-a"));
  const auto fence = reserved->request->fence;

  const auto reconnect = first_process.reserve(account, command);
  assert(reconnect.has_value());
  assert(reconnect->code == hl::ReserveCode::in_progress);

  const auto fingerprint_conflict = first_process.reserve(
      account, reserve_command(request, order, hl::Operation::place_order,
                               digest(2U)));
  assert(fingerprint_conflict.has_value());
  assert(fingerprint_conflict->code ==
         hl::ReserveCode::idempotency_conflict);

  const auto ownership_conflict_request =
      request_key("principal-b", "request-other-owner");
  const auto ownership_conflict_order =
      client_order_key("principal-b", "client-order-permanent");
  const auto ownership_conflict = first_process.reserve(
      account, reserve_command(ownership_conflict_request,
                               ownership_conflict_order,
                               hl::Operation::place_order, digest(3U)));
  assert(ownership_conflict.has_value());
  assert(ownership_conflict->code == hl::ReserveCode::ownership_conflict);

  const auto independent_request =
      request_key("principal-b", "request-permanent");
  const auto independent_order =
      client_order_key("principal-b", "client-order-principal-b");
  const auto independent_principal = first_process.reserve(
      account, reserve_command(independent_request, independent_order,
                               hl::Operation::place_order, digest(4U)));
  assert(independent_principal.has_value());
  assert(independent_principal->code == hl::ReserveCode::reserved);

  auto different_account = account;
  different_account.network = identifier<hl::NetworkId>("testnet");
  const auto account_conflict = first_process.lookup(
      different_account, request, fingerprint);
  assert(!account_conflict.has_value());
  assert(account_conflict.error().code == hl::StoreErrorCode::account_mismatch);

  const hl::RiskDecisionRecord risk_approval{
      hl::RiskDecision::approved,
      hl::RiskReservationRecord{
          identifier<hl::RiskReservationId>("risk-reservation-1"), 1U, 3U,
          hl::RiskDisposition::reserved},
      std::nullopt};
  const auto wrong_epoch = first_process.record_risk_decision(
      account, request, {fence.fence_epoch + 1U, fence.fence_counter},
      risk_approval);
  assert(!wrong_epoch.has_value());
  assert(wrong_epoch.error().code == hl::StoreErrorCode::stale_fence);
  const auto wrong_counter = first_process.record_risk_decision(
      account, request, {fence.fence_epoch, fence.fence_counter + 1U},
      risk_approval);
  assert(!wrong_counter.has_value());
  assert(wrong_counter.error().code == hl::StoreErrorCode::stale_fence);
  assert(first_process.lookup(account, request, fingerprint)->request->status ==
         hl::DurableRequestStatus::reserved);

  const auto risk =
      first_process.record_risk_decision(account, request, fence, risk_approval);
  assert(risk.has_value());
  assert(risk->current.status == hl::DurableRequestStatus::risk_approved);

  const auto stale_arm = first_process.arm_submission(
      account, request, {fence.fence_epoch, fence.fence_counter + 1U},
      digest(5U), 42U);
  assert(!stale_arm.has_value());
  assert(stale_arm.error().code == hl::StoreErrorCode::stale_fence);

  auto armed =
      first_process.arm_submission(account, request, fence, digest(5U), 42U);
  assert(armed.has_value());
  assert(armed->code == hl::ArmCode::armed);
  assert(armed->token.has_value());
  assert(armed->token->account() == account);
  assert(armed->token->request() == request);
  assert(armed->token->attempt_no() == 1U);
  assert(armed->token->fence() == fence);
  assert(armed->token->consume());
  assert(!armed->token->consume());

  const auto accepted = make_outcome(
      request, order, hl::CanonicalOrderOutcome::accepted,
      hl::OutcomeReason::acknowledged);
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> committed;
  first_process.commit(account, fence, accepted,
                       [&](auto result) { committed = std::move(result); });
  assert(committed.has_value());
  assert(committed->has_value());
  assert((*committed)->code == hl::OutcomeCommitCode::committed);
  const auto durable_sequence = (*committed)->outcome.durable_sequence;
  const auto expected_response =
      std::string{
          R"({"schema_version":2,"ok":true,"accepted":true,"outcome":"accepted","source":"exchange_response","request_id":"request-permanent","client_order_id":"client-order-permanent","exchange_order_id":"exchange-order-1","failure":null,"quantities":{},"sequences":{"exchange":9001,"durable":)"} +
      std::to_string(durable_sequence) +
      R"(,"transport":77},"reconciliation_required":true,"simulated":false})";
  assert((*committed)->outcome.response_json == expected_response);
  assert((*committed)->outcome.response_json.size() <= 4096U);

  FakeDurableOrderStore restarted_process{durable_state};
  const auto replay =
      restarted_process.lookup(account, request, fingerprint);
  assert(replay.has_value());
  assert(replay->code == hl::LookupCode::replay);
  assert(replay->replay->durable_sequence == durable_sequence);
  assert(replay->replay->normalized == accepted);
  assert(replay->replay->response_json == expected_response);

  const auto permanent_retry = restarted_process.reserve(account, command);
  assert(permanent_retry.has_value());
  assert(permanent_retry->code == hl::ReserveCode::replay);
  assert(permanent_retry->replay->durable_sequence == durable_sequence);
  assert(permanent_retry->replay->response_json ==
         (*committed)->outcome.response_json);

  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> same_value;
  restarted_process.commit(account, fence, accepted,
                           [&](auto result) { same_value = std::move(result); });
  assert(same_value.has_value());
  assert(same_value->has_value());
  assert((*same_value)->code == hl::OutcomeCommitCode::idempotent_replay);
  assert((*same_value)->outcome.durable_sequence == durable_sequence);
  assert((*same_value)->outcome.response_json == expected_response);

  auto divergent = accepted;
  divergent.reason = hl::OutcomeReason::resting;
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> conflict;
  restarted_process.commit(account, fence, std::move(divergent),
                           [&](auto result) { conflict = std::move(result); });
  assert(conflict.has_value());
  assert(!conflict->has_value());
  assert(conflict->error().code == hl::StoreErrorCode::divergent_outcome);
  assert(restarted_process.lookup(account, request, fingerprint)
             ->replay->durable_sequence == durable_sequence);
  const auto quarantined = restarted_process.health();
  assert(quarantined.writer_lock_held);
  assert(!quarantined.writable);
  assert(quarantined.failure == hl::StoreErrorCode::divergent_outcome);
}

void test_reserve_rejections_cancels_and_principal_atomicity() {
  const auto account = account_binding();
  FakeDurableState state{account};
  FakeDurableOrderStore store{state};

  const auto placed_request = request_key("principal-a", "request-place");
  const auto placed_order = client_order_key("principal-a", "shared-order");
  const auto placed = store.reserve(
      account, reserve_command(placed_request, placed_order,
                               hl::Operation::place_order, digest(30U)));
  assert(placed.has_value());
  assert(placed->code == hl::ReserveCode::reserved);

  const auto duplicate_request =
      request_key("principal-a", "request-duplicate-order");
  const auto duplicate_fingerprint = digest(31U);
  const auto duplicate = store.reserve(
      account, reserve_command(duplicate_request, placed_order,
                               hl::Operation::place_order,
                               duplicate_fingerprint));
  assert(duplicate.has_value());
  assert(duplicate->code == hl::ReserveCode::client_order_exists);
  assert(duplicate->ownership ==
         hl::OwnershipCode::owned_by_request_principal);
  assert(duplicate->request->status ==
         hl::DurableRequestStatus::invalid_rejected);
  assert(duplicate->replay.has_value());
  assert(duplicate->replay->normalized ==
         duplicate->request->outcome->normalized);

  const auto free_order =
      client_order_key("principal-a", "previously-free-order");
  FakeDurableOrderStore restarted{state};
  const auto permanent_duplicate = restarted.reserve(
      account, reserve_command(duplicate_request, free_order,
                               hl::Operation::place_order,
                               duplicate_fingerprint));
  assert(permanent_duplicate.has_value());
  assert(permanent_duplicate->code == hl::ReserveCode::replay);
  assert(permanent_duplicate->replay->response_json ==
         duplicate->replay->response_json);
  const auto free_order_still_available = restarted.reserve(
      account, reserve_command(
                   request_key("principal-a", "request-free-order"),
                   free_order, hl::Operation::place_order, digest(32U)));
  assert(free_order_still_available.has_value());
  assert(free_order_still_available->code == hl::ReserveCode::reserved);

  const auto client_order_count_before_cancel = state.client_orders.size();
  const auto owner_count_before_cancel = state.client_order_owners.size();
  const auto owned_cancel_request =
      request_key("principal-a", "request-owned-cancel");
  const auto owned_cancel = restarted.reserve(
      account, reserve_command(owned_cancel_request, placed_order,
                               hl::Operation::cancel_order, digest(33U)));
  assert(owned_cancel.has_value());
  assert(owned_cancel->code == hl::ReserveCode::reserved);
  assert(owned_cancel->ownership ==
         hl::OwnershipCode::owned_by_request_principal);
  assert(owned_cancel->request->operation == hl::Operation::cancel_order);
  assert(owned_cancel->client_order->last_request == owned_cancel_request);
  assert(state.client_orders.size() == client_order_count_before_cancel);
  assert(state.client_order_owners.size() == owner_count_before_cancel);

  const auto missing_cancel_request =
      request_key("principal-a", "request-missing-cancel");
  const auto missing_order =
      client_order_key("principal-a", "missing-cancel-target");
  const auto missing_cancel = restarted.reserve(
      account, reserve_command(missing_cancel_request, missing_order,
                               hl::Operation::cancel_order, digest(34U)));
  assert(missing_cancel.has_value());
  assert(missing_cancel->code == hl::ReserveCode::cancel_target_missing);
  assert(missing_cancel->ownership == hl::OwnershipCode::target_missing);
  assert(missing_cancel->request->status ==
         hl::DurableRequestStatus::invalid_rejected);
  assert(missing_cancel->replay.has_value());
  const auto missing_retry = restarted.reserve(
      account, reserve_command(missing_cancel_request, placed_order,
                               hl::Operation::cancel_order, digest(34U)));
  assert(missing_retry.has_value());
  assert(missing_retry->code == hl::ReserveCode::replay);
  assert(missing_retry->replay->response_json ==
         missing_cancel->replay->response_json);

  const auto foreign_cancel_request =
      request_key("principal-b", "request-foreign-cancel");
  const auto foreign_view =
      client_order_key("principal-b", "shared-order");
  const auto foreign_cancel = restarted.reserve(
      account, reserve_command(foreign_cancel_request, foreign_view,
                               hl::Operation::cancel_order, digest(35U)));
  assert(foreign_cancel.has_value());
  assert(foreign_cancel->code == hl::ReserveCode::ownership_conflict);
  assert(foreign_cancel->ownership ==
         hl::OwnershipCode::ownership_conflict);
  assert(foreign_cancel->request->status ==
         hl::DurableRequestStatus::invalid_rejected);
  assert(foreign_cancel->replay.has_value());
  assert(restarted.lookup(account, foreign_cancel_request, digest(35U))
             ->code == hl::LookupCode::replay);

  const auto requests_before_mismatch = state.requests.size();
  const auto orders_before_mismatch = state.client_orders.size();
  const auto owners_before_mismatch = state.client_order_owners.size();
  const auto fence_before_mismatch = state.current_fence;
  const auto mismatched_request =
      request_key("principal-a", "request-principal-mismatch");
  const auto mismatched_order =
      client_order_key("principal-b", "order-principal-mismatch");
  const auto mismatch = restarted.reserve(
      account, reserve_command(mismatched_request, mismatched_order,
                               hl::Operation::place_order, digest(36U)));
  assert(!mismatch.has_value());
  assert(mismatch.error().code == hl::StoreErrorCode::invalid_record);
  assert(state.requests.size() == requests_before_mismatch);
  assert(state.client_orders.size() == orders_before_mismatch);
  assert(state.client_order_owners.size() == owners_before_mismatch);
  assert(state.current_fence == fence_before_mismatch);
  assert(restarted.lookup(account, mismatched_request, digest(36U))->code ==
         hl::LookupCode::absent);
}

void test_risk_rejection_and_pre_submit_taxonomy() {
  const auto account = account_binding();
  FakeDurableState state{account};
  FakeDurableOrderStore store{state};

  const auto risk_request = request_key("principal-a", "request-risk-reject");
  const auto risk_order = client_order_key("principal-a", "order-risk-reject");
  const auto risk_fingerprint = digest(40U);
  const auto risk_reserved = store.reserve(
      account, reserve_command(risk_request, risk_order,
                               hl::Operation::place_order, risk_fingerprint));
  assert(risk_reserved.has_value());
  const auto risk_rejection =
      make_local_rejection(risk_request, risk_order,
                           hl::OutcomeFailureCategory::risk,
                           hl::OutcomeReason::risk_rejected);
  const hl::RiskDecisionRecord rejected_decision{
      hl::RiskDecision::rejected, std::nullopt, risk_rejection};
  const auto rejected = store.record_risk_decision(
      account, risk_request, risk_reserved->request->fence, rejected_decision);
  assert(rejected.has_value());
  assert(rejected->current.status ==
         hl::DurableRequestStatus::risk_rejected);
  assert(!rejected->current.risk.has_value());
  assert(rejected->replay.has_value());
  assert(rejected->replay->normalized == risk_rejection);
  assert(rejected->replay->response_json ==
         serialize_client_outcome(*rejected->replay));
  const auto risk_replay =
      store.lookup(account, risk_request, risk_fingerprint);
  assert(risk_replay->code == hl::LookupCode::replay);
  assert(risk_replay->replay->response_json ==
         rejected->replay->response_json);

  const auto retry_request =
      request_key("principal-a", "request-retryable-signing");
  const auto retry_order =
      client_order_key("principal-a", "order-retryable-signing");
  const auto retry_reserved = store.reserve(
      account, reserve_command(retry_request, retry_order,
                               hl::Operation::place_order, digest(41U)));
  assert(retry_reserved.has_value());
  assert(store
             .record_risk_decision(account, retry_request,
                                   retry_reserved->request->fence,
                                   risk_approval("risk-retryable"))
             .has_value());
  const auto retryable =
      make_local_rejection(retry_request, retry_order,
                           hl::OutcomeFailureCategory::signing,
                           hl::OutcomeReason::signer_unavailable, true);
  const auto retryable_failure = store.record_pre_submit_failure(
      account, retry_request, retry_reserved->request->fence, retryable);
  assert(retryable_failure.has_value());
  assert(retryable_failure->current.status ==
         hl::DurableRequestStatus::retryable_pre_submit);
  assert(!retryable_failure->current.outcome.has_value());
  assert(!retryable_failure->replay.has_value());
  const auto reapproved = store.record_risk_decision(
      account, retry_request, retry_reserved->request->fence,
      risk_approval("risk-revalidated"));
  assert(reapproved.has_value());
  assert(reapproved->current.status ==
         hl::DurableRequestStatus::risk_approved);

  const auto invalid_request =
      request_key("principal-a", "request-invalid-local");
  const auto invalid_order =
      client_order_key("principal-a", "order-invalid-local");
  const auto invalid_fingerprint = digest(42U);
  const auto invalid_reserved = store.reserve(
      account, reserve_command(invalid_request, invalid_order,
                               hl::Operation::place_order,
                               invalid_fingerprint));
  assert(invalid_reserved.has_value());
  assert(store
             .record_risk_decision(account, invalid_request,
                                   invalid_reserved->request->fence,
                                   risk_approval("risk-invalid"))
             .has_value());
  const auto invalid =
      make_local_rejection(invalid_request, invalid_order,
                           hl::OutcomeFailureCategory::validation,
                           hl::OutcomeReason::invalid_request);
  const auto invalid_failure = store.record_pre_submit_failure(
      account, invalid_request, invalid_reserved->request->fence, invalid);
  assert(invalid_failure.has_value());
  assert(invalid_failure->current.status ==
         hl::DurableRequestStatus::invalid_rejected);
  assert(invalid_failure->replay.has_value());
  assert(store.lookup(account, invalid_request, invalid_fingerprint)->code ==
         hl::LookupCode::replay);

  const auto upstream_request =
      request_key("principal-a", "request-upstream-reject");
  const auto upstream_order =
      client_order_key("principal-a", "order-upstream-reject");
  const auto upstream_reserved = store.reserve(
      account, reserve_command(upstream_request, upstream_order,
                               hl::Operation::place_order, digest(43U)));
  assert(upstream_reserved.has_value());
  assert(store
             .record_risk_decision(account, upstream_request,
                                   upstream_reserved->request->fence,
                                   risk_approval("risk-upstream"))
             .has_value());
  const auto upstream_rejection =
      make_outcome(upstream_request, upstream_order,
                   hl::CanonicalOrderOutcome::rejected,
                   hl::OutcomeReason::exchange_rejected);
  const auto false_upstream = store.record_pre_submit_failure(
      account, upstream_request, upstream_reserved->request->fence,
      upstream_rejection);
  assert(!false_upstream.has_value());
  assert(false_upstream.error().code == hl::StoreErrorCode::invalid_record);
  assert(store.lookup(account, upstream_request, digest(43U))
             ->request->status == hl::DurableRequestStatus::risk_approved);
  assert(store
             .arm_submission(account, upstream_request,
                             upstream_reserved->request->fence, digest(44U),
                             101U)
             .has_value());
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> upstream_commit;
  store.commit(account, upstream_reserved->request->fence, upstream_rejection,
               [&](auto result) { upstream_commit = std::move(result); });
  assert(upstream_commit.has_value());
  assert(upstream_commit->has_value());
  assert(store.lookup(account, upstream_request, digest(43U))
             ->request->status ==
         hl::DurableRequestStatus::upstream_rejected);
}

void test_t4_state_and_immutable_correlation() {
  const auto account = account_binding();
  FakeDurableState state{account};
  FakeDurableOrderStore store{state};
  const auto request = request_key("principal-a", "request-t4");
  const auto order = client_order_key("principal-a", "order-t4");
  const auto fingerprint = digest(50U);
  const auto reserved = store.reserve(
      account, reserve_command(request, order, hl::Operation::place_order,
                               fingerprint));
  assert(reserved.has_value());
  const auto fence = reserved->request->fence;
  const auto accepted = make_outcome(
      request, order, hl::CanonicalOrderOutcome::accepted,
      hl::OutcomeReason::acknowledged);

  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> before_arm;
  store.commit(account, fence, accepted,
               [&](auto result) { before_arm = std::move(result); });
  assert(before_arm.has_value());
  assert(!before_arm->has_value());
  assert(before_arm->error().code == hl::StoreErrorCode::invalid_transition);
  assert(store.lookup(account, request, fingerprint)->request->status ==
         hl::DurableRequestStatus::reserved);
  assert(!store.lookup(account, request, fingerprint)
              ->request->outcome.has_value());

  assert(store
             .record_risk_decision(account, request, fence,
                                   risk_approval("risk-t4"))
             .has_value());
  assert(store.arm_submission(account, request, fence, digest(51U), 102U)
             .has_value());

  auto wrong_client = accepted;
  wrong_client.correlation.client_order_id = "different-order";
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> bad_client;
  store.commit(account, fence, std::move(wrong_client),
               [&](auto result) { bad_client = std::move(result); });
  assert(bad_client.has_value());
  assert(!bad_client->has_value());
  assert(bad_client->error().code == hl::StoreErrorCode::invalid_record);
  assert(store.lookup(account, request, fingerprint)->request->status ==
         hl::DurableRequestStatus::submit_armed);
  assert(!store.lookup(account, request, fingerprint)
              ->request->outcome.has_value());

  auto wrong_principal = accepted;
  wrong_principal.correlation.principal_id = principal("principal-b");
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> bad_principal;
  store.commit(account, fence, std::move(wrong_principal),
               [&](auto result) { bad_principal = std::move(result); });
  assert(bad_principal.has_value());
  assert(!bad_principal->has_value());
  assert(bad_principal->error().code == hl::StoreErrorCode::invalid_record);
  assert(store.lookup(account, request, fingerprint)->request->status ==
         hl::DurableRequestStatus::submit_armed);

  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> committed;
  store.commit(account, fence, accepted,
               [&](auto result) { committed = std::move(result); });
  assert(committed.has_value());
  assert(committed->has_value());
  assert((*committed)->code == hl::OutcomeCommitCode::committed);
}

void test_uncertain_work_survives_process_recreation() {
  const auto account = account_binding();
  FakeDurableState durable_state{account};
  FakeDurableOrderStore first_process{durable_state};
  const auto request = request_key("principal-a", "request-uncertain");
  const auto order = client_order_key("principal-a", "client-order-uncertain");
  const auto fingerprint = digest(20U);
  const auto reserve = first_process.reserve(
      account, reserve_command(request, order, hl::Operation::place_order,
                               fingerprint));
  assert(reserve.has_value());
  const auto fence = reserve->request->fence;
  const hl::RiskDecisionRecord risk_approval{
      hl::RiskDecision::approved,
      hl::RiskReservationRecord{
          identifier<hl::RiskReservationId>("risk-uncertain"), 2U, 4U,
          hl::RiskDisposition::reserved},
      std::nullopt};
  assert(first_process
             .record_risk_decision(account, request, fence, risk_approval)
             .has_value());
  assert(first_process
             .arm_submission(account, request, fence, digest(21U), 99U)
             .has_value());

  const auto uncertain = make_outcome(
      request, order, hl::CanonicalOrderOutcome::indeterminate,
      hl::OutcomeReason::response_timeout);
  std::optional<hl::StoreResult<hl::OutcomeCommitResult>> commit;
  first_process.commit(account, fence, uncertain,
                       [&](auto result) { commit = std::move(result); });
  assert(commit.has_value());
  assert(commit->has_value());

  FakeDurableOrderStore restarted_process{durable_state};
  const auto page =
      restarted_process.list_recovery_work(account, hl::RecoveryCursor{}, 16U);
  assert(page.has_value());
  const auto recovered = std::find_if(
      page->records.begin(), page->records.end(), [&](const auto& record) {
        return record.request == request;
      });
  assert(recovered != page->records.end());
  assert(recovered->status == hl::DurableRequestStatus::uncertain);
  assert(recovered->fence == fence);
  assert(recovered->outcome.has_value());
  assert(recovered->outcome->normalized == uncertain);
  assert(restarted_process.health().unresolved_recovery_records == 1U);
}

}  // namespace

int main() {
  test_parser_preserves_write_identity_metadata();
  test_parser_identity_bounds_and_strict_fields();
  test_durable_identifier_exact_bounds();
  test_principal_bound_permanent_identity_and_replay();
  test_reserve_rejections_cancels_and_principal_atomicity();
  test_risk_rejection_and_pre_submit_taxonomy();
  test_t4_state_and_immutable_correlation();
  test_uncertain_work_survives_process_recreation();
}
