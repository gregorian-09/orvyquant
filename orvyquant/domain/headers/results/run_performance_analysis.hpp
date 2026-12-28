#ifndef ORVYQUANT_DOMAIN_RUN_PERFORMANCE_ANALYSIS_HPP
#define ORVYQUANT_DOMAIN_RUN_PERFORMANCE_ANALYSIS_HPP

#include "orvyquant/domain/headers/results/portfolio_risk_analysis.hpp"
#include "orvyquant/domain/headers/results/trade_analysis.hpp"

#include <cstdint>
#include <span>
#include <utility>
#include <variant>

namespace orvyquant {

    /// Per-run trade outcomes, trade metrics, and flow-adjusted portfolio risk.
    struct RunPerformanceAnalysis {
        TradeOutcomeAnalysis trade;      ///< Realization, grouping, costs, net outcomes, and trade metrics.
        PortfolioRiskAnalysis portfolio; ///< Period returns, VaR, and expected shortfall.
    };

    /// Identifies which family of default run metrics failed.
    enum class RunPerformanceAnalysisStage : std::uint8_t {
        TradeOutcomes,
        PortfolioRisk,
    };

    /// Native error details from the failing default-metric family.
    using RunPerformanceAnalysisFailure =
            std::variant<TradeOutcomeAnalysisError, PortfolioRiskAnalysisError>;

    /// Stage-specific failure when composing all per-run default metrics.
    struct RunPerformanceAnalysisError {
        RunPerformanceAnalysisStage stage{RunPerformanceAnalysisStage::TradeOutcomes};
        RunPerformanceAnalysisFailure detail{TradeOutcomeAnalysisError{}};
    };

    /**
     * @brief Runs trade and portfolio-risk policy pipelines over one immutable run.
     * @tparam RealizationPolicy Instrument-family realization implementation.
     * @tparam GroupingPolicy Position transition to trade-cycle implementation.
     * @tparam CostPolicy Explicit fee/cost attribution implementation.
     * @tparam TradeMetricsPolicy Trade statistic implementation.
     * @tparam ReturnPolicy Flow-adjusted portfolio return implementation.
     * @tparam TailPolicy Historical or custom tail-risk implementation.
     * @param view Canonical run result and committed accounting facts.
     * @param flow_boundaries Explicit valuations around each external cash-flow time.
     * @param realization_policy Trade realization model.
     * @param grouping_policy Trade-cycle grouping policy.
     * @param cost_policy Fee and lifecycle-cost allocation policy.
     * @param trade_metrics_policy Trade statistics policy.
     * @param return_policy Portfolio return construction policy.
     * @param tail_policy VaR/expected-shortfall or custom risk policy.
     * @return Both analysis families or their stage-specific native failure.
     * @throws std::bad_alloc If either policy pipeline needs storage.
     *
     * Experiment-level DSR and PBO remain separate and require a comparable
     * `ExperimentResult`; they are never manufactured from this single run.
     */
    template <TradeRealizationPolicy RealizationPolicy,
              TradeGroupingPolicy GroupingPolicy,
              TradeCostAllocationPolicy CostPolicy,
              TradeStatisticsPolicy TradeMetricsPolicy,
              PortfolioReturnPolicy ReturnPolicy,
              TailRiskPolicy TailPolicy>
    [[nodiscard]] Result<RunPerformanceAnalysis, RunPerformanceAnalysisError>
    analyze_run_performance(const RunResultView<> &view,
                            const std::span<const PortfolioFlowBoundary> flow_boundaries,
                            const RealizationPolicy &realization_policy,
                            const GroupingPolicy &grouping_policy,
                            const CostPolicy &cost_policy,
                            const TradeMetricsPolicy &trade_metrics_policy,
                            const ReturnPolicy &return_policy,
                            const TailPolicy &tail_policy) {
        using Outcome = Result<RunPerformanceAnalysis, RunPerformanceAnalysisError>;
        auto trade = analyze_trade_outcomes(view, realization_policy, grouping_policy,
                                            cost_policy, trade_metrics_policy);
        if (!trade) {
            return Outcome::failure({.stage = RunPerformanceAnalysisStage::TradeOutcomes,
                                     .detail = trade.error()});
        }
        auto portfolio = analyze_portfolio_risk(view, flow_boundaries,
                                                return_policy, tail_policy);
        if (!portfolio) {
            return Outcome::failure({.stage = RunPerformanceAnalysisStage::PortfolioRisk,
                                     .detail = portfolio.error()});
        }
        return Outcome::success({.trade = std::move(trade).value(),
                                 .portfolio = std::move(portfolio).value()});
    }

} // namespace orvyquant

#endif
