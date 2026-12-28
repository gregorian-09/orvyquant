#ifndef ORVYQUANT_DOMAIN_TRADE_ANALYSIS_HPP
#define ORVYQUANT_DOMAIN_TRADE_ANALYSIS_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/results/cash_asset_fifo_realization.hpp"
#include "orvyquant/domain/headers/results/position_cycle_trade_grouping.hpp"
#include "orvyquant/domain/headers/results/trade_statistics.hpp"

#include <cstdint>
#include <utility>
#include <variant>

namespace orvyquant {

    /// Returned stage when an end-to-end trade analysis cannot be completed.
    enum class TradeOutcomeAnalysisStage : std::uint8_t {
        Realization,
        Grouping,
        CostAllocation,
        NetOutcome,
        Statistics,
    };

    /// Typed failure details produced by one analysis stage.
    using TradeOutcomeAnalysisFailure = std::variant<
            TradeRealizationError,
            TradeGroupingError,
            TradeCostAllocationError,
            TradeNetOutcomeError,
            TradeStatisticsError>;

    /// Error that preserves both the failing stage and its native domain detail.
    struct TradeOutcomeAnalysisError {
        TradeOutcomeAnalysisStage stage{TradeOutcomeAnalysisStage::Realization};
        TradeOutcomeAnalysisFailure detail{TradeRealizationError::InvalidRunFacts};
    };

    /// Full owned trade-analysis result with every intermediate policy output retained.
    struct TradeOutcomeAnalysis {
        TradeRealizationSeries realizations;
        TradeOutcomeSeries outcomes;
        TradeCostAllocationSeries costs;
        TradeNetOutcomeSeries net_outcomes;
        TradeStatisticsReport statistics;
    };

    /**
     * @brief Runs realization, grouping, cost attribution, and statistics in order.
     * @tparam RealizationPolicy Family-specific realized-P&L allocator.
     * @tparam GroupingPolicy Position-to-trade grouping rule.
     * @tparam CostPolicy Fee and cost allocation rule.
     * @tparam StatisticsPolicy Currency-scoped trade metric rule.
     * @param view Immutable canonical run and committed accounting facts.
     * @param realization_policy Explicit realization implementation.
     * @param grouping_policy Explicit grouping implementation.
     * @param cost_policy Explicit fee attribution implementation.
     * @param statistics_policy Explicit built-in or user-defined trade statistics.
     * @return All source facts and policy results, or a typed stage-specific failure.
     * @throws std::bad_alloc If one policy or the retained analysis result needs storage.
     *
     * This entry point never mutates run facts. Policies are supplied as concrete
     * C++ objects, so custom behavior is selected at compile time.
     */
    template <TradeRealizationPolicy RealizationPolicy,
              TradeGroupingPolicy GroupingPolicy,
              TradeCostAllocationPolicy CostPolicy,
              TradeStatisticsPolicy StatisticsPolicy>
    [[nodiscard]] Result<TradeOutcomeAnalysis, TradeOutcomeAnalysisError> analyze_trade_outcomes(
            const RunResultView<> &view,
            const RealizationPolicy &realization_policy,
            const GroupingPolicy &grouping_policy,
            const CostPolicy &cost_policy,
            const StatisticsPolicy &statistics_policy) {
        using Outcome = Result<TradeOutcomeAnalysis, TradeOutcomeAnalysisError>;
        auto realizations = realization_policy.realize(view);
        if (!realizations) {
            return Outcome::failure({.stage = TradeOutcomeAnalysisStage::Realization,
                                     .detail = realizations.error()});
        }
        auto outcomes = grouping_policy.group(view, realizations.value());
        if (!outcomes) {
            return Outcome::failure({.stage = TradeOutcomeAnalysisStage::Grouping,
                                     .detail = outcomes.error()});
        }
        auto costs = cost_policy.allocate(view, outcomes.value());
        if (!costs) {
            return Outcome::failure({.stage = TradeOutcomeAnalysisStage::CostAllocation,
                                     .detail = costs.error()});
        }
        auto net = make_trade_net_outcomes(outcomes.value(), costs.value());
        if (!net) {
            return Outcome::failure({.stage = TradeOutcomeAnalysisStage::NetOutcome,
                                     .detail = net.error()});
        }
        auto statistics = statistics_policy.calculate(net.value());
        if (!statistics) {
            return Outcome::failure({.stage = TradeOutcomeAnalysisStage::Statistics,
                                     .detail = statistics.error()});
        }
        return Outcome::success(TradeOutcomeAnalysis{
                .realizations = std::move(realizations).value(),
                .outcomes = std::move(outcomes).value(),
                .costs = std::move(costs).value(),
                .net_outcomes = std::move(net).value(),
                .statistics = std::move(statistics).value()});
    }

} // namespace orvyquant

#endif
