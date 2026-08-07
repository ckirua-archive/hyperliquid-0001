#include "../src/runtime/startup_recovery.cpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace hl = hyperliquid;
namespace rt = hyperliquid::runtime;
namespace sr = hyperliquid::runtime::startup_recovery;
using namespace std::chrono_literals;

hl::Sha256Digest digest(std::uint8_t marker) {
  hl::Sha256Digest::Bytes bytes{};
  bytes[0] = static_cast<std::byte>(marker);
  return hl::Sha256Digest{bytes};
}
template <class T>
T identifier(std::string_view text) {
  auto value = T::parse(text);
  assert(value);
  return std::move(*value);
}
central::PrincipalId principal() {
  return identifier<central::PrincipalId>("principal-a");
}
hl::AccountBinding binding() {
  return {identifier<hl::NetworkId>("testnet"), digest(1U)};
}

hl::NormalizedOrderOutcome indeterminate(const hl::RequestKey& request,
                                          const hl::ClientOrderKey& client) {
  hl::SubmissionContext context{
      {request.principal_id, std::string{request.request_id.value()},
       std::string{client.client_order_id.value()}, std::nullopt, 0U},
      hl::OrderGatewayEventKind::placement,
      hl::SubmissionPhase::awaiting_reply,
      {}, std::nullopt, std::nullopt};
  auto outcome = hl::OrderGatewayAdapter::normalize_reconciliation(
      context, {std::nullopt, std::nullopt, {}, std::nullopt, false});
  assert(outcome);
  return *outcome;
}

hl::RecoveryRecord record(std::string_view request_text,
                          std::string_view client_text,
                          std::uint32_t attempts = 0U,
                          hl::DurableRequestStatus status =
                              hl::DurableRequestStatus::uncertain) {
  hl::RequestKey request{principal(), identifier<hl::RequestId>(request_text)};
  hl::ClientOrderKey client{principal(),
                            identifier<hl::ClientOrderId>(client_text)};
  std::optional<hl::PersistedOrderOutcome> outcome;
  if (status == hl::DurableRequestStatus::uncertain)
    outcome = hl::PersistedOrderOutcome{indeterminate(request, client), 1U,
                                        "indeterminate"};
  if (status == hl::DurableRequestStatus::accepted) {
    outcome = hl::PersistedOrderOutcome{
        hl::NormalizedOrderOutcome{
            hl::CanonicalOrderOutcome::accepted,
            hl::OutcomeSource::exchange_response,
            hl::OutcomeFailureCategory::none,
            hl::OutcomeReason::acknowledged,
            {request.principal_id, std::string{request.request_id.value()},
             std::string{client.client_order_id.value()}, std::nullopt, 0U},
            {},
            std::nullopt,
            hl::SubmissionPhase::awaiting_reply,
            false,
            true,
            false},
        2U,
        "accepted"};
  }
  return {request, client, status, hl::Operation::place_order, digest(2U),
          {7U, 2U}, digest(3U), 1U, 1'000, std::nullopt, attempts,
          std::move(outcome)};
}

struct State {
  hl::AccountBinding account{binding()};
  central::FenceToken fence{7U, 2U};
  std::vector<hl::RecoveryRecord> records;
  std::vector<std::int64_t> claim_until;
  std::vector<std::string> claimed;
  std::uint64_t sequence{10U};
  std::int64_t now_ms{2'000};
  std::optional<hl::StoreErrorCode> list_error;
  std::optional<hl::StoreErrorCode> claim_error;
  std::optional<hl::StoreErrorCode> outcome_error;
  bool writer_lock{true};
  bool writable{true};
};

class Store final : public hl::DurableOrderStore {
 public:
  explicit Store(State& state) : state_(state) {}
  const hl::AccountBinding& account_binding() const noexcept override {
    return state_.account;
  }
  hl::StoreResult<central::FenceToken> install_epoch(
      const hl::AccountBinding&, std::uint64_t) override {
    return unsupported<central::FenceToken>(hl::TransactionBoundary::epoch_install);
  }
  hl::StoreResult<hl::ReserveResult> reserve(
      const hl::AccountBinding&, const hl::ReserveCommand&) override {
    return unsupported<hl::ReserveResult>(hl::TransactionBoundary::reserve);
  }
  hl::StoreResult<hl::MutationResult> record_risk_decision(
      const hl::AccountBinding&, const hl::RequestKey&,
      const central::FenceToken&, const hl::RiskDecisionRecord&) override {
    return unsupported<hl::MutationResult>(hl::TransactionBoundary::risk);
  }
  hl::StoreResult<hl::MutationResult> record_pre_submit_failure(
      const hl::AccountBinding&, const hl::RequestKey&,
      const central::FenceToken&, const hl::NormalizedOrderOutcome&) override {
    return unsupported<hl::MutationResult>(
        hl::TransactionBoundary::terminal_commit);
  }
  hl::StoreResult<hl::ArmResult> arm_submission(
      const hl::AccountBinding&, const hl::RequestKey&,
      const central::FenceToken&, hl::Sha256Digest, std::uint64_t) override {
    return unsupported<hl::ArmResult>(hl::TransactionBoundary::arm);
  }
  hl::StoreResult<hl::LookupResult> lookup(
      const hl::AccountBinding&, const hl::RequestKey&,
      const hl::Sha256Digest&) const override {
    return unsupported<hl::LookupResult>(hl::TransactionBoundary::reserve);
  }

  hl::StoreResult<hl::RecoveryPage> list_recovery_work(
      const hl::AccountBinding& account, const hl::RecoveryCursor& cursor,
      std::size_t limit) const override {
    if (account != state_.account) return failure<hl::RecoveryPage>(
        hl::StoreErrorCode::account_mismatch,
        hl::TransactionBoundary::recovery_claim);
    if (state_.list_error) return failure<hl::RecoveryPage>(
        *state_.list_error, hl::TransactionBoundary::recovery_claim);
    std::vector<hl::RecoveryRecord> work;
    for (const auto& item : state_.records) {
      if (item.status == hl::DurableRequestStatus::submit_armed ||
          item.status == hl::DurableRequestStatus::uncertain ||
          (item.status == hl::DurableRequestStatus::accepted && item.outcome &&
           item.outcome->normalized.outcome ==
               hl::CanonicalOrderOutcome::accepted)) {
        work.push_back(item);
      }
    }
    std::ranges::sort(work, {}, [](const auto& item) {
      return sr::detail::position_key(sr::detail::position_of(item));
    });
    std::size_t first = 0U;
    if (cursor.after) {
      while (first < work.size() &&
             !(sr::detail::position_key(*cursor.after) <
               sr::detail::position_key(sr::detail::position_of(work[first]))))
        ++first;
    }
    const std::size_t last = std::min(work.size(), first + limit);
    hl::RecoveryPage page;
    page.records.insert(page.records.end(),
                        work.begin() + static_cast<std::ptrdiff_t>(first),
                        work.begin() + static_cast<std::ptrdiff_t>(last));
    if (last < work.size())
      page.next = hl::RecoveryCursor{
          sr::detail::position_of(page.records.back())};
    return page;
  }

  hl::StoreResult<hl::ClaimResult> claim_reconciliation(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected, std::int64_t now,
      std::int64_t until) override {
    if (account != state_.account) return failure<hl::ClaimResult>(
        hl::StoreErrorCode::account_mismatch,
        hl::TransactionBoundary::recovery_claim);
    if (state_.claim_error) return failure<hl::ClaimResult>(
        *state_.claim_error, hl::TransactionBoundary::recovery_claim);
    auto index = find(request);
    if (!index || state_.records[*index].fence != expected)
      return failure<hl::ClaimResult>(hl::StoreErrorCode::stale_fence,
                                      hl::TransactionBoundary::recovery_claim);
    resize_claims();
    if (state_.claim_until[*index] > now)
      return hl::ClaimResult{hl::ClaimCode::already_claimed,
                             state_.records[*index]};
    auto& item = state_.records[*index];
    ++item.reconcile_attempts;
    state_.claim_until[*index] = until;
    state_.claimed.emplace_back(item.request.request_id.value());
    return hl::ClaimResult{hl::ClaimCode::claimed, item};
  }

  hl::StoreResult<hl::OutcomeCommitResult> record_reconciled_outcome(
      const hl::AccountBinding& account, const hl::RequestKey& request,
      const central::FenceToken& expected,
      const hl::NormalizedOrderOutcome& outcome,
      const hl::ReconciliationEvidence&) override {
    if (account != state_.account) return failure<hl::OutcomeCommitResult>(
        hl::StoreErrorCode::account_mismatch,
        hl::TransactionBoundary::recovery_commit);
    if (state_.outcome_error) return failure<hl::OutcomeCommitResult>(
        *state_.outcome_error, hl::TransactionBoundary::recovery_commit);
    auto index = find(request);
    if (!index || state_.records[*index].fence != expected)
      return failure<hl::OutcomeCommitResult>(
          hl::StoreErrorCode::stale_fence,
          hl::TransactionBoundary::recovery_commit);
    auto& item = state_.records[*index];
    hl::PersistedOrderOutcome persisted{outcome, state_.sequence++, "durable"};
    item.outcome = persisted;
    item.status = outcome.outcome == hl::CanonicalOrderOutcome::indeterminate
                      ? hl::DurableRequestStatus::uncertain
                  : outcome.outcome == hl::CanonicalOrderOutcome::rejected
                      ? hl::DurableRequestStatus::upstream_rejected
                      : hl::DurableRequestStatus::accepted;
    resize_claims();
    state_.claim_until[*index] = 0;
    return hl::OutcomeCommitResult{hl::OutcomeCommitCode::committed,
                                   std::move(persisted)};
  }

  void commit(const hl::AccountBinding&, const central::FenceToken&,
              hl::NormalizedOrderOutcome, Completion completion) override {
    completion(failure<hl::OutcomeCommitResult>(
        hl::StoreErrorCode::invalid_transition,
        hl::TransactionBoundary::terminal_commit));
  }
  hl::StoreHealth health() const override {
    std::size_t unresolved = 0U;
    for (const auto& item : state_.records) {
      if (item.status == hl::DurableRequestStatus::submit_armed ||
          item.status == hl::DurableRequestStatus::uncertain ||
          (item.status == hl::DurableRequestStatus::accepted && item.outcome &&
           item.outcome->normalized.outcome ==
               hl::CanonicalOrderOutcome::accepted)) ++unresolved;
    }
    return {state_.writer_lock, true, true, true, state_.writable,
            state_.fence, unresolved,
            state_.writable ? std::nullopt
                            : std::optional{hl::StoreErrorCode::unavailable}};
  }

 private:
  template <class T>
  static hl::StoreResult<T> failure(hl::StoreErrorCode code,
                                    hl::TransactionBoundary boundary) {
    return std::unexpected(hl::StoreError{code, boundary});
  }
  template <class T>
  static hl::StoreResult<T> unsupported(hl::TransactionBoundary boundary) {
    return failure<T>(hl::StoreErrorCode::invalid_transition, boundary);
  }
  std::optional<std::size_t> find(const hl::RequestKey& request) const {
    for (std::size_t i = 0U; i < state_.records.size(); ++i)
      if (state_.records[i].request == request) return i;
    return std::nullopt;
  }
  void resize_claims() {
    if (state_.claim_until.size() != state_.records.size())
      state_.claim_until.resize(state_.records.size());
  }
  State& state_;
};

class AuditContext final : public rt::AuditTransactionContext {
 public:
  explicit AuditContext(Store& store) : store_(store) {}
  hl::DurableOrderStore* durable_order_store() noexcept override {
    return &store_;
  }
 private:
  Store& store_;
};

class AuditSink final : public rt::DurableAuditSink {
 public:
  AuditSink(State& state, Store& store) : state_(state), store_(store) {}
  std::expected<rt::AuditDurableReceipt, rt::AuditSinkError> transact(
      const rt::AuditEvent& event, rt::AuditStateMutation& mutation) override {
    const State before = state_;
    AuditContext context{store_};
    auto result = mutation.apply(context);
    if (!result || fail) {
      state_ = before;
      return std::unexpected(fail ? rt::AuditSinkError::unavailable
                                  : result.error());
    }
    auto next_hash = rt::compute_audit_record_hash(
        sequence + 1U, 2'000, hash, event);
    assert(next_hash);
    rt::AuditDurableReceipt receipt{sequence + 1U, 2'000, hash, *next_hash};
    ++sequence;
    hash = *next_hash;
    ++commits;
    return receipt;
  }

  std::expected<rt::RecoveryBatchReceipt, rt::AuditSinkError>
  transact_recovery(const rt::RecoveryCheckpointWrite& recovery,
                    std::span<const rt::AuditEvent> events) override {
    if (recovery.account != state_.account ||
        recovery.full_fence != state_.fence ||
        events.size() !=
            recovery.outcomes.size() + recovery.ambiguities.size()) {
      return std::unexpected(rt::AuditSinkError::rejected);
    }
    const State before = state_;
    rt::RecoveryBatchReceipt receipt;
    for (const auto& item : recovery.outcomes) {
      auto committed = store_.record_reconciled_outcome(
          recovery.account, item.request, item.expected_fence, item.outcome,
          item.evidence);
      if (!committed) {
        state_ = before;
        return std::unexpected(rt::AuditSinkError::unavailable);
      }
      receipt.outcomes.push_back(committed->outcome);
    }
    for (const auto& item : recovery.ambiguities) {
      auto found = std::ranges::find_if(
          state_.records,
          [&](const auto& record) { return record.request == item.request; });
      if (found == state_.records.end() || found->fence != item.expected_fence) {
        state_ = before;
        return std::unexpected(rt::AuditSinkError::rejected);
      }
      const auto index =
          static_cast<std::size_t>(found - state_.records.begin());
      if (state_.claim_until.size() != state_.records.size())
        state_.claim_until.resize(state_.records.size());
      state_.claim_until[index] = 0;
      found->next_reconcile_at_ms = item.next_reconcile_at_ms;
    }
    if (fail || fail_checkpoint) {
      state_ = before;
      return std::unexpected(rt::AuditSinkError::unavailable);
    }
    for (const auto& event : events) {
      auto next_hash = rt::compute_audit_record_hash(
          sequence + 1U, 2'000, hash, event);
      assert(next_hash);
      receipt.audit_receipts.push_back(
          {sequence + 1U, 2'000, hash, *next_hash});
      ++sequence;
      hash = *next_hash;
    }
    commits += events.size();
    ++checkpoints;
    checkpoint_complete = recovery.reconciliation_complete;
    pending_fence = recovery.full_fence;
    pending_snapshot_generation = recovery.snapshot_generation;
    pending = receipt.outcomes;
    return receipt;
  }

  std::expected<rt::PendingRecoveryProjection, rt::AuditSinkError>
  pending_recovery_projection(const hl::AccountBinding& account) override {
    if (account != state_.account)
      return std::unexpected(rt::AuditSinkError::rejected);
    return rt::PendingRecoveryProjection{
        pending_fence, pending_snapshot_generation, pending};
  }

  std::expected<void, rt::AuditSinkError>
  acknowledge_recovery_projection(
      const hl::AccountBinding& account, const central::FenceToken& fence,
      std::uint64_t snapshot_generation,
      std::uint64_t durable_sequence) override {
    if (account != state_.account || fence != pending_fence ||
        snapshot_generation != pending_snapshot_generation) {
      return std::unexpected(rt::AuditSinkError::rejected);
    }
    const auto expected =
        pending.empty() ? 0U : pending.back().durable_sequence;
    if (durable_sequence != expected)
      return std::unexpected(rt::AuditSinkError::rejected);
    pending.clear();
    pending_fence = {};
    return {};
  }

  bool fail_checkpoint{};
  bool checkpoint_complete{};
  std::size_t checkpoints{};
  std::vector<hl::PersistedOrderOutcome> pending;
  central::FenceToken pending_fence{};
  std::uint64_t pending_snapshot_generation{};
  bool fail{};
  std::size_t commits{};
 private:
  State& state_;
  Store& store_;
  std::uint64_t sequence{};
  hl::Sha256Digest hash{digest(0U)};
};

hl::SnapshotBundle snapshot(std::string account,
                            const hl::AccountBinding& account_binding,
                            std::uint64_t transport_generation,
                            std::uint64_t snapshot_generation,
                            std::span<const hl::RecoveryRecord> records,
                            std::chrono::steady_clock::time_point now,
                            hl::CanonicalOrderOutcome result =
                                hl::CanonicalOrderOutcome::rejected) {
  hl::AccountStateSnapshot account_state{
      .account = account,
      .snapshot_generation = snapshot_generation,
      .exchange_watermark = 100U,
      .fetched_at = now,
      .coverage = {true, true, true, true, true, true},
      .positions = {},
      .balances = {},
      .margin = {},
      .exposure = {},
      .open_orders = {},
      .indeterminate_submissions = {}};
  std::vector<hl::OrderEvidence> evidence;
  std::uint8_t marker = 20U;
  for (const auto& item : records) {
    evidence.push_back({account, item.client_order.client_order_id,
                        std::nullopt, result, {}, 50U, true,
                        {hl::EvidenceSource::startup_order_history, 2'000,
                         digest(marker++)}});
  }
  return {.account = std::move(account),
          .account_binding = account_binding,
          .transport_generation = transport_generation,
          .exchange_watermark = 100U,
          .fetched_at = now,
          .open_orders = {},
          .order_evidence = std::move(evidence),
          .account_state = std::move(account_state),
          .open_orders_coverage = {64U, 1U, true},
          .order_evidence_coverage = {64U, 1U, true},
          .open_orders_evidence = hl::ReconciliationEvidence{
              hl::EvidenceSource::startup_open_orders, 2'000, digest(19U)}};
}

struct Harness {
  State state;
  Store store{state};
  AuditSink audit_sink{state, store};
  rt::AuditAppender audit{audit_sink};
  hl::CommittedOrderProjection orders;
  hl::AccountStateProjection account{"0xabc", 30s};
  std::chrono::steady_clock::time_point now{100s};
  bool canceled{};
  std::size_t queries{};
  std::size_t submits{};
  std::uint8_t audit_id{1U};
  std::vector<central::DependencyEvent> events;
  sr::Config config{"0xabc", state.account, state.fence, 3U, 4U, 7U, 9U,
                    2U, 4U, 3U, 1s, digest(90U), "contract-test"};
  std::function<std::expected<hl::SnapshotBundle, hl::ReconciliationError>(
      std::span<const hl::RecoveryRecord>)> query_override;

  sr::Dependencies dependencies() {
    return {
        store, audit, orders, account,
        [this](std::string_view account_name,
               const hl::AccountBinding& account_binding,
               std::span<const hl::RecoveryRecord> records,
               std::uint64_t transport, std::size_t limit,
               std::size_t pages) {
          ++queries;
          assert(account_name == config.account);
          assert(account_binding == config.account_binding);
          assert(transport == config.transport_generation);
          assert(limit == hl::reconciliation_max_page_limit);
          assert(pages == hl::reconciliation_max_pages);
          if (query_override) return query_override(records);
          return std::expected<hl::SnapshotBundle, hl::ReconciliationError>{
              snapshot(config.account, config.account_binding,
                       config.transport_generation, config.snapshot_generation,
                       records, now)};
        },
        {},
        [this] {
          central::LifecycleSnapshot value;
          value.state = central::LifecycleState::recovering_requests;
          value.guards.store_healthy = state.writable;
          value.guards.writer_lock_held = state.writer_lock;
          value.guards.writer_lease_held = true;
          value.guards.fence_current = true;
          value.guards.lifecycle_generation = config.lifecycle_generation;
          value.guards.fence_token = state.fence;
          value.guards.transport_generation = config.transport_generation;
          return value;
        },
        [this](const central::DependencyEvent& event) {
          events.push_back(event);
          return central::EventDisposition::applied;
        },
        [this] { return now; },
        [this] { return state.now_ms; },
        [this] {
          rt::AuditId id;
          id.bytes[0] = static_cast<std::byte>(audit_id++);
          return id;
        },
        [this] { return canceled; }};
  }
  sr::RunResult run() {
    config.fence_token = state.fence;
    sr::Coordinator coordinator{config, dependencies()};
    return coordinator.run();
  }
  bool saw(central::DependencyEvent::Kind kind) const {
    return std::ranges::any_of(events, [kind](const auto& event) {
      return event.kind == kind;
    });
  }
};

void empty_and_paginated_success() {
  Harness empty;
  auto empty_result = empty.run();
  assert(empty_result.succeeded() && empty_result.pages_scanned == 1U);
  assert(empty.queries == 1U && empty.audit_sink.checkpoints == 1U);
  assert(empty.saw(central::DependencyEvent::Kind::snapshot_committed));
  assert(empty.submits == 0U);

  Harness paged;
  paged.state.records = {
      record("request-c", "client-c"),
      record("request-a", "client-a", 0U,
             hl::DurableRequestStatus::submit_armed),
      record("request-b", "client-b", 0U,
             hl::DurableRequestStatus::accepted)};
  auto result = paged.run();
  assert(result.succeeded() && result.pages_scanned == 2U);
  assert(result.records_claimed == 3U && result.outcomes_committed == 3U);
  assert(result.projections_applied == 3U && paged.audit_sink.commits == 3U);
  assert((paged.state.claimed ==
          std::vector<std::string>{"request-b", "request-a", "request-c"}));
  for (const auto& item : paged.state.records) {
    auto projected = paged.orders.get(
        item.request.principal_id, item.client_order.client_order_id.value());
    assert(projected && projected->normalized.outcome ==
                            hl::CanonicalOrderOutcome::rejected);
  }
  assert(paged.submits == 0U);
}

void crash_restart_resumes_expired_claim() {
  Harness harness;
  harness.state.records = {record("request-crash", "client-crash")};
  harness.query_override = [&harness](auto records) {
    auto result = snapshot(harness.config.account, harness.config.account_binding,
                           harness.config.transport_generation,
                           harness.config.snapshot_generation, records,
                           harness.now);
    harness.canceled = true;
    return std::expected<hl::SnapshotBundle, hl::ReconciliationError>{
        std::move(result)};
  };
  auto crashed = harness.run();
  assert(crashed.classification == sr::FailureClass::canceled);
  assert(crashed.records_claimed == 1U &&
         harness.audit_sink.checkpoints == 0U);
  harness.canceled = false;
  harness.query_override = {};
  harness.state.now_ms += 1'001;
  ++harness.config.recovery_generation;
  ++harness.config.snapshot_generation;
  auto restarted = harness.run();
  assert(restarted.succeeded());
  assert(harness.state.claimed.size() == 2U && harness.submits == 0U);
}

void stale_bindings_fail_before_query() {
  Harness fence;
  fence.config.fence_token = {7U, 1U};
  sr::Coordinator stale{fence.config, fence.dependencies()};
  auto result = stale.run();
  assert(result.code == sr::FailureCode::writer_not_current);
  assert(fence.queries == 0U && fence.audit_sink.checkpoints == 0U);

  Harness generation;
  sr::Coordinator old{generation.config, generation.dependencies()};
  ++generation.config.transport_generation;
  result = old.run();
  assert(result.code == sr::FailureCode::writer_not_current);
  assert(generation.queries == 0U && generation.submits == 0U);
}

void contradictory_partial_and_unresolved_evidence_block() {
  Harness contradiction;
  contradiction.state.records = {record("request-x", "client-x")};
  contradiction.query_override = [&contradiction](auto records) {
    return std::expected<hl::SnapshotBundle, hl::ReconciliationError>{snapshot(
        "wrong-account", contradiction.config.account_binding,
        contradiction.config.transport_generation,
        contradiction.config.snapshot_generation, records,
        contradiction.now)};
  };
  auto result = contradiction.run();
  assert(result.code == sr::FailureCode::reconciliation_failed);
  assert(result.classification == sr::FailureClass::permanent);
  assert(contradiction.audit_sink.checkpoints == 0U);

  Harness partial;
  partial.state.records = {record("request-p", "client-p")};
  partial.query_override = [&partial](auto records) {
    auto value = snapshot(partial.config.account, partial.config.account_binding,
                          partial.config.transport_generation,
                          partial.config.snapshot_generation, records,
                          partial.now);
    value.order_evidence_coverage.complete = false;
    return std::expected<hl::SnapshotBundle, hl::ReconciliationError>{
        std::move(value)};
  };
  result = partial.run();
  assert(result.code == sr::FailureCode::unresolved_evidence);
  assert(result.classification == sr::FailureClass::blocking_uncertainty);
  assert(result.complete_scan && result.checkpoint_committed);
  assert(!partial.audit_sink.checkpoint_complete);
  assert(result.outcomes_committed == 0U);
  assert(partial.state.records.front().outcome->normalized.outcome ==
         hl::CanonicalOrderOutcome::indeterminate);
  assert(partial.store.health().unresolved_recovery_records == 1U);
  assert(!partial.saw(central::DependencyEvent::Kind::snapshot_committed));

  Harness unresolved;
  unresolved.state.records = {record("request-u", "client-u")};
  unresolved.query_override = [&unresolved](auto records) {
    return std::expected<hl::SnapshotBundle, hl::ReconciliationError>{snapshot(
        unresolved.config.account, unresolved.config.account_binding,
        unresolved.config.transport_generation,
        unresolved.config.snapshot_generation, records, unresolved.now,
        hl::CanonicalOrderOutcome::accepted)};
  };
  result = unresolved.run();
  assert(result.classification == sr::FailureClass::blocking_uncertainty);
  assert(result.complete_scan && result.checkpoint_committed);
  assert(!unresolved.audit_sink.checkpoint_complete);
  assert(result.outcomes_committed == 0U);
  assert(unresolved.state.records.front().outcome->normalized.outcome ==
         hl::CanonicalOrderOutcome::indeterminate);
  assert(unresolved.saw(
      central::DependencyEvent::Kind::recovery_work_unresolved));
  assert(!unresolved.saw(central::DependencyEvent::Kind::snapshot_committed));
  assert(unresolved.store.health().unresolved_recovery_records == 1U);
  assert(unresolved.submits == 0U);
}

void audit_store_checkpoint_failures_are_closed() {
  Harness audit;
  audit.state.records = {record("request-audit", "client-audit")};
  audit.audit_sink.fail = true;
  auto result = audit.run();
  assert(result.code == sr::FailureCode::checkpoint_failed);
  assert(result.projections_applied == 0U &&
         audit.audit_sink.checkpoints == 0U);
  assert(audit.store.health().unresolved_recovery_records == 1U);

  Harness store;
  store.state.records = {record("request-store", "client-store")};
  store.state.outcome_error = hl::StoreErrorCode::io;
  result = store.run();
  assert(result.code == sr::FailureCode::checkpoint_failed);
  assert(store.audit_sink.commits == 0U &&
         store.audit_sink.checkpoints == 0U);
  assert(result.projections_applied == 0U);

  Harness checkpoint;
  checkpoint.state.records = {record("request-cp", "client-cp")};
  checkpoint.audit_sink.fail_checkpoint = true;
  result = checkpoint.run();
  assert(result.code == sr::FailureCode::checkpoint_failed);
  assert(result.outcomes_committed == 0U && result.projections_applied == 0U);
  assert(checkpoint.store.health().unresolved_recovery_records == 1U);
  assert(checkpoint.saw(central::DependencyEvent::Kind::snapshot_failed));
  assert(!checkpoint.saw(central::DependencyEvent::Kind::snapshot_committed));
  assert(checkpoint.submits == 0U);
}

void hard_caps_and_clean_cancel() {
  Harness exact;
  exact.config.page_limit = 2U;
  exact.config.maximum_pages = 2U;
  exact.state.records = {
      record("exact-1", "exact-order-1"),
      record("exact-2", "exact-order-2"),
      record("exact-3", "exact-order-3"),
      record("exact-4", "exact-order-4")};
  auto exact_result = exact.run();
  assert(exact_result.succeeded() && exact_result.pages_scanned == 2U);
  assert(exact_result.records_scanned ==
         exact.config.page_limit * exact.config.maximum_pages);
  Harness pages;
  pages.config.page_limit = 1U;
  pages.config.maximum_pages = 1U;
  pages.state.records = {record("request-1", "client-1"),
                         record("request-2", "client-2")};
  auto result = pages.run();
  assert(result.code == sr::FailureCode::page_cap_exceeded);
  assert(!result.complete_scan && pages.queries == 0U &&
         pages.audit_sink.checkpoints == 0U);

  Harness attempts;
  attempts.state.records = {
      record("request-max", "client-max",
             attempts.config.maximum_reconcile_attempts)};
  result = attempts.run();
  assert(result.code == sr::FailureCode::attempt_cap_exceeded);
  assert(result.classification == sr::FailureClass::blocking_uncertainty);
  assert(result.complete_scan && attempts.queries == 0U);
  assert(attempts.saw(
      central::DependencyEvent::Kind::recovery_work_unowned));

  Harness canceled;
  canceled.canceled = true;
  result = canceled.run();
  assert(result.classification == sr::FailureClass::canceled);
  assert(canceled.events.empty() && canceled.queries == 0U &&
         canceled.audit_sink.checkpoints == 0U && canceled.submits == 0U);
}
class LifecycleClock final : public central::LifecycleClock {
 public:
  std::chrono::steady_clock::time_point now() const noexcept override {
    return std::chrono::steady_clock::time_point{100s};
  }
};

class LifecycleScheduler final : public central::RetryScheduler {
 public:
  central::ScheduledTaskId schedule_at(
      std::chrono::steady_clock::time_point,
      std::function<void()> callback) override {
    callbacks.push_back(std::move(callback));
    return next++;
  }
  void cancel(central::ScheduledTaskId) noexcept override {}
  central::ScheduledTaskId next{1U};
  std::vector<std::function<void()>> callbacks;
};

class LifecycleJitter final : public central::JitterSource {
 public:
  double next() override { return 0.0; }
};

void nonempty_run_uses_authoritative_lifecycle_dispatcher() {
  LifecycleClock clock;
  LifecycleScheduler scheduler;
  LifecycleJitter jitter;
  central::StartupCoordinator lifecycle{
      "0xabc", 7U, clock, scheduler, jitter, central::LifecycleTiming{}};
  lifecycle.start();
  const auto apply = [&](central::DependencyEvent::Kind kind,
                         std::uint64_t dependency = 0U) {
    const auto snapshot = lifecycle.snapshot();
    central::DependencyEvent event{
        .kind = kind,
        .lifecycle_generation = snapshot.guards.lifecycle_generation,
        .dependency_generation = dependency};
    if (snapshot.guards.fence_token != central::FenceToken{})
      event.fence_token = snapshot.guards.fence_token;
    if (snapshot.guards.transport_generation != 0U)
      event.transport_generation = snapshot.guards.transport_generation;
    assert(lifecycle.on_event(event) == central::EventDisposition::applied);
  };
  apply(central::DependencyEvent::Kind::configuration_validated);
  apply(central::DependencyEvent::Kind::signer_validated);
  apply(central::DependencyEvent::Kind::authentication_validated);
  apply(central::DependencyEvent::Kind::secret_validated);
  apply(central::DependencyEvent::Kind::store_opened);
  apply(central::DependencyEvent::Kind::audit_validated);
  apply(central::DependencyEvent::Kind::writer_lock_acquired);
  {
    auto lease = central::DependencyEvent{
        .kind = central::DependencyEvent::Kind::writer_lease_acquired,
        .lifecycle_generation =
            lifecycle.snapshot().guards.lifecycle_generation,
        .dependency_generation = 1U,
        .fence_token = central::FenceToken{7U, 2U}};
    assert(lifecycle.on_event(lease) == central::EventDisposition::applied);
  }
  apply(central::DependencyEvent::Kind::private_egress_enabled);
  {
    auto upstream = central::DependencyEvent{
        .kind = central::DependencyEvent::Kind::upstream_connected,
        .lifecycle_generation =
            lifecycle.snapshot().guards.lifecycle_generation,
        .dependency_generation = 1U,
        .fence_token = central::FenceToken{7U, 2U},
        .transport_generation = 1U};
    assert(lifecycle.on_event(upstream) == central::EventDisposition::applied);
  }
  assert(lifecycle.snapshot().state ==
         central::LifecycleState::recovering_requests);
  assert(!lifecycle.snapshot().ready);

  Harness harness;
  harness.state.records = {record("request-real", "client-real")};
  harness.config.lifecycle_generation =
      lifecycle.snapshot().guards.lifecycle_generation;
  harness.config.recovery_generation = 1U;
  harness.config.transport_generation = 1U;
  harness.config.snapshot_generation = 1U;
  auto dependencies = harness.dependencies();
  dependencies.lifecycle_snapshot = [&] { return lifecycle.snapshot(); };
  dependencies.publish_lifecycle =
      [&](const central::DependencyEvent& event) {
        return lifecycle.on_event(event);
      };
  sr::Coordinator recovery{harness.config, std::move(dependencies)};
  const auto result = recovery.run();
  assert(result.succeeded() && result.records_claimed == 1U);
  const auto completed = lifecycle.snapshot();
  assert((completed.guards.fence_token == central::FenceToken{7U, 2U}));
  assert(completed.guards.initial_checkpoint_committed);
  assert(!completed.ready);
  assert(completed.state == central::LifecycleState::reconciling_snapshot);
  apply(central::DependencyEvent::Kind::projection_current, 1U);
  assert(!lifecycle.snapshot().ready);
  apply(central::DependencyEvent::Kind::risk_validated, 1U);
  assert(!lifecycle.snapshot().ready);
  apply(central::DependencyEvent::Kind::kill_switch_disengaged, 1U);
  assert(lifecycle.snapshot().ready);
  assert(lifecycle.snapshot().state == central::LifecycleState::serving);
}
}  // namespace

int main() {
  empty_and_paginated_success();
  crash_restart_resumes_expired_claim();
  stale_bindings_fail_before_query();
  contradictory_partial_and_unresolved_evidence_block();
  audit_store_checkpoint_failures_are_closed();
  hard_caps_and_clean_cancel();
  nonempty_run_uses_authoritative_lifecycle_dispatcher();
}
