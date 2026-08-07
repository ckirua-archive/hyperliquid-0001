#include "risk_state.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace hyperliquid::risk {
namespace {

struct Contribution {
  OpenRisk risk;
  std::uint32_t count;
  NotionalUnits additional_account_exposure;
};

[[nodiscard]] bool requested(std::span<const std::int64_t> assets,
                             std::int64_t asset) noexcept {
  return assets.empty() ||
         std::find(assets.begin(), assets.end(), asset) != assets.end();
}

[[nodiscard]] bool add_count(std::uint32_t& target,
                             std::uint32_t value) noexcept {
  if (value > std::numeric_limits<std::uint32_t>::max() - target) return false;
  target += value;
  return true;
}

[[nodiscard]] bool add_notional(NotionalUnits& target,
                                NotionalUnits value) noexcept {
  auto sum = checked_add_notional(target, value);
  if (!sum) return false;
  target = *sum;
  return true;
}

[[nodiscard]] std::optional<std::uint64_t> numeric_exchange_id(
    const ExchangeOrderId& exchange_order_id) noexcept {
  const std::string_view text = exchange_order_id.value();
  std::uint64_t parsed{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (error != std::errc{} || end != text.data() + text.size())
    return std::nullopt;
  return parsed;
}

[[nodiscard]] const IndeterminateSubmissionReservation* find_unknown(
    const AccountStateSnapshot& account,
    const RiskReservationId& reservation_id) noexcept {
  const auto found = std::find_if(
      account.indeterminate_submissions.begin(),
      account.indeterminate_submissions.end(),
      [&](const IndeterminateSubmissionReservation& entry) {
        return entry.reservation_id == reservation_id;
      });
  return found == account.indeterminate_submissions.end() ? nullptr
                                                          : &*found;
}

[[nodiscard]] const AccountOpenOrderState* find_open(
    const AccountStateSnapshot& account,
    const central::PrincipalId& principal_id,
    const ClientOrderId& client_order_id) noexcept {
  const auto found =
      std::find_if(account.open_orders.begin(), account.open_orders.end(),
                   [&](const AccountOpenOrderState& entry) {
                     return entry.client_order.principal_id == principal_id &&
                            entry.client_order.client_order_id ==
                                client_order_id;
                   });
  return found == account.open_orders.end() ? nullptr : &*found;
}

[[nodiscard]] Contribution* find_open_contribution(
    std::vector<Contribution>& contributions,
    const central::PrincipalId& principal_id,
    const ClientOrderId& client_order_id) noexcept {
  const std::string_view client_order = client_order_id.value();
  const auto found =
      std::find_if(contributions.begin(), contributions.end(),
                   [&](const Contribution& contribution) {
                     return contribution.risk.disposition ==
                                RiskDisposition::open &&
                            contribution.risk.principal_id == principal_id &&
                            contribution.risk.client_order_id == client_order;
                   });
  return found == contributions.end() ? nullptr : &*found;
}

[[nodiscard]] bool valid_account_exposure(
    const AccountStateSnapshot& account) noexcept {
  NotionalUnits total{};
  for (const AccountAssetExposure& exposure : account.exposure) {
    NotionalUnits components{};
    if (!add_notional(components, exposure.position_reference_notional) ||
        !add_notional(components, exposure.open_order_reference_notional) ||
        !add_notional(components,
                      exposure.unknown_submission_reference_notional) ||
        components != exposure.total_reference_notional ||
        !add_notional(total, exposure.total_reference_notional)) {
      return false;
    }
  }
  return total == account.margin.total_reference_exposure;
}

[[nodiscard]] bool strictly_sorted_account(
    const AccountStateSnapshot& account) noexcept {
  const bool positions = std::adjacent_find(
      account.positions.begin(), account.positions.end(),
      [](const AccountPositionState& left, const AccountPositionState& right) {
        return left.asset >= right.asset;
      }) == account.positions.end();
  const bool exposure = std::adjacent_find(
      account.exposure.begin(), account.exposure.end(),
      [](const AccountAssetExposure& left,
         const AccountAssetExposure& right) {
        return left.asset >= right.asset;
      }) == account.exposure.end();
  const bool open = std::adjacent_find(
      account.open_orders.begin(), account.open_orders.end(),
      [](const AccountOpenOrderState& left,
         const AccountOpenOrderState& right) {
        return left.client_order >= right.client_order;
      }) == account.open_orders.end();
  const bool unknown = std::adjacent_find(
      account.indeterminate_submissions.begin(),
      account.indeterminate_submissions.end(),
      [](const IndeterminateSubmissionReservation& left,
         const IndeterminateSubmissionReservation& right) {
        return left.reservation_id >= right.reservation_id;
      }) == account.indeterminate_submissions.end();
  return positions && exposure && open && unknown;
}

[[nodiscard]] bool unique_ledger_reservations(
    const DurableRiskLedgerSnapshot& ledger) noexcept {
  for (std::size_t index = 0; index < ledger.reservations.size(); ++index) {
    for (std::size_t other = index + 1; other < ledger.reservations.size();
         ++other) {
      if (ledger.reservations[index].reservation_id ==
          ledger.reservations[other].reservation_id)
        return false;
    }
  }
  return true;
}

[[nodiscard]] std::expected<RiskSnapshot, SnapshotError> adapt(
    const RiskStateView& view, std::string_view expected_account,
    const central::PrincipalId& principal_id,
    std::span<const std::int64_t> assets) {
  if (!view.account || !view.market || !view.ledger)
    return std::unexpected(SnapshotError::unavailable);

  const AccountStateSnapshot& account = *view.account;
  const MarketStateSnapshot& market = *view.market;
  const DurableRiskLedgerSnapshot& ledger = *view.ledger;
  if (account.account != expected_account)
    return std::unexpected(SnapshotError::account_unavailable);
  // Genesis ledgers start at (generation=0, policy_epoch=0) per sqlite schema.
  const bool ledger_meta_inconsistent =
      (ledger.generation == 0U) != (ledger.policy_epoch == 0U);
  if (account.snapshot_generation == 0U ||
      account.exchange_watermark == 0U || market.generation == 0U ||
      ledger_meta_inconsistent || ledger.fence.fence_epoch == 0U ||
      ledger.fence.fence_counter == 0U || !account.coverage.complete() ||
      !strictly_sorted_account(account) || !valid_account_exposure(account) ||
      !unique_ledger_reservations(ledger)) {
    return std::unexpected(SnapshotError::internal);
  }

  RiskSnapshot result{
      account.account,
      account.snapshot_generation,
      market.generation,
      ledger.generation,
      account.fetched_at,
      true,
      ledger.initial_reconciliation_complete,
      {},
      {},
      {},
      AggregateRisk{},
      AggregateRisk{},
      ledger.global_total,
  };

  result.prices.reserve(market.prices.size());
  for (const MarketPrice& price : market.prices) {
    if (requested(assets, price.asset)) result.prices.push_back(price);
  }
  std::sort(result.prices.begin(), result.prices.end(),
            [](const MarketPrice& left, const MarketPrice& right) {
              return left.asset < right.asset;
            });
  if (std::adjacent_find(
          result.prices.begin(), result.prices.end(),
          [](const MarketPrice& left, const MarketPrice& right) {
            return left.asset == right.asset;
          }) != result.prices.end()) {
    return std::unexpected(SnapshotError::internal);
  }

  result.positions.reserve(account.positions.size());
  for (const AccountPositionState& position : account.positions) {
    if (requested(assets, position.asset))
      result.positions.push_back(
          PositionState{position.asset, position.settled_quantity});
  }

  std::vector<Contribution> contributions;
  contributions.reserve(account.open_orders.size() +
                          account.indeterminate_submissions.size() +
                          ledger.reservations.size());

  for (const AccountOpenOrderState& open : account.open_orders) {
    const auto exchange_id = numeric_exchange_id(open.exchange_order_id);
    if (!exchange_id) return std::unexpected(SnapshotError::internal);
    contributions.push_back(Contribution{
        OpenRisk{open.asset,
                 open.client_order.principal_id,
                 std::string{open.client_order.client_order_id.value()},
                 *exchange_id,
                 open.remaining_quantity,
                 open.reserved_reference_notional,
                 open.reduce_only,
                 RiskDisposition::open},
        1U,
        NotionalUnits{}});
  }

  for (const IndeterminateSubmissionReservation& unknown :
       account.indeterminate_submissions) {
    contributions.push_back(Contribution{
        OpenRisk{unknown.asset,
                 unknown.client_order.principal_id,
                 std::string{unknown.client_order.client_order_id.value()},
                 std::nullopt,
                 unknown.maximum_quantity,
                 unknown.reserved_reference_notional,
                 unknown.reduce_only,
                 RiskDisposition::submission_unknown},
        1U,
        NotionalUnits{}});
  }

  for (const DurableRiskReservationState& reservation : ledger.reservations) {
    if (!retains_risk_exposure(reservation.disposition)) continue;
    if (reservation.disposition == RiskDisposition::submission_unknown) {
      if (const auto* unknown =
              find_unknown(account, reservation.reservation_id)) {
        if (reservation.deltas.size() != 1U)
          return std::unexpected(SnapshotError::internal);
        const DurableRiskDelta& durable = reservation.deltas.front();
        if (durable.delta.asset != unknown->asset ||
            durable.delta.open_order_count != 1U ||
            durable.delta.worst_case_quantity != unknown->maximum_quantity ||
            durable.delta.reserved_reference_notional !=
                unknown->reserved_reference_notional ||
            durable.reduce_only != unknown->reduce_only ||
            reservation.principal_id !=
                unknown->client_order.principal_id ||
            reservation.client_order_id !=
                unknown->client_order.client_order_id) {
          return std::unexpected(SnapshotError::internal);
        }
        continue;
      }
    }
    if (reservation.disposition == RiskDisposition::open) {
      if (reservation.account_exchange_watermark == 0U)
        return std::unexpected(SnapshotError::internal);
      if (const auto* open =
              find_open(account, reservation.principal_id,
                        reservation.client_order_id)) {
        if (reservation.deltas.size() != 1U)
          return std::unexpected(SnapshotError::internal);
        const DurableRiskDelta& durable = reservation.deltas.front();
        const RiskDelta& delta = durable.delta;
        if (delta.open_order_count != 1U || delta.asset != open->asset ||
            durable.reduce_only != open->reduce_only) {
          return std::unexpected(SnapshotError::internal);
        }

        const bool exact =
            delta.worst_case_quantity == open->remaining_quantity &&
            delta.reserved_reference_notional ==
                open->reserved_reference_notional;
        if (account.exchange_watermark >
            reservation.account_exchange_watermark) {
          if (!exact) return std::unexpected(SnapshotError::internal);
          continue;
        }
        if (exact) continue;

        if (delta.worst_case_quantity.sign() !=
            open->remaining_quantity.sign()) {
          return std::unexpected(SnapshotError::internal);
        }
        const Decimal18 durable_quantity =
            delta.worst_case_quantity.magnitude();
        const Decimal18 feed_quantity = open->remaining_quantity.magnitude();
        const bool durable_dominates =
            durable_quantity >= feed_quantity &&
            delta.reserved_reference_notional >=
                open->reserved_reference_notional;
        const bool feed_dominates =
            feed_quantity >= durable_quantity &&
            open->reserved_reference_notional >=
                delta.reserved_reference_notional;
        if (!durable_dominates && !feed_dominates)
          return std::unexpected(SnapshotError::internal);
        if (feed_dominates) continue;

        Contribution* contribution = find_open_contribution(
            contributions, reservation.principal_id,
            reservation.client_order_id);
        auto additional = checked_subtract_notional(
            delta.reserved_reference_notional,
            open->reserved_reference_notional);
        if (contribution == nullptr || !additional)
          return std::unexpected(SnapshotError::internal);
        contribution->risk.remaining_quantity =
            delta.worst_case_quantity;
        contribution->risk.reserved_reference_notional =
            delta.reserved_reference_notional;
        contribution->additional_account_exposure = *additional;
        continue;
      }
    }
    for (const DurableRiskDelta& durable : reservation.deltas) {
      const RiskDelta& delta = durable.delta;
      if (delta.open_order_count == 0U)
        return std::unexpected(SnapshotError::internal);
      contributions.push_back(Contribution{
          OpenRisk{delta.asset,
                   reservation.principal_id,
                   std::string{reservation.client_order_id.value()},
                   std::nullopt,
                   delta.worst_case_quantity,
                   delta.reserved_reference_notional,
                   durable.reduce_only,
                   reservation.disposition},
          delta.open_order_count,
          delta.reserved_reference_notional});
    }
  }

  result.open_risk.reserve(contributions.size());
  NotionalUnits account_additional_exposure{};
  for (const Contribution& contribution : contributions) {
    if (!add_count(result.account_total.open_order_count,
                   contribution.count) ||
        !add_notional(result.account_total.reserved_reference_notional,
                      contribution.risk.reserved_reference_notional)) {
      return std::unexpected(SnapshotError::internal);
    }
    if (!add_notional(account_additional_exposure,
                      contribution.additional_account_exposure)) {
      return std::unexpected(SnapshotError::internal);
    }
    if (contribution.risk.principal_id == principal_id) {
      if (!add_count(result.principal.open_order_count, contribution.count) ||
          !add_notional(result.principal.reserved_reference_notional,
                        contribution.risk.reserved_reference_notional) ||
          !add_notional(result.principal.gross_reference_exposure,
                        contribution.risk.reserved_reference_notional)) {
        return std::unexpected(SnapshotError::internal);
      }
    }
    result.open_risk.push_back(contribution.risk);
  }

  result.account_total.gross_reference_exposure =
      account.margin.total_reference_exposure;
  if (!add_notional(result.account_total.gross_reference_exposure,
                    account_additional_exposure)) {
    return std::unexpected(SnapshotError::internal);
  }

  if (result.global_total.open_order_count <
          result.account_total.open_order_count ||
      result.global_total.reserved_reference_notional <
          result.account_total.reserved_reference_notional ||
      result.global_total.gross_reference_exposure <
          result.account_total.gross_reference_exposure) {
    return std::unexpected(SnapshotError::internal);
  }

  std::sort(result.open_risk.begin(), result.open_risk.end(),
            [](const OpenRisk& left, const OpenRisk& right) {
              if (left.asset != right.asset) return left.asset < right.asset;
              if (left.principal_id != right.principal_id)
                return left.principal_id < right.principal_id;
              if (left.client_order_id != right.client_order_id)
                return left.client_order_id < right.client_order_id;
              return left.disposition < right.disposition;
            });
  return result;
}

[[nodiscard]] RiskStateTransactionError internal_transaction_error() noexcept {
  return RiskStateTransactionError{ReservationError::internal, std::nullopt};
}

}  // namespace

RiskStateAdapter::RiskStateAdapter(RiskStateAuthority& authority) noexcept
    : authority_(authority) {}

std::expected<RiskSnapshot, SnapshotError> RiskStateAdapter::snapshot(
    std::string_view account, const central::PrincipalId& principal_id,
    std::span<const std::int64_t> assets) const {
  try {
    auto view = authority_.read(account, principal_id, assets);
    if (!view) return std::unexpected(view.error());
    return adapt(*view, account, principal_id, assets);
  } catch (...) {
    return std::unexpected(SnapshotError::internal);
  }
}

std::expected<RiskPermit, ReservationError>
RiskStateAdapter::compare_and_reserve(
    const RiskContext& context, PolicyEpoch policy_epoch,
    Revision expected_account, Revision expected_market,
    Revision expected_ledger, std::span<const RiskDelta> deltas,
    const RiskDecisionRecord& allow_record, RiskAuditSink& audit) {
  try {
    auto reserved = authority_.compare_and_reserve(
        context, policy_epoch, expected_account, expected_market,
        expected_ledger, deltas, allow_record, audit);
    if (!reserved) return std::unexpected(reserved.error().error);
    return std::move(*reserved);
  } catch (...) {
    return std::unexpected(ReservationError::internal);
  }
}

std::expected<void, RiskStateTransactionError> RiskStateAdapter::apply_outcome(
    const RiskReservationId& reservation_id,
    const central::FenceToken& expected_fence,
    const NormalizedOrderOutcome& outcome) {
  try {
    return authority_.apply_outcome(reservation_id, expected_fence, outcome);
  } catch (...) {
    return std::unexpected(internal_transaction_error());
  }
}

std::expected<void, RiskStateTransactionError> RiskStateAdapter::reconcile(
    const RiskReservationId& reservation_id,
    const central::FenceToken& expected_fence,
    const ReconciledRecoveryRecord& result) {
  try {
    return authority_.reconcile(reservation_id, expected_fence, result);
  } catch (...) {
    return std::unexpected(internal_transaction_error());
  }
}

RiskDisposition risk_disposition_after(
    const NormalizedOrderOutcome& outcome) noexcept {
  switch (outcome.outcome) {
    case CanonicalOrderOutcome::indeterminate:
      return RiskDisposition::submission_unknown;
    case CanonicalOrderOutcome::accepted:
    case CanonicalOrderOutcome::open:
    case CanonicalOrderOutcome::partially_filled:
      return RiskDisposition::open;
    case CanonicalOrderOutcome::filled:
    case CanonicalOrderOutcome::canceled:
    case CanonicalOrderOutcome::rejected:
      return RiskDisposition::released;
  }
  return RiskDisposition::submission_unknown;
}

}  // namespace hyperliquid::risk
