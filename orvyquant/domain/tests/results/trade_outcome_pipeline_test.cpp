#include "orvyquant/domain/headers/results/cash_asset_fifo_realization.hpp"
#include "orvyquant/domain/headers/results/position_cycle_trade_grouping.hpp"
#include "orvyquant/domain/headers/results/trade_cost_allocation.hpp"
#include "orvyquant/domain/headers/results/trade_analysis.hpp"
#include "orvyquant/domain/headers/results/trade_net_outcome.hpp"
#include "orvyquant/domain/headers/results/trade_statistics.hpp"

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

    /** @brief Same-time fills follow ledger sequence, and a reversal belongs to both adjacent cycles. */
    bool groups_reversal_and_same_time_fills_by_sequence() {
        auto run = RunResult<>{};
        run.metadata.simulation_start = timestamp;
        run.metadata.simulation_end = timestamp;
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{.effective_at = timestamp, .cash = {}, .positions = {}};
        auto position = Position{instrument};
        const auto first = fill(1, OrderSide::Buy, 10, instrument, 10'000);
        const auto second = fill(2, OrderSide::Buy, 5, instrument, 10'400);
        const auto third = fill(3, OrderSide::Sell, 4, instrument, 11'000);
        const auto reversal = fill(4, OrderSide::Sell, 12, instrument, 10'500);
        if (!first || !second || !third || !reversal) {
            return false;
        }

        const auto before_first = position;
        if (!position.apply_fill(first.value())) {
            return false;
        }
        if (!append_execution(run, first.value(), 1, before_first, position)) {
            return false;
        }
        const auto before_second = position;
        if (!position.apply_fill(second.value())) {
            return false;
        }
        if (!append_execution(run, second.value(), 2, before_second, position)) {
            return false;
        }
        const auto before_third = position;
        if (!position.apply_fill(third.value())) {
            return false;
        }
        if (!append_execution(run, third.value(), 3, before_third, position)) {
            return false;
        }
        const auto before_reversal = position;
        if (!position.apply_fill(reversal.value())) {
            return false;
        }
        if (!append_execution(run, reversal.value(), 4, before_reversal, position)) {
            return false;
        }
        const auto fee_amount = Money::from_scaled_units(usd, 100, 2);
        if (!fee_amount) {
            return false;
        }
        run.committed_facts.executions.at(3).fees.push_back(
                FeePosting{.amount = fee_amount.value(),
                           .posting_time = timestamp,
                           .attribution = OrderId{4},
                           .category_id = FeeCategoryId{1}});

        run.final_account = RunAccountSnapshot{
                .effective_at = timestamp,
                .cash = {},
                .positions = {{.instrument_id = instrument,
                               .position = position,
                               .quantity_decimal_places = 0}}};
        const auto stock_terms = StockTerms::from_share_decimal_places(usd, 0);
        const auto output_scale = PriceScale::from_decimal_places(2);
        if (!stock_terms || !output_scale) {
            return false;
        }
        const auto policy = CashAssetFifoRealizationPolicy{{CashAssetFifoRealizationTerms{.instrument_id = instrument,
                                                                                          .stock_terms = stock_terms.value(),
                                                                                          .output_scale = output_scale.value(),
                                                                                          .rounding = RoundingMode::HalfEven}}};
        const auto realization_result = policy.realize(RunResultView<>{run});
        if (!realization_result) {
            std::cerr << "cash realization returned an error\n";
            return false;
        }
        if (realization_result.value().allocations.size() != 3 ||
            realization_result.value().allocations.at(0).gross_realized.scaled_units() != 4'000 ||
            realization_result.value().allocations.at(1).gross_realized.scaled_units() != 3'000 ||
            realization_result.value().allocations.at(2).gross_realized.scaled_units() != 500) {
            std::cerr << "cash realization did not produce the expected FIFO slices\n";
            return false;
        }
        const auto grouped = PositionCycleTradeGroupingPolicy::group(
                RunResultView<>{run}, realization_result.value());
        if (!grouped || grouped.value().closed_cycles.size() != 1 ||
            grouped.value().open_cycles.size() != 1) {
            std::cerr << "grouping did not produce one closed and one open cycle\n";
            return false;
        }
        const auto &closed = grouped.value().closed_cycles.at(0);
        const auto &open = grouped.value().open_cycles.at(0);
        const auto cost_policy = ExecutionQuantityTradeCostPolicy{
                RoundingMode::HalfEven, TradeCostRemainderDestination::ClosingCycle};
        const auto costs = cost_policy.allocate(RunResultView<>{run}, grouped.value());
        if (!costs || costs.value().allocations.size() != 2 ||
            costs.value().allocations.at(0).cycle_id != open.id ||
            costs.value().allocations.at(0).allocated_amount.scaled_units() != 8 ||
            costs.value().allocations.at(1).cycle_id != closed.id ||
            costs.value().allocations.at(1).allocated_amount.scaled_units() != 92) {
            return false;
        }
        const auto net = make_trade_net_outcomes(grouped.value(), costs.value());
        if (!net || net.value().closed_cycles.at(0).currency_components.size() != 1 ||
            net.value().closed_cycles.at(0).currency_components.at(0).gross_realized.scaled_units() != 7'500 ||
            net.value().closed_cycles.at(0).currency_components.at(0).signed_costs.scaled_units() != 92 ||
            net.value().closed_cycles.at(0).currency_components.at(0).net_realized.scaled_units() != 7'408 ||
            net.value().open_cycles.at(0).currency_components.at(0).net_realized.scaled_units() != -8) {
            std::cerr << "net trade outcomes did not preserve gross, costs, and exact net amounts\n";
            return false;
        }
        const auto statistics = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(net.value());
        if (!statistics || statistics.value().by_currency.size() != 1) {
            std::cerr << "trade statistics did not consume the grouped reversal outcome\n";
            return false;
        }
        const auto &currency_statistics = statistics.value().by_currency.at(0);
        if (!currency_statistics.counts.value.has_value() ||
            !currency_statistics.net_profit.value.has_value() ||
            currency_statistics.counts.value.value().closed_cycles != 1 ||
            currency_statistics.net_profit.value.value().scaled_units() != 7'408 ||
            statistics.value().open_cycle_count != 1) {
            std::cerr << "trade statistics did not consume the grouped reversal outcome\n";
            return false;
        }
        const auto grouping_policy = PositionCycleTradeGroupingPolicy{};
        const auto statistics_policy = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven};
        const auto analysis = analyze_trade_outcomes(
                RunResultView<>{run}, policy, grouping_policy, cost_policy, statistics_policy);
        if (!analysis || analysis.value().statistics.by_currency.size() != 1) {
            std::cerr << "compile-time policy pipeline did not return the trade analysis\n";
            return false;
        }
        const auto &analysis_statistics = analysis.value().statistics.by_currency.at(0);
        if (!analysis_statistics.net_profit.value.has_value() ||
            analysis_statistics.net_profit.value.value().scaled_units() != 7'408) {
            std::cerr << "compile-time policy pipeline did not return the trade analysis\n";
            return false;
        }
        return closed.id == 1 && closed.direction == PositionSide::Long && closed.closed_sequence == 4 &&
               closed.entry_executions == std::vector<ExecutionId>{ExecutionId{1}, ExecutionId{2}} &&
               closed.exit_executions == std::vector<ExecutionId>{ExecutionId{3}, ExecutionId{4}} &&
               closed.execution_participations.size() == 4 &&
               closed.execution_participations.at(3).quantity.scaled_units() == 11 &&
               closed.realized_allocations.size() == 3 && open.id == 2 && open.direction == PositionSide::Short &&
               open.opened_sequence == 4 && open.entry_executions == std::vector<ExecutionId>{ExecutionId{4}} &&
               open.execution_participations.size() == 1 &&
               open.execution_participations.at(0).quantity.scaled_units() == 1 &&
               open.remaining_position.side() == PositionSide::Short &&
               open.remaining_position.quantity().scaled_units() == 1;
    }

} // namespace

int main() try {
    return groups_reversal_and_same_time_fills_by_sequence() ? 0 : 1;
} catch (...) {
    return 99;
}
