#include "risk.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <type_traits>
#include <utility>

namespace hyperliquid::risk {
namespace {

constexpr auto kFuturePriceTolerance = std::chrono::milliseconds{50};

[[nodiscard]] IntentKind intent_kind(const OrderIntent& intent) noexcept {
  return std::visit(
      [](const auto& value) noexcept -> IntentKind {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, PlaceIntent>) return IntentKind::place;
        if constexpr (std::is_same_v<T, CancelIntent>) return IntentKind::cancel;
        if constexpr (std::is_same_v<T, AmendIntent>) return IntentKind::amend;
        if constexpr (std::is_same_v<T, BatchPlaceIntent>)
          return IntentKind::batch_place;
        return IntentKind::batch_cancel;
      },
      intent);
}

[[nodiscard]] bool is_cancel(const OrderIntent& intent) noexcept {
  return std::holds_alternative<CancelIntent>(intent) ||
         std::holds_alternative<BatchCancelIntent>(intent);
}

struct Candidate {
  const OrderRequest* order;
  std::optional<std::size_t> item_index;
  Decimal18 price{};
  Decimal18 size{};
};

[[nodiscard]] RiskRejection rejection(RiskCode code, PolicyEpoch epoch,
                                      Revision revision = 0,
                                      std::optional<std::int64_t> asset = {},
                                      std::optional<std::size_t> item = {}) {
  return RiskRejection{code, asset, item, epoch, revision};
}

struct ReservationFailure {
  RiskCode code;
  std::optional<KillReason> kill_reason;
};

[[nodiscard]] constexpr ReservationFailure reservation_failure(
    ReservationError error) noexcept {
  switch (error) {
    case ReservationError::state_conflict:
      return {RiskCode::state_conflict, std::nullopt};
    case ReservationError::audit_unavailable:
      return {RiskCode::audit_unavailable, KillReason::audit_unavailable};
    case ReservationError::unavailable:
      return {RiskCode::internal_failure, KillReason::store_unavailable};
    case ReservationError::internal:
      return {RiskCode::internal_failure, KillReason::internal_failure};
  }
  return {RiskCode::internal_failure, KillReason::internal_failure};
}

[[nodiscard]] std::vector<Candidate> candidates(const OrderIntent& intent) {
  std::vector<Candidate> result;
  if (const auto* place = std::get_if<PlaceIntent>(&intent)) {
    result.push_back(Candidate{&place->order, std::nullopt});
  } else if (const auto* amend = std::get_if<AmendIntent>(&intent)) {
    result.push_back(Candidate{&amend->replacement, std::nullopt});
  } else if (const auto* batch = std::get_if<BatchPlaceIntent>(&intent)) {
    result.reserve(batch->orders.size());
    for (std::size_t index = 0; index < batch->orders.size(); ++index)
      result.push_back(Candidate{&batch->orders[index], index});
  }
  return result;
}

[[nodiscard]] std::vector<std::int64_t> requested_assets(
    std::span<const Candidate> values) {
  std::vector<std::int64_t> result;
  result.reserve(values.size());
  for (const Candidate& value : values) result.push_back(value.order->asset);
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

[[nodiscard]] std::expected<SignedDecimal18, DecimalError> signed_quantity(
    bool is_buy, Decimal18 size) noexcept {
  return SignedDecimal18::from_sign_and_magnitude(
      is_buy ? DecimalSign::positive : DecimalSign::negative, size);
}

[[nodiscard]] bool same_nonzero_sign(SignedDecimal18 left,
                                     SignedDecimal18 right) noexcept {
  return !left.is_zero() && !right.is_zero() && left.sign() == right.sign();
}

[[nodiscard]] bool opposite_nonzero_sign(SignedDecimal18 left,
                                         SignedDecimal18 right) noexcept {
  return !left.is_zero() && !right.is_zero() && left.sign() != right.sign();
}

struct WorkingOpen {
  std::int64_t asset;
  SignedDecimal18 quantity;
  bool reduce_only;
};

[[nodiscard]] SignedDecimal18 settled_for(const RiskSnapshot& snapshot,
                                          std::int64_t asset) noexcept {
  const auto found = std::lower_bound(
      snapshot.positions.begin(), snapshot.positions.end(), asset,
      [](const PositionState& position, std::int64_t wanted) {
        return position.asset < wanted;
      });
  if (found == snapshot.positions.end() || found->asset != asset)
    return SignedDecimal18::zero();
  return found->settled_quantity;
}

[[nodiscard]] const MarketPrice* price_for(const RiskSnapshot& snapshot,
                                           std::int64_t asset) noexcept {
  const auto found = std::lower_bound(
      snapshot.prices.begin(), snapshot.prices.end(), asset,
      [](const MarketPrice& price, std::int64_t wanted) {
        return price.asset < wanted;
      });
  return found == snapshot.prices.end() || found->asset != asset ? nullptr
                                                                 : &*found;
}

[[nodiscard]] std::expected<SignedDecimal18, DecimalError> scenario_quantity(
    SignedDecimal18 settled, std::span<const WorkingOpen> open,
    std::int64_t asset, DecimalSign side) noexcept {
  auto result = settled;
  for (const auto& existing : open) {
    if (existing.asset == asset && existing.quantity.sign() == side) {
      auto sum = checked_add(result, existing.quantity);
      if (!sum) return std::unexpected(sum.error());
      result = *sum;
    }
  }
  return result;
}

[[nodiscard]] std::expected<NotionalUnits, DecimalError> gross_for_asset(
    SignedDecimal18 settled, std::span<const WorkingOpen> open,
    std::int64_t asset, DecimalSign side, Decimal18 reference) noexcept {
  const auto projected = scenario_quantity(settled, open, asset, side);
  if (!projected) return std::unexpected(projected.error());
  return multiply(absolute(*projected), reference);
}

[[nodiscard]] std::expected<void, DecimalError> replace_gross(
    AggregateRisk& aggregate, NotionalUnits old_value,
    NotionalUnits new_value) noexcept {
  if (new_value >= old_value) {
    auto updated = checked_add_notional(aggregate.gross_reference_exposure,
                                        new_value - old_value);
    if (!updated) return std::unexpected(updated.error());
    aggregate.gross_reference_exposure = *updated;
  } else {
    auto updated = checked_subtract_notional(aggregate.gross_reference_exposure,
                                             old_value - new_value);
    if (!updated) return std::unexpected(updated.error());
    aggregate.gross_reference_exposure = *updated;
  }
  return {};
}

[[nodiscard]] std::expected<void, DecimalError> replace_reservation(
    AggregateRisk& aggregate, NotionalUnits released,
    std::uint32_t released_count, NotionalUnits added,
    std::uint32_t added_count) noexcept {
  if (aggregate.open_order_count < released_count)
    return std::unexpected(DecimalError::arithmetic_overflow);
  aggregate.open_order_count -= released_count;
  if (added_count > std::numeric_limits<std::uint32_t>::max() -
                        aggregate.open_order_count)
    return std::unexpected(DecimalError::arithmetic_overflow);
  aggregate.open_order_count += added_count;
  auto after_release = checked_subtract_notional(
      aggregate.reserved_reference_notional, released);
  if (!after_release) return std::unexpected(after_release.error());
  auto after_add = checked_add_notional(*after_release, added);
  if (!after_add) return std::unexpected(after_add.error());
  aggregate.reserved_reference_notional = *after_add;
  return {};
}

[[nodiscard]] bool exceeds_notional(NotionalUnits value,
                                    Decimal18 limit) noexcept {
  return value > as_notional(limit);
}

[[nodiscard]] std::expected<void, RiskRejection> check_aggregate(
    const AggregateRisk& value, const AggregateRisk& prior,
    const AggregateLimits& limits, bool strictly_reducing,
    RiskCode count_code, RiskCode notional_code, RiskCode exposure_code,
    PolicyEpoch epoch, Revision revision, const Candidate& candidate) {
  if (value.open_order_count > limits.max_open_orders)
    return std::unexpected(rejection(count_code, epoch, revision,
                                     candidate.order->asset,
                                     candidate.item_index));
  if (exceeds_notional(value.reserved_reference_notional,
                       limits.max_reserved_reference_notional))
    return std::unexpected(rejection(notional_code, epoch, revision,
                                     candidate.order->asset,
                                     candidate.item_index));
  const bool reduces_existing_excess =
      strictly_reducing &&
      value.gross_reference_exposure < prior.gross_reference_exposure;
  if (exceeds_notional(value.gross_reference_exposure,
                       limits.max_gross_reference_exposure) &&
      !reduces_existing_excess)
    return std::unexpected(rejection(exposure_code, epoch, revision,
                                     candidate.order->asset,
                                     candidate.item_index));
  return {};
}

[[nodiscard]] bool valid_reason(std::string_view reason) noexcept {
  if (reason.empty() || reason.size() > 256) return false;
  return std::all_of(reason.begin(), reason.end(), [](char raw) {
    const auto value = static_cast<unsigned char>(raw);
    return value >= 0x20U && value <= 0x7eU;
  });
}

}  // namespace

std::string_view risk_code(RiskCode code) noexcept {
  constexpr std::array names{
      "risk_kill_switch",
      "risk_asset_not_allowed",
      "risk_decimal_out_of_range",
      "risk_arithmetic_overflow",
      "risk_batch_size_limit",
      "risk_order_size_limit",
      "risk_order_notional_limit",
      "risk_market_snapshot_unavailable",
      "risk_market_data_stale",
      "risk_reference_price_unavailable",
      "risk_price_band",
      "risk_account_snapshot_unavailable",
      "risk_account_state_stale",
      "risk_initial_reconciliation_required",
      "risk_reduce_only_no_position",
      "risk_reduce_only_wrong_side",
      "risk_reduce_only_exceeds_position",
      "risk_position_limit",
      "risk_asset_exposure_limit",
      "risk_principal_open_order_limit",
      "risk_principal_notional_limit",
      "risk_principal_exposure_limit",
      "risk_account_open_order_limit",
      "risk_account_notional_limit",
      "risk_account_exposure_limit",
      "risk_global_open_order_limit",
      "risk_global_notional_limit",
      "risk_global_exposure_limit",
      "risk_amend_target_unknown",
      "risk_amend_ownership_conflict",
      "risk_state_conflict",
      "risk_audit_unavailable",
      "risk_internal_failure",
  };
  const auto index = static_cast<std::size_t>(code);
  return index < names.size() ? names[index] : "risk_internal_failure";
}

RiskPermit::RiskPermit(RiskReservationId reservation_id,
                       PolicyEpoch policy_epoch, Revision snapshot_revision,
                       std::vector<RiskDelta> deltas)
    : reservation_id_(std::move(reservation_id)),
      policy_epoch_(policy_epoch),
      snapshot_revision_(snapshot_revision),
      deltas_(std::move(deltas)) {}

const RiskReservationId& RiskPermit::reservation_id() const noexcept {
  return reservation_id_;
}
PolicyEpoch RiskPermit::policy_epoch() const noexcept { return policy_epoch_; }
Revision RiskPermit::snapshot_revision() const noexcept {
  return snapshot_revision_;
}
std::span<const RiskDelta> RiskPermit::deltas() const noexcept {
  return deltas_;
}

KillSwitchSnapshot RuntimeRiskControl::snapshot() const noexcept {
  std::scoped_lock lock{state_mutex_};
  return state_;
}

void RuntimeRiskControl::engage(KillReason reason) noexcept {
  std::scoped_lock lock{state_mutex_};
  if (state_.engaged) return;
  state_.engaged = true;
  ++state_.generation;
  state_.reason = reason;
}

std::expected<KillSwitchSnapshot, KillSwitchError>
RuntimeRiskControl::disengage(const central::PrincipalId&,
                              std::string_view reason,
                              std::uint64_t expected_generation) noexcept {
  if (!valid_reason(reason))
    return std::unexpected(KillSwitchError::invalid_reason);
  std::scoped_lock lock{state_mutex_};
  if (!state_.engaged || state_.generation != expected_generation)
    return std::unexpected(KillSwitchError::generation_conflict);
  state_.engaged = false;
  ++state_.generation;
  state_.reason = KillReason::operator_request;
  return state_;
}

RiskService::RiskService(const RiskPolicyPublisher& policies,
                         RuntimeRiskControl& control,
                         const RiskSnapshotProvider& snapshots,
                         RiskReservationStore& reservations,
                         RiskAuditSink& audit) noexcept
    : policies_(policies),
      control_(control),
      snapshots_(snapshots),
      reservations_(reservations),
      audit_(audit) {}

std::expected<RiskPermit, RiskRejection> RiskService::evaluate_and_reserve(
    const OrderIntent& intent, const RiskContext& context) noexcept {
  std::shared_ptr<const RiskPolicy> policy;
  RiskRejection terminal = rejection(RiskCode::internal_failure, 0);
  Revision audit_account_revision = 0;
  Revision audit_market_revision = 0;
  Revision audit_ledger_revision = 0;

  const auto audit_rejection = [&](const RiskRejection& rejected) noexcept {
    try {
      RiskDecisionRecord record{
          RiskDecision::rejected,
          intent_kind(intent),
          context.principal_id,
          context.request_id,
          context.client_order_id,
          context.account,
          context.network,
          rejected.policy_epoch,
          audit_account_revision,
          audit_market_revision,
          audit_ledger_revision,
          rejected.code,
          rejected.asset,
          rejected.item_index,
          std::nullopt,
          context.evaluated_at,
      };
      if (rejected.asset) record.assets.push_back(*rejected.asset);
      if (!audit_.record(record))
        control_.engage(KillReason::audit_unavailable);
    } catch (...) {
      control_.engage(KillReason::audit_unavailable);
    }
  };

  try {
    policy = policies_.snapshot();
    if (!policy) {
      control_.engage(KillReason::internal_failure);
      audit_rejection(terminal);
      return std::unexpected(terminal);
    }
    const auto epoch = policy->epoch();
    terminal.policy_epoch = epoch;
    if (context.account != policy->account() || context.network != policy->network()) {
      control_.engage(KillReason::internal_failure);
      audit_rejection(terminal);
      return std::unexpected(terminal);
    }

    const bool cancel = is_cancel(intent);
    if (!cancel && control_.snapshot().engaged) {
      terminal = rejection(RiskCode::kill_switch, epoch);
      audit_rejection(terminal);
      return std::unexpected(terminal);
    }

    std::vector<Candidate> items = candidates(intent);
    if (const auto* batch = std::get_if<BatchPlaceIntent>(&intent);
        batch && (batch->orders.empty() ||
                  batch->orders.size() > policy->max_batch_orders())) {
      terminal = rejection(RiskCode::batch_size_limit, epoch);
      audit_rejection(terminal);
      return std::unexpected(terminal);
    }
    if (const auto* batch = std::get_if<BatchCancelIntent>(&intent);
        batch && (batch->exchange_order_ids.empty() ||
                  batch->exchange_order_ids.size() > policy->max_batch_orders())) {
      terminal = rejection(RiskCode::batch_size_limit, epoch);
      audit_rejection(terminal);
      return std::unexpected(terminal);
    }

    // Request-wide static categories are completed before any provider call.
    for (const Candidate& item : items) {
      if (!policy->asset_limits(item.order->asset)) {
        terminal = rejection(RiskCode::asset_not_allowed, epoch, 0,
                             item.order->asset, item.item_index);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
    }
    for (Candidate& item : items) {
      auto price = parse_positive_decimal18(item.order->price);
      auto size = parse_positive_decimal18(item.order->size);
      if (!price || !size) {
        const DecimalError error = !price ? price.error() : size.error();
        terminal = rejection(error == DecimalError::arithmetic_overflow
                                 ? RiskCode::arithmetic_overflow
                                 : RiskCode::decimal_out_of_range,
                             epoch, 0, item.order->asset, item.item_index);
        if (terminal.code == RiskCode::arithmetic_overflow)
          control_.engage(KillReason::arithmetic_failure);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
      item.price = *price;
      item.size = *size;
    }
    for (const Candidate& item : items) {
      if (item.size > policy->asset_limits(item.order->asset)->max_order_size) {
        terminal = rejection(RiskCode::order_size_limit, epoch, 0,
                             item.order->asset, item.item_index);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
    }
    for (const Candidate& item : items) {
      if (!notional_at_most(
              item.price, item.size,
              as_notional(policy->asset_limits(item.order->asset)
                              ->max_order_notional))) {
        terminal = rejection(RiskCode::order_notional_limit, epoch, 0,
                             item.order->asset, item.item_index);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
    }

    const auto assets = requested_assets(items);
    for (unsigned attempt = 0; attempt != 2; ++attempt) {
      // Cancels deliberately do not consult exposure, freshness, reconciliation,
      // or the kill switch. They still receive one durable decision.
      if (cancel) {
        RiskDecisionRecord allow_record{
            RiskDecision::allowed, intent_kind(intent), context.principal_id,
            context.request_id, context.client_order_id, context.account,
            context.network, epoch, 0, 0, 0, std::nullopt, std::nullopt,
            std::nullopt, std::nullopt, context.evaluated_at};
        auto reserved = reservations_.compare_and_reserve(
            context, epoch, 0, 0, 0, std::span<const RiskDelta>{},
            allow_record, audit_);
        if (!reserved) {
          if (reserved.error() == ReservationError::state_conflict && attempt == 0)
            continue;
          const ReservationFailure failure =
              reservation_failure(reserved.error());
          terminal = rejection(failure.code, epoch);
          if (failure.kill_reason) control_.engage(*failure.kill_reason);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        return std::move(*reserved);
      }

      auto loaded = snapshots_.snapshot(context.account, context.principal_id,
                                        assets);
      if (!loaded) {
        if (loaded.error() == SnapshotError::internal) {
          control_.engage(KillReason::internal_failure);
          terminal = rejection(RiskCode::internal_failure, epoch);
        } else if (loaded.error() == SnapshotError::account_unavailable) {
          control_.engage(KillReason::provider_unhealthy);
          terminal = rejection(RiskCode::account_snapshot_unavailable, epoch);
        } else {
          control_.engage(KillReason::provider_unhealthy);
          terminal = rejection(RiskCode::market_snapshot_unavailable, epoch);
        }
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
      RiskSnapshot state = std::move(*loaded);
      audit_account_revision = state.account_revision;
      audit_market_revision = state.market_revision;
      audit_ledger_revision = state.ledger_revision;
      terminal.snapshot_revision = state.account_revision;
      if (state.account != context.account) {
        control_.engage(KillReason::internal_failure);
        terminal = rejection(RiskCode::internal_failure, epoch,
                             state.account_revision);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }

      // Sorted uniqueness is part of the coherent-provider contract. Reject a
      // corrupt snapshot rather than making container order affect precedence.
      const auto prices_sorted = std::adjacent_find(
          state.prices.begin(), state.prices.end(),
          [](const MarketPrice& a, const MarketPrice& b) {
            return a.asset >= b.asset;
          });
      const auto positions_sorted = std::adjacent_find(
          state.positions.begin(), state.positions.end(),
          [](const PositionState& a, const PositionState& b) {
            return a.asset >= b.asset;
          });
      if (prices_sorted != state.prices.end() ||
          positions_sorted != state.positions.end()) {
        control_.engage(KillReason::internal_failure);
        terminal = rejection(RiskCode::internal_failure, epoch,
                             state.account_revision);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }

      for (const Candidate& item : items) {
        const MarketPrice* price = price_for(state, item.order->asset);
        bool sequence_regressed = false;
        if (price && price->sequence != 0) {
          std::scoped_lock lock{sequence_mutex_};
          auto found = highest_market_sequences_.find(price->asset);
          sequence_regressed = found != highest_market_sequences_.end() &&
                               price->sequence < found->second;
          if (!sequence_regressed &&
              (found == highest_market_sequences_.end() ||
               price->sequence > found->second))
            highest_market_sequences_[price->asset] = price->sequence;
        }
        if (!price || price->reference_price.units == 0 ||
            price->sequence == 0 || sequence_regressed) {
          terminal = rejection(RiskCode::reference_price_unavailable, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
      }
      for (const Candidate& item : items) {
        const MarketPrice& price = *price_for(state, item.order->asset);
        const bool too_far_future =
            price.observed_at > context.evaluated_at + kFuturePriceTolerance;
        const bool too_old =
            price.observed_at <= context.evaluated_at &&
            context.evaluated_at - price.observed_at > policy->max_market_age();
        if (!price.feed_healthy || too_far_future || too_old) {
          terminal = rejection(RiskCode::market_data_stale, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
      }
      for (const Candidate& item : items) {
        const MarketPrice& price = *price_for(state, item.order->asset);
        const AssetLimits& limits = *policy->asset_limits(item.order->asset);
        auto in_band = within_basis_points(
            item.price, price.reference_price,
            item.order->is_buy ? limits.max_buy_deviation_bps
                               : limits.max_sell_deviation_bps);
        if (!in_band) {
          control_.engage(KillReason::arithmetic_failure);
          terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        if (!*in_band) {
          terminal = rejection(RiskCode::price_band, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
      }
      if (!state.account_healthy) {
        control_.engage(KillReason::provider_unhealthy);
        terminal = rejection(RiskCode::account_snapshot_unavailable, epoch,
                             state.account_revision);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
      if (state.account_observed_at > context.evaluated_at ||
          context.evaluated_at - state.account_observed_at >
              policy->max_account_state_age()) {
        control_.engage(KillReason::provider_unhealthy);
        terminal = rejection(RiskCode::account_state_stale, epoch,
                             state.account_revision);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }
      if (!state.initial_reconciliation_complete) {
        terminal = rejection(RiskCode::initial_reconciliation_required, epoch,
                             state.account_revision);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }

      const OpenRisk* amend_target = nullptr;
      if (const auto* amend = std::get_if<AmendIntent>(&intent)) {
        for (const OpenRisk& open : state.open_risk) {
          if (open.disposition != hyperliquid::RiskDisposition::released &&
              open.exchange_order_id == amend->exchange_order_id) {
            amend_target = &open;
            break;
          }
        }
        if (!amend_target) {
          terminal = rejection(RiskCode::amend_target_unknown, epoch,
                               state.account_revision);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        if (amend_target->principal_id != context.principal_id) {
          terminal = rejection(RiskCode::amend_ownership_conflict, epoch,
                               state.account_revision, amend_target->asset);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        if (amend_target->asset != amend->replacement.asset) {
          terminal = rejection(RiskCode::amend_target_unknown, epoch,
                               state.account_revision,
                               amend->replacement.asset);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
      }

      std::vector<WorkingOpen> working;
      working.reserve(state.open_risk.size() + items.size());
      for (const OpenRisk& open : state.open_risk) {
        if (open.disposition == hyperliquid::RiskDisposition::released) continue;
        working.push_back(WorkingOpen{open.asset, open.remaining_quantity,
                                     open.reduce_only});
      }
      AggregateRisk principal = state.principal;
      AggregateRisk account = state.account_total;
      AggregateRisk global = state.global_total;
      std::vector<RiskDelta> deltas;
      deltas.reserve(items.size());
      bool target_removed = false;

      for (const Candidate& item : items) {
        const auto signed_candidate = signed_quantity(item.order->is_buy,
                                                      item.size);
        if (!signed_candidate) {
          control_.engage(KillReason::arithmetic_failure);
          terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        const MarketPrice& market = *price_for(state, item.order->asset);
        const SignedDecimal18 settled = settled_for(state, item.order->asset);
        auto old_gross = gross_for_asset(
            settled, working, item.order->asset, signed_candidate->sign(),
            market.reference_price);
        if (!old_gross) {
          control_.engage(KillReason::arithmetic_failure);
          terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }

        NotionalUnits released_notional{};
        std::uint32_t released_count = 0;
        if (amend_target && !target_removed) {
          auto found = std::find_if(
              working.begin(), working.end(), [&](const WorkingOpen& open) {
                return open.asset == amend_target->asset &&
                       open.quantity == amend_target->remaining_quantity &&
                       open.reduce_only == amend_target->reduce_only;
              });
          if (found == working.end()) {
            control_.engage(KillReason::internal_failure);
            terminal = rejection(RiskCode::internal_failure, epoch,
                                 state.account_revision);
            audit_rejection(terminal);
            return std::unexpected(terminal);
          }
          working.erase(found);
          released_notional = amend_target->reserved_reference_notional;
          released_count = 1;
          target_removed = true;
        }

        if (item.order->reduce_only) {
          if (settled.is_zero()) {
            terminal = rejection(RiskCode::reduce_only_no_position, epoch,
                                 state.account_revision, item.order->asset,
                                 item.item_index);
            audit_rejection(terminal);
            return std::unexpected(terminal);
          }
          if (!opposite_nonzero_sign(settled, *signed_candidate)) {
            terminal = rejection(RiskCode::reduce_only_wrong_side, epoch,
                                 state.account_revision, item.order->asset,
                                 item.item_index);
            audit_rejection(terminal);
            return std::unexpected(terminal);
          }
          Decimal18 reducing = item.size;
          for (const WorkingOpen& open : working) {
            if (open.asset == item.order->asset && open.reduce_only &&
                open.quantity.sign() == signed_candidate->sign()) {
              auto sum = checked_add(reducing, absolute(open.quantity));
              if (!sum) {
                control_.engage(KillReason::arithmetic_failure);
                terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                                     state.account_revision, item.order->asset,
                                     item.item_index);
                audit_rejection(terminal);
                return std::unexpected(terminal);
              }
              reducing = *sum;
            }
          }
          if (reducing > absolute(settled)) {
            terminal = rejection(RiskCode::reduce_only_exceeds_position, epoch,
                                 state.account_revision, item.order->asset,
                                 item.item_index);
            audit_rejection(terminal);
            return std::unexpected(terminal);
          }
        }

        auto before_candidate = scenario_quantity(
            settled, working, item.order->asset, signed_candidate->sign());
        auto projected = before_candidate;
        if (projected) projected = checked_add(*projected, *signed_candidate);
        if (!projected) {
          control_.engage(KillReason::arithmetic_failure);
          terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        const bool strictly_reducing =
            item.order->reduce_only &&
            absolute(*projected) < absolute(*before_candidate);
        const AssetLimits& asset_limits =
            *policy->asset_limits(item.order->asset);
        if (absolute(*projected) > asset_limits.max_abs_position &&
            !strictly_reducing) {
          terminal = rejection(RiskCode::position_limit, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        const NotionalUnits projected_exposure =
            multiply(absolute(*projected), market.reference_price);
        if (projected_exposure > as_notional(asset_limits.max_abs_exposure) &&
            !strictly_reducing) {
          terminal = rejection(RiskCode::asset_exposure_limit, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }

        const AggregateRisk prior_principal = principal;
        const AggregateRisk prior_account = account;
        const AggregateRisk prior_global = global;
        working.push_back(WorkingOpen{item.order->asset, *signed_candidate,
                                     item.order->reduce_only});
        auto new_gross = gross_for_asset(
            settled, working, item.order->asset, signed_candidate->sign(),
            market.reference_price);
        const NotionalUnits reference_notional =
            multiply(item.size, market.reference_price);
        bool arithmetic_ok = new_gross.has_value();
        for (AggregateRisk* aggregate : {&principal, &account, &global}) {
          if (arithmetic_ok)
            arithmetic_ok = replace_gross(*aggregate, *old_gross,
                                          *new_gross).has_value();
          if (arithmetic_ok)
            arithmetic_ok = replace_reservation(
                                *aggregate, released_notional, released_count,
                                reference_notional, 1)
                                .has_value();
        }
        if (!arithmetic_ok) {
          control_.engage(KillReason::arithmetic_failure);
          terminal = rejection(RiskCode::arithmetic_overflow, epoch,
                               state.account_revision, item.order->asset,
                               item.item_index);
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }

        auto principal_check = check_aggregate(
            principal, prior_principal,
            policy->limits_for(context.principal_id), strictly_reducing,
            RiskCode::principal_open_order_limit,
            RiskCode::principal_notional_limit,
            RiskCode::principal_exposure_limit, epoch, state.account_revision,
            item);
        if (!principal_check) {
          terminal = principal_check.error();
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        auto account_check = check_aggregate(
            account, prior_account, policy->account_limits(),
            strictly_reducing, RiskCode::account_open_order_limit,
            RiskCode::account_notional_limit,
            RiskCode::account_exposure_limit, epoch, state.account_revision,
            item);
        if (!account_check) {
          terminal = account_check.error();
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        auto global_check = check_aggregate(
            global, prior_global, policy->global_limits(), strictly_reducing,
            RiskCode::global_open_order_limit,
            RiskCode::global_notional_limit,
            RiskCode::global_exposure_limit, epoch, state.account_revision,
            item);
        if (!global_check) {
          terminal = global_check.error();
          audit_rejection(terminal);
          return std::unexpected(terminal);
        }
        deltas.push_back(RiskDelta{item.order->asset, *signed_candidate,
                                   reference_notional, 1,
                                   released_notional, released_count});
      }

      RiskDecisionRecord allow_record{
          RiskDecision::allowed,
          intent_kind(intent),
          context.principal_id,
          context.request_id,
          context.client_order_id,
          context.account,
          context.network,
          epoch,
          state.account_revision,
          state.market_revision,
          state.ledger_revision,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          context.evaluated_at,
      };
      allow_record.assets = assets;
      auto reserved = reservations_.compare_and_reserve(
          context, epoch, state.account_revision, state.market_revision,
          state.ledger_revision, deltas, allow_record, audit_);
      if (!reserved) {
        if (reserved.error() == ReservationError::state_conflict && attempt == 0)
          continue;
        const ReservationFailure failure =
            reservation_failure(reserved.error());
        terminal =
            rejection(failure.code, epoch, state.account_revision);
        if (failure.kill_reason) control_.engage(*failure.kill_reason);
        audit_rejection(terminal);
        return std::unexpected(terminal);
      }

      return std::move(*reserved);
    }
  } catch (...) {
    control_.engage(KillReason::internal_failure);
    terminal = rejection(RiskCode::internal_failure,
                         policy ? policy->epoch() : 0,
                         audit_account_revision);
    audit_rejection(terminal);
    return std::unexpected(terminal);
  }

  terminal = rejection(RiskCode::state_conflict,
                       policy ? policy->epoch() : 0,
                       audit_account_revision);
  audit_rejection(terminal);
  return std::unexpected(terminal);
}

}  // namespace hyperliquid::risk
