#include "orvyquant/domain/headers/results/cash_asset_fifo_realization.hpp"
#include "orvyquant/domain/headers/results/position_cycle_trade_grouping.hpp"
#include "orvyquant/domain/headers/results/trade_cost_allocation.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>
#include <vector>

namespace {

    using namespace orvyquant;

    constexpr auto instrument = InstrumentId{7};
    constexpr auto usd = static_cast<CurrencyId>(1);
    constexpr auto timestamp = MarketTimestamp{std::chrono::nanoseconds{10}};

    std::optional<Fill> fill(const std::uint64_t execution, const OrderSide side,
                             const std::uint64_t quantity,
                             const InstrumentId target_instrument = instrument,
                             const std::int64_t price_units = 10'000) {
        const auto price = Price::from_scaled_units(price_units);
        const auto units = Quantity::from_scaled_units(quantity);
        if (!price || !units) {
            return std::nullopt;
        }
        return Fill::from_execution(ExecutionId{execution}, OrderId{execution}, target_instrument, side,
                                    price.value(), units.value(), timestamp);
    }

    bool append_execution(RunResult<> &run, const Fill &executed, const std::uint64_t sequence,
                          const Position &before, const Position &after) {
        const auto zero = Money::from_scaled_units(usd, 0, 2);
        if (!zero.has_value()) {
            return false;
        }
        run.committed_facts.executions.push_back(
                {.fill = executed,
                 .cash_posting = {.amount = zero.value(),
                                  .source = executed.execution_id(),
                                  .posting_time = timestamp},
                 .fees = {},
                 .price_scale = PriceScale::from_decimal_places(2),
                 .quantity_decimal_places = 0,
                 .accounting_sequence = sequence});
        run.committed_facts.position_transitions.push_back(
                {.accounting_sequence = sequence,
                 .instrument_id = executed.instrument_id(),
                 .before = before,
                 .after = after,
                 .effective_at = timestamp,
                 .applied_at = timestamp,
                 .source_kind = PositionAccountingSourceKind::Execution,
                 .quantity_decimal_places = 0});
        return true;
    }

    TradeRealizationCoverage complete_coverage() {
        return {.instrument_id = instrument,
                .model = {.name = "cash-asset-fifo", .version = "1"},
                .status = TradeRealizationStatus::Complete,
                .diagnostics = {}};
    }

    /** @brief Two instruments retain separate position-cycle identity in one ordered run. */
    bool groups_multiple_instruments_independently() {
        constexpr auto second_instrument = InstrumentId{8};
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{.effective_at = timestamp, .cash = {}, .positions = {}};
        auto first_position = Position{instrument};
        auto second_position = Position{second_instrument};
        const auto first_buy = fill(11, OrderSide::Buy, 2, instrument, 10'000);
        const auto second_buy = fill(12, OrderSide::Buy, 3, second_instrument, 20'000);
        const auto first_sell = fill(13, OrderSide::Sell, 2, instrument, 11'000);
        const auto second_sell = fill(14, OrderSide::Sell, 3, second_instrument, 19'000);
        if (!first_buy || !second_buy || !first_sell || !second_sell) {
            return false;
        }
        const auto first_before_buy = first_position;
        const auto second_before_buy = second_position;
        if (!first_position.apply_fill(first_buy.value()) ||
            !second_position.apply_fill(second_buy.value())) {
            return false;
        }
        if (!append_execution(run, first_buy.value(), 1, first_before_buy, first_position) ||
            !append_execution(run, second_buy.value(), 2, second_before_buy, second_position)) {
            return false;
        }
        const auto first_before_sell = first_position;
        const auto second_before_sell = second_position;
        if (!first_position.apply_fill(first_sell.value()) ||
            !second_position.apply_fill(second_sell.value())) {
            return false;
        }
        if (!append_execution(run, first_sell.value(), 3, first_before_sell, first_position) ||
            !append_execution(run, second_sell.value(), 4, second_before_sell, second_position)) {
            return false;
        }
        run.final_account = RunAccountSnapshot{.effective_at = timestamp, .cash = {}, .positions = {}};
        const auto stock_terms = StockTerms::from_share_decimal_places(usd, 0);
        const auto output_scale = PriceScale::from_decimal_places(2);
        if (!stock_terms || !output_scale) {
            return false;
        }
        const auto realization = CashAssetFifoRealizationPolicy{{{.instrument_id = instrument,
                                                                  .stock_terms = stock_terms.value(),
                                                                  .output_scale = output_scale.value(),
                                                                  .rounding = RoundingMode::HalfEven},
                                                                 {.instrument_id = second_instrument,
                                                                  .stock_terms = stock_terms.value(),
                                                                  .output_scale = output_scale.value(),
                                                                  .rounding = RoundingMode::HalfEven}}};
        const auto realized = realization.realize(RunResultView<>{run});
        const auto grouped = realized
                                     ? PositionCycleTradeGroupingPolicy::group(
                                               RunResultView<>{run}, realized.value())
                                     : Result<TradeOutcomeSeries, TradeGroupingError>::failure(
                                               TradeGroupingError::InvalidRealizationSeries);
        return grouped && grouped.value().closed_cycles.size() == 2 &&
               grouped.value().open_cycles.empty() &&
               grouped.value().closed_cycles.at(0).instrument_id == instrument &&
               grouped.value().closed_cycles.at(1).instrument_id == second_instrument &&
               grouped.value().closed_cycles.at(0).realization_status == TradeRealizationStatus::Complete &&
               grouped.value().closed_cycles.at(1).realization_status == TradeRealizationStatus::Complete;
    }

    /** @brief One lifecycle posting may change multiple instruments at the same accounting sequence. */
    bool groups_multi_instrument_lifecycle_transitions_at_one_sequence() {
        constexpr auto option_instrument = InstrumentId{8};
        const auto contract = Quantity::from_scaled_units(1);
        if (!contract) {
            return false;
        }
        auto option_before = Position{option_instrument};
        auto underlying_after = Position{instrument};
        const auto option_opening = fill(31, OrderSide::Buy, 1, option_instrument);
        const auto underlying_delivery = fill(32, OrderSide::Buy, 1, instrument);
        if (!option_opening || !underlying_delivery ||
            !option_before.apply_fill(option_opening.value()) ||
            !underlying_after.apply_fill(underlying_delivery.value())) {
            return false;
        }
        const auto option_after = Position{option_instrument};
        const auto lifecycle_event = InstrumentLifecycleEvent{
                .envelope = {.key = {.source_namespace = "fixture",
                                     .source = "adapter",
                                     .event_id = "exercise-multi-leg",
                                     .revision = 1},
                             .terms_instrument_id = option_instrument,
                             .action = LifecycleRevisionAction::Original,
                             .affected_instruments = {instrument, option_instrument},
                             .known_at = timestamp,
                             .effective_at = timestamp,
                             .supersedes = std::nullopt},
                .payload = OptionExerciseEvent{
                        .contracts = contract.value(),
                        .settlement_at = timestamp,
                        .due_legs = {LifecycleAssetLeg{
                                .instrument_id = instrument,
                                .quantity = {.scaled_units = 1, .decimal_places = 0, .negative = false}}}}};
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = option_instrument,
                               .position = option_before,
                               .quantity_decimal_places = 0}}};
        run.final_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = underlying_after,
                               .quantity_decimal_places = 0}}};
        run.committed_facts.lifecycle_events.push_back(
                {.event = lifecycle_event,
                 .applied_at = timestamp,
                 .plan = {},
                 .accounting_sequence = 1});
        run.committed_facts.position_transitions.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .before = Position{instrument},
                 .after = underlying_after,
                 .effective_at = timestamp,
                 .applied_at = timestamp,
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .quantity_decimal_places = 0});
        run.committed_facts.position_transitions.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = option_instrument,
                 .before = option_before,
                 .after = option_after,
                 .effective_at = timestamp,
                 .applied_at = timestamp,
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .quantity_decimal_places = 0});

        const auto grouped = PositionCycleTradeGroupingPolicy::group(
                RunResultView<>{run}, TradeRealizationSeries{});
        if (!grouped || grouped.value().closed_cycles.size() != 1 ||
            grouped.value().open_cycles.size() != 1) {
            return false;
        }
        return grouped.value().closed_cycles.at(0).instrument_id == option_instrument &&
               grouped.value().open_cycles.at(0).instrument_id == instrument;
    }

    /** @brief Unsupported lifecycle realization stays visible and never invents a closed trade. */
    bool keeps_lifecycle_position_changes_out_of_cash_asset_trade_pnl() {
        auto before = Position{instrument};
        const auto opening = fill(21, OrderSide::Buy, 2);
        if (!opening || !before.apply_fill(opening.value())) {
            return false;
        }
        auto after = before;
        const auto split_adjustment = fill(22, OrderSide::Sell, 1);
        if (!split_adjustment || !after.apply_fill(split_adjustment.value())) {
            return false;
        }
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = before,
                               .quantity_decimal_places = 0}}};
        run.final_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = after,
                               .quantity_decimal_places = 0}}};
        const auto event = InstrumentLifecycleEvent{
                .envelope = {.key = {.source_namespace = "fixture",
                                     .source = "adapter",
                                     .event_id = "split-1",
                                     .revision = 1},
                             .terms_instrument_id = instrument,
                             .action = LifecycleRevisionAction::Original,
                             .affected_instruments = {instrument},
                             .known_at = timestamp,
                             .effective_at = timestamp,
                             .supersedes = std::nullopt},
                .payload = StockSplitEvent{.new_units_numerator = 1,
                                           .old_units_denominator = 2,
                                           .cash_in_lieu_price_per_whole_unit = std::nullopt,
                                           .cash_in_lieu_rounding = RoundingMode::HalfEven}};
        run.committed_facts.lifecycle_events.push_back(
                {.event = event, .applied_at = timestamp, .plan = {}, .accounting_sequence = 1});
        run.committed_facts.position_transitions.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .before = before,
                 .after = after,
                 .effective_at = timestamp,
                 .applied_at = timestamp,
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .quantity_decimal_places = 0});
        const auto terms = StockTerms::from_share_decimal_places(usd, 0);
        const auto output_scale = PriceScale::from_decimal_places(2);
        if (!terms || !output_scale) {
            return false;
        }
        const auto realization = CashAssetFifoRealizationPolicy{{{.instrument_id = instrument,
                                                                  .stock_terms = terms.value(),
                                                                  .output_scale = output_scale.value(),
                                                                  .rounding = RoundingMode::HalfEven}}};
        const auto realized = realization.realize(RunResultView<>{run});
        const auto grouped = realized
                                     ? PositionCycleTradeGroupingPolicy::group(
                                               RunResultView<>{run}, realized.value())
                                     : Result<TradeOutcomeSeries, TradeGroupingError>::failure(
                                               TradeGroupingError::InvalidRealizationSeries);
        return grouped && grouped.value().closed_cycles.empty() &&
               grouped.value().open_cycles.size() == 1 &&
               grouped.value().open_cycles.at(0).realization_status == TradeRealizationStatus::Incomplete &&
               !grouped.value().open_cycles.at(0).diagnostics.empty() &&
               grouped.value().open_cycles.at(0).remaining_position.quantity().scaled_units() == 1;
    }

    /** @brief Complete execution realization coverage cannot omit a known close quantity. */
    bool rejects_missing_close_allocations() {
        auto run = RunResult<>{};
        auto position = Position{instrument};
        const auto buy = fill(1, OrderSide::Buy, 3);
        const auto sell = fill(2, OrderSide::Sell, 1);
        if (!buy || !sell) {
            return false;
        }
        const auto before_buy = position;
        if (!position.apply_fill(buy.value())) {
            return false;
        }
        if (!append_execution(run, buy.value(), 1, before_buy, position)) {
            return false;
        }
        const auto before_sell = position;
        if (!position.apply_fill(sell.value())) {
            return false;
        }
        if (!append_execution(run, sell.value(), 2, before_sell, position)) {
            return false;
        }
        auto realizations = TradeRealizationSeries{};
        realizations.coverage.push_back(complete_coverage());
        const auto grouped = PositionCycleTradeGroupingPolicy::group(RunResultView<>{run}, realizations);
        return !grouped && grouped.error() == TradeGroupingError::InvalidRealizationSeries;
    }

    /** @brief Realization allocations cannot claim a close for an execution that only adds exposure. */
    bool rejects_allocations_on_position_additions() {
        auto position = Position{instrument};
        const auto opening = fill(41, OrderSide::Buy, 2);
        const auto addition = fill(42, OrderSide::Buy, 2);
        if (!opening || !addition || !position.apply_fill(opening.value())) {
            return false;
        }
        const auto before_addition = position;
        if (!position.apply_fill(addition.value())) {
            return false;
        }
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = before_addition,
                               .quantity_decimal_places = 0}}};
        run.final_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = position,
                               .quantity_decimal_places = 0}}};
        if (!append_execution(run, addition.value(), 1, before_addition, position)) {
            return false;
        }
        const auto allocated = Money::from_scaled_units(usd, 100, 2);
        const auto quantity = Quantity::from_scaled_units(1);
        if (!allocated || !quantity) {
            return false;
        }
        auto realizations = TradeRealizationSeries{};
        realizations.coverage.push_back(complete_coverage());
        realizations.allocations.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .source_kind = PositionAccountingSourceKind::Execution,
                 .position_side = PositionSide::Long,
                 .quantity = quantity.value(),
                 .quantity_decimal_places = 0,
                 .gross_realized = allocated.value(),
                 .opening_execution_id = ExecutionId{41},
                 .closing_execution_id = ExecutionId{42}});
        const auto grouped = PositionCycleTradeGroupingPolicy::group(RunResultView<>{run}, realizations);
        return !grouped && grouped.error() == TradeGroupingError::InvalidRealizationSeries;
    }

    /** @brief Lifecycle allocations cannot exceed the quantity removed from the position. */
    bool rejects_lifecycle_allocations_above_closed_quantity() {
        auto before = Position{instrument};
        const auto opening = fill(51, OrderSide::Buy, 2);
        const auto allocation_quantity = Quantity::from_scaled_units(3);
        const auto expired_contracts = Quantity::from_scaled_units(2);
        const auto realized = Money::from_scaled_units(usd, 100, 2);
        if (!opening || !allocation_quantity || !expired_contracts || !realized ||
            !before.apply_fill(opening.value())) {
            return false;
        }
        const auto after = Position{instrument};
        const auto lifecycle_event = InstrumentLifecycleEvent{
                .envelope = {.key = {.source_namespace = "fixture",
                                     .source = "adapter",
                                     .event_id = "expiration-close",
                                     .revision = 1},
                             .terms_instrument_id = instrument,
                             .action = LifecycleRevisionAction::Original,
                             .affected_instruments = {instrument},
                             .known_at = timestamp,
                             .effective_at = timestamp,
                             .supersedes = std::nullopt},
                .payload = OptionExpirationEvent{
                        .outcome = OptionExpirationEvent::Outcome::Worthless,
                        .contracts = expired_contracts.value(),
                        .settlement_at = timestamp,
                        .due_legs = {}}};
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = before,
                               .quantity_decimal_places = 0}}};
        run.final_account = RunAccountSnapshot{.effective_at = timestamp, .cash = {}, .positions = {}};
        run.committed_facts.lifecycle_events.push_back(
                {.event = lifecycle_event,
                 .applied_at = timestamp,
                 .plan = {},
                 .accounting_sequence = 1});
        run.committed_facts.position_transitions.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .before = before,
                 .after = after,
                 .effective_at = timestamp,
                 .applied_at = timestamp,
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .quantity_decimal_places = 0});
        auto realizations = TradeRealizationSeries{};
        realizations.coverage.push_back(complete_coverage());
        realizations.allocations.push_back(
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .position_side = PositionSide::Long,
                 .quantity = allocation_quantity.value(),
                 .quantity_decimal_places = 0,
                 .gross_realized = realized.value(),
                 .opening_execution_id = std::nullopt,
                 .closing_execution_id = std::nullopt});
        const auto grouped = PositionCycleTradeGroupingPolicy::group(RunResultView<>{run}, realizations);
        return !grouped && grouped.error() == TradeGroupingError::InvalidRealizationSeries;
    }

    /** @brief Pre-run exposure remains open and incomplete even with a configured in-run realization model. */
    bool marks_pre_run_exposure_incomplete() {
        auto position = Position{instrument};
        const auto opening = fill(1, OrderSide::Buy, 2);
        if (!opening || !position.apply_fill(opening.value())) {
            return false;
        }
        auto run = RunResult<>{};
        run.initial_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = position,
                               .quantity_decimal_places = 0}}};
        run.final_account = run.initial_account;
        auto realizations = TradeRealizationSeries{};
        realizations.coverage.push_back(complete_coverage());
        const auto grouped = PositionCycleTradeGroupingPolicy::group(RunResultView<>{run}, realizations);
        return grouped && grouped.value().closed_cycles.empty() && grouped.value().open_cycles.size() == 1 &&
               grouped.value().open_cycles.at(0).opened_before_run &&
               grouped.value().open_cycles.at(0).realization_status == TradeRealizationStatus::Incomplete &&
               !grouped.value().open_cycles.at(0).diagnostics.empty();
    }

    /** @brief A fee charged to a rejected, unexecuted submission remains an unallocated run cost. */
    bool retains_rejected_submission_fees_as_unallocated() {
        const auto fee_amount = Money::from_scaled_units(usd, 25, 2);
        if (!fee_amount) {
            return false;
        }
        auto run = RunResult<>{};
        constexpr auto submission = OrderSubmissionId{.sequence = 9,
                                                      .submitter = static_cast<OrderSubmitterId>(1)};
        run.committed_facts.lifecycle_fees.push_back(RunLifecycleFeeRecord{
                .id = OrderLifecycleFeeEventId{.kind = OrderLifecycleFeeKind::Rejected,
                                               .source = submission,
                                               .order_id = std::nullopt},
                .effective_at = timestamp,
                .fees = {FeePosting{.amount = fee_amount.value(),
                                    .posting_time = timestamp,
                                    .attribution = submission,
                                    .category_id = FeeCategoryId{2}}}});
        const auto policy = ExecutionQuantityTradeCostPolicy{
                RoundingMode::HalfEven, TradeCostRemainderDestination::ClosingCycle};
        const auto allocated = policy.allocate(RunResultView<>{run}, TradeOutcomeSeries{});
        return allocated && allocated.value().allocations.empty() &&
               allocated.value().unallocated.size() == 1 &&
               allocated.value().unallocated.at(0).posting.amount == fee_amount.value() &&
               allocated.value().unallocated.at(0).reason ==
                       "order-has-no-executed-trade-cycle-participation";
    }
} // namespace

int main() try {
    if (!groups_multiple_instruments_independently()) {
        return 1;
    }
    if (!groups_multi_instrument_lifecycle_transitions_at_one_sequence()) {
        return 2;
    }
    if (!keeps_lifecycle_position_changes_out_of_cash_asset_trade_pnl()) {
        return 3;
    }
    if (!rejects_missing_close_allocations()) {
        return 4;
    }
    if (!rejects_allocations_on_position_additions()) {
        return 5;
    }
    if (!rejects_lifecycle_allocations_above_closed_quantity()) {
        return 6;
    }
    if (!marks_pre_run_exposure_incomplete()) {
        return 7;
    }
    if (!retains_rejected_submission_fees_as_unallocated()) {
        return 8;
    }
    return 0;
} catch (...) {
    return 99;
}
