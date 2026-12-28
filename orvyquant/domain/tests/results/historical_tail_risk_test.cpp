#include "orvyquant/domain/headers/results/historical_tail_risk.hpp"
#include "orvyquant/concepts/headers/concepts.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

namespace {

    using namespace orvyquant;

    static_assert(TailRiskPolicy<HistoricalTailRiskPolicy>);

    MarketTimestamp time(const std::int64_t nanoseconds) {
        return MarketTimestamp{std::chrono::nanoseconds{nanoseconds}};
    }

    PortfolioReturnSeries returns(const std::vector<double> &values,
                                  const MetricStatus status = MetricStatus::Valid,
                                  const std::int64_t period_width = 10) {
        const auto usd = static_cast<CurrencyId>(1);
        const auto equity_result = Money::from_scaled_units(usd, 10'000, 2);
        if (!equity_result.has_value()) {
            return {};
        }
        const auto equity = equity_result.value();
        auto result = PortfolioReturnSeries{.policy = {.name = "test-return-policy", .version = "1"},
                                            .source_run_id = "historical-tail-risk-fixture",
                                            .source_observation_count = values.size() + 1,
                                            .observation_schedule = {.name = "test-schedule",
                                                                     .version = "1",
                                                                     .configuration = {}},
                                            .reporting_currency = usd,
                                            .status = status,
                                            .periods = {},
                                            .flow_boundaries = {},
                                            .diagnostics = {}};
        auto index = std::int64_t{};
        for (const auto value : values) {
            const auto start = index * period_width;
            result.periods.push_back({.start_at = time(start),
                                      .end_at = time(start + period_width),
                                      .start_equity = equity,
                                      .end_equity = equity,
                                      .simple_return = value,
                                      .start_source = {.kind = index == 0
                                                                       ? PortfolioReturnPointKind::OpeningEquity
                                                                       : PortfolioReturnPointKind::ScheduledObservation,
                                                       .index = static_cast<std::size_t>(index)},
                                      .end_source = {.kind = PortfolioReturnPointKind::ScheduledObservation,
                                                     .index = static_cast<std::size_t>(index + 1)}});
            ++index;
        }
        return result;
    }

    /** @brief Uses the explicit lower-tail quantile and one-period loss sign convention. */
    bool reports_nearest_rank_var_and_expected_shortfall() {
        const auto policy = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 8'000,
                .minimum_observations = 5,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}};
        const auto result = policy.calculate(returns({-0.10, -0.05, 0.0, 0.03, 0.10}));
        if (!result || !result.value().is_consistent() || result.value().sample_count != 5 ||
            !result.value().value_at_risk.is_valid() ||
            !result.value().expected_shortfall.is_valid() ||
            !result.value().value_at_risk.value.has_value() ||
            !result.value().expected_shortfall.value.has_value()) {
            return false;
        }
        return std::abs(result.value().value_at_risk.value.value() - 0.10) < 1e-12 &&
               std::abs(result.value().expected_shortfall.value.value() - 0.10) < 1e-12;
    }

    /** @brief Distinguishes tied-boundary inclusion from fractional tail weighting. */
    bool applies_the_configured_boundary_rule() {
        const auto observations = returns({-0.20, -0.10, -0.10, 0.0, 0.10});
        const auto tied_policy = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 6'000,
                .minimum_observations = 5,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}};
        const auto fractional_policy = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 6'000,
                .minimum_observations = 5,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::FractionalBoundaryWeight}};
        const auto tied = tied_policy.calculate(observations);
        const auto fractional = fractional_policy.calculate(observations);
        if (!tied || !fractional || !tied.value().expected_shortfall.value.has_value() ||
            !fractional.value().expected_shortfall.value.has_value()) {
            return false;
        }
        return std::abs(tied.value().expected_shortfall.value.value() - (0.40 / 3.0)) < 1e-12 &&
               std::abs(fractional.value().expected_shortfall.value.value() - 0.15) < 1e-12;
    }

    /** @brief Preserves incomplete and insufficient series status without fabricating values. */
    bool preserves_input_completeness_and_sample_status() {
        const auto policy = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 9'500,
                .minimum_observations = 3,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}};
        const auto partial = policy.calculate(
                returns({-0.02, 0.01, 0.03}, MetricStatus::Incomplete));
        const auto incomplete_short_sample = policy.calculate(
                returns({-0.02}, MetricStatus::Incomplete));
        const auto short_sample = policy.calculate(returns({-0.02, 0.01}));
        return partial && partial.value().value_at_risk.status == MetricStatus::Incomplete &&
               partial.value().value_at_risk.value.has_value() && short_sample &&
               short_sample.value().value_at_risk.status == MetricStatus::InsufficientInput &&
               !short_sample.value().value_at_risk.value.has_value() && incomplete_short_sample &&
               incomplete_short_sample.value().value_at_risk.status == MetricStatus::Incomplete &&
               !incomplete_short_sample.value().value_at_risk.value.has_value() &&
               std::ranges::any_of(incomplete_short_sample.value().value_at_risk.diagnostics,
                                   [](const MetricDiagnostic &diagnostic) {
                                       return diagnostic.code == "insufficient-return-sample";
                                   });
    }

    /** @brief Rejects irregular time periods and invalid configuration explicitly. */
    bool rejects_irregular_periods_and_invalid_configuration() {
        const auto policy = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 9'500,
                .minimum_observations = 2,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}};
        auto irregular = returns({-0.02, 0.01});
        irregular.periods.at(1).end_at = time(25);
        const auto risk = policy.calculate(irregular);
        const auto invalid = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 10'000,
                .minimum_observations = 2}};
        const auto bad_config = invalid.calculate(returns({-0.02, 0.01}));
        return risk && risk.value().value_at_risk.status == MetricStatus::NotApplicable &&
               !bad_config && bad_config.error() == HistoricalTailRiskError::InvalidConfiguration;
    }

} // namespace

int main() try {
    if (!reports_nearest_rank_var_and_expected_shortfall()) {
        std::cerr << "nearest-rank VaR or expected shortfall was incorrect\n";
        return 1;
    }
    if (!applies_the_configured_boundary_rule()) {
        std::cerr << "expected-shortfall boundary rule was not applied\n";
        return 2;
    }
    if (!preserves_input_completeness_and_sample_status()) {
        std::cerr << "tail risk did not preserve input completeness\n";
        return 3;
    }
    if (!rejects_irregular_periods_and_invalid_configuration()) {
        std::cerr << "invalid period or tail-risk configuration was accepted\n";
        return 4;
    }
    return 0;
} catch (...) {
    return 99;
}
