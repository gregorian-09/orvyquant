#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_TYPES_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_TYPES_HPP

#include "orvyquant/domain/headers/results/metric_result.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Input and completeness rules declared by one metric.
    struct MetricRequirements {
        std::size_t minimum_observations{};     ///< Minimum scheduled samples required.
        bool accepts_aborted_prefix{};          ///< Whether an aborted run prefix may be evaluated.
        bool accepts_observation_gaps{};        ///< Whether the metric defines its own gap handling.
        bool requires_accounting_capture{};     ///< Whether committed account facts are required.
        bool requires_no_external_cash_flows{}; ///< Whether external transfers make it inapplicable.
        bool requires_complete_capture{true};   ///< Whether capture-side failure invalidates evaluation.
    };

    /// Stable output identity, units, scope, parameters, and preflight rules.
    struct MetricDefinition {
        MetricIdentity identity{};               ///< Stable name and formula version.
        MetricUnit unit{};                       ///< Unit of all values returned by this metric.
        MetricScope scope{};                     ///< Run or narrower result scope.
        std::vector<MetricParameter> parameters; ///< Formula assumptions and supplied inputs.
        MetricRequirements requirements{};       ///< Inputs checked before evaluation.

        /// Returns whether the definition contains usable identity and metadata.
        [[nodiscard]] bool is_valid() const noexcept {
            return !identity.name.empty() && !identity.version.empty() && unit.is_valid() &&
                   scope.is_valid() && std::ranges::all_of(parameters, [](const auto &parameter) {
                       return !parameter.name.empty() && !parameter.value.empty();
                   });
        }
    };

    /// Structural compile-time interface for a typed custom metric.
    template <typename Metric>
    concept RunMetric = requires(const Metric &metric, const RunResultView<> &view) {
        typename Metric::value_type;
        { metric.definition() } -> std::same_as<MetricDefinition>;
        { metric.evaluate(view) } -> std::same_as<MetricResult<typename Metric::value_type>>;
    };

    /// Explicit period-aligned inputs; OrvyQuant supplies no implicit rates or targets.
    struct PeriodicMetricInputs {
        std::vector<double> risk_free_returns;        ///< One caller-supplied value per return period.
        ResultComponentDescriptor risk_free_source{}; ///< Provenance for the risk-free series.
        std::vector<double> target_returns;           ///< One caller-supplied minimum return per period.
        ResultComponentDescriptor target_source{};    ///< Provenance for the target series.
    };

    /// Opening and ending settled cash plus their checked change in one currency.
    struct RunCashChange {
        CurrencyId currency_id{}; ///< Currency of all three amounts.
        Money opening{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        Money ending{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        Money change{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        ///< Ending less opening; includes external transfers.
    };

    /// Reporting-currency equity contribution change grouped by source currency.
    struct RunCurrencyPnl {
        CurrencyId source_currency{}; ///< Currency of the contributing cash and positions.
        Money reporting_change{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        ///< Signed contribution change in the run's reporting currency.
    };

    /// Signed committed activity counts, without imposing trade grouping.
    struct RunActivitySummary {
        std::size_t accepted_orders{};
        std::size_t executions{};
        std::size_t position_changes{};
        std::size_t execution_fee_postings{};
        std::size_t lifecycle_fee_postings{};
        std::size_t lifecycle_events{};
        std::size_t cash_transfers{};
    };

    /// Net signed fee charges and rebates in one source currency.
    struct RunFeeByCurrency {
        CurrencyId currency_id{}; ///< Source currency of the postings.
        Money net_amount{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        ///< Positive is a charge; negative is a rebate.
    };

    /// Maximum peak-to-trough facts and duration for the selected equity path.
    struct DrawdownSummary {
        Money maximum_amount{Money::from_scaled_units(CurrencyId{}, std::int64_t{0}, 0).value()};
        ///< Largest reporting-currency peak-to-trough loss.
        std::optional<double> maximum_percent; ///< Loss divided by positive peak equity.
        MarketTimestamp peak_at;
        MarketTimestamp trough_at;
        std::optional<MarketTimestamp> recovered_at; ///< First later sample at or above its peak.
        std::chrono::nanoseconds duration{};         ///< Peak-to-trough duration for the maximum drawdown.
        std::chrono::nanoseconds longest_duration{}; ///< Longest peak-to-recovery or peak-to-end duration.
        bool has_drawdown{};
    };

    /// Separate run, capture, and accounting completeness facts for reporting.
    struct RunCompletenessSummary {
        SimulationCompletion completion{SimulationCompletion::Completed};
        RunCaptureStatus capture{RunCaptureStatus::Complete};
        RunAccountingCaptureStatus accounting{RunAccountingCaptureStatus::NotProvided};
        std::size_t observations{};
        std::size_t incomplete_observations{};
        std::size_t diagnostics{};
        bool opening_observation_present{};
        bool opening_observation_complete{};
    };

    /// First-report built-in outcomes; every metric carries its own status.
    struct BuiltInRunMetrics {
        MetricResult<Money> starting_equity;
        MetricResult<Money> ending_equity;
        MetricResult<Money> equity_change;
        MetricResult<Money> net_pnl;
        MetricResult<double> cumulative_return;
        MetricResult<DrawdownSummary> drawdown;
        MetricResult<double> periodic_volatility;
        MetricResult<double> periodic_sharpe;
        MetricResult<double> periodic_sortino;
        MetricResult<std::vector<RunCashChange>> cash_by_currency;
        MetricResult<std::vector<RunCurrencyPnl>> pnl_by_source_currency;
        MetricResult<std::vector<RunFeeByCurrency>> fees_by_currency;
        MetricResult<RunActivitySummary> activity;
        MetricResult<RunCompletenessSummary> completeness;
    };

} // namespace orvyquant

#endif
