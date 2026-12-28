#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_RISK_ANALYSIS_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_RISK_ANALYSIS_HPP

#include "orvyquant/concepts/headers/concepts.hpp"

#include <cstdint>
#include <span>
#include <utility>
#include <variant>

namespace orvyquant {

    /// Full return-series and historical-tail result from one canonical run.
    struct PortfolioRiskAnalysis {
        PortfolioReturnSeries returns;      ///< Flow-adjusted periodic portfolio returns.
        HistoricalTailRiskReport tail_risk; ///< Empirical one-period VaR and expected shortfall.
    };

    /// Identifies which portfolio-risk analysis stage returned an error.
    enum class PortfolioRiskAnalysisStage : std::uint8_t {
        ReturnSeries,
        TailRisk,
    };

    /// Native error details from the failing portfolio-risk stage.
    using PortfolioRiskAnalysisFailure =
            std::variant<PortfolioReturnError, HistoricalTailRiskError>;

    /// Stage-specific failure for end-to-end return and tail-risk evaluation.
    struct PortfolioRiskAnalysisError {
        PortfolioRiskAnalysisStage stage{PortfolioRiskAnalysisStage::ReturnSeries};
        PortfolioRiskAnalysisFailure detail{PortfolioReturnError::InvalidRunMetadata};
    };

    /**
     * @brief Builds flow-adjusted returns and applies a compile-time tail-risk policy.
     * @tparam ReturnPolicy User-selected or built-in return-series implementation.
     * @tparam TailPolicy User-selected or built-in tail estimator.
     * @param view Immutable canonical run result and accounting facts.
     * @param flow_boundaries Explicit before/after valuations for external cash-flow times.
     * @param return_policy Return input policy selected by the caller.
     * @param tail_policy Tail estimator selected by the caller.
     * @return Both policy outputs or the native error with its failing stage.
     * @throws std::bad_alloc If either policy needs storage for its calculation.
     *
     * The function does not infer missing flow valuations, convert currencies,
     * annualize periods, or apply square-root-of-time scaling.
     */
    template <PortfolioReturnPolicy ReturnPolicy, TailRiskPolicy TailPolicy>
    [[nodiscard]] Result<PortfolioRiskAnalysis, PortfolioRiskAnalysisError>
    analyze_portfolio_risk(const RunResultView<> &view,
                           const std::span<const PortfolioFlowBoundary> flow_boundaries,
                           const ReturnPolicy &return_policy,
                           const TailPolicy &tail_policy) {
        using Outcome = Result<PortfolioRiskAnalysis, PortfolioRiskAnalysisError>;
        auto returns = return_policy.calculate(view, flow_boundaries);
        if (!returns) {
            return Outcome::failure({.stage = PortfolioRiskAnalysisStage::ReturnSeries,
                                     .detail = returns.error()});
        }
        auto tail_risk = tail_policy.calculate(returns.value());
        if (!tail_risk) {
            return Outcome::failure({.stage = PortfolioRiskAnalysisStage::TailRisk,
                                     .detail = tail_risk.error()});
        }
        return Outcome::success({.returns = std::move(returns).value(),
                                 .tail_risk = std::move(tail_risk).value()});
    }

} // namespace orvyquant

#endif
