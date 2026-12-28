#ifndef ORVYQUANT_DOMAIN_HISTORICAL_TAIL_RISK_HPP
#define ORVYQUANT_DOMAIN_HISTORICAL_TAIL_RISK_HPP

#include "orvyquant/domain/headers/results/portfolio_return_series.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Empirical quantile convention used for the selected one-period loss threshold.
    enum class HistoricalQuantileConvention : std::uint8_t {
        Unspecified,
        NearestRank,
        LinearInterpolation,
    };

    /// Treatment of the empirical observation at the expected-shortfall boundary.
    enum class ExpectedShortfallTailRule : std::uint8_t {
        Unspecified,
        IncludeBoundaryTies,
        FractionalBoundaryWeight,
    };

    /// Explicit one-period empirical-tail inputs.
    struct HistoricalTailRiskConfig {
        std::uint16_t confidence_basis_points{}; ///< Confidence in 1/10000 units, strictly between 0 and 10000.
        std::size_t minimum_observations{};      ///< Required sample count before a value is reported.
        std::uint32_t horizon_periods{1};        ///< Built-in policy supports one aligned observation period.
        HistoricalQuantileConvention quantile{HistoricalQuantileConvention::Unspecified};
        ExpectedShortfallTailRule expected_shortfall_tail{ExpectedShortfallTailRule::Unspecified};

        /// Checks confidence, sample, horizon, and policy enumerators.
        [[nodiscard]] bool is_valid() const noexcept {
            return confidence_basis_points > 0 && confidence_basis_points < 10'000 &&
                   minimum_observations > 0 && horizon_periods == 1 &&
                   (quantile == HistoricalQuantileConvention::NearestRank ||
                    quantile == HistoricalQuantileConvention::LinearInterpolation) &&
                   (expected_shortfall_tail == ExpectedShortfallTailRule::IncludeBoundaryTies ||
                    expected_shortfall_tail == ExpectedShortfallTailRule::FractionalBoundaryWeight);
        }
    };

    /// Historical VaR and expected shortfall in one-period return units.
    struct HistoricalTailRiskReport {
        MetricResult<double> value_at_risk;
        MetricResult<double> expected_shortfall;
        std::size_t sample_count{};

        /// Checks finite values and run-scoped ratio metadata.
        [[nodiscard]] bool is_consistent() const noexcept {
            return ratio_metric_is_consistent(value_at_risk) &&
                   ratio_metric_is_consistent(expected_shortfall) &&
                   value_at_risk.status == expected_shortfall.status &&
                   value_at_risk.value.has_value() == expected_shortfall.value.has_value();
        }

    private:
        [[nodiscard]] static bool ratio_metric_is_consistent(
                const MetricResult<double> &metric) noexcept {
            return !metric.identity.name.empty() && !metric.identity.version.empty() &&
                   metric.unit.kind == MetricUnitKind::Ratio && metric.unit.is_valid() &&
                   metric.scope.kind == MetricScopeKind::Run && !metric.scope.currency_id &&
                   !metric.scope.instrument_id &&
                   (metric.status != MetricStatus::Valid || metric.value.has_value()) &&
                   (!metric.value || std::isfinite(*metric.value));
        }
    };

    /// Invalid configuration, return sample, or checked statistical calculation.
    enum class HistoricalTailRiskError : std::uint8_t {
        InvalidConfiguration,
        InvalidReturnSeries,
        ArithmeticOutOfRange,
    };

    namespace historical_tail_detail {

        [[nodiscard]] inline MetricResult<double> metric(
                const std::string &name, const MetricStatus status,
                const std::optional<double> value, const HistoricalTailRiskConfig &config,
                const std::size_t sample_count, std::vector<MetricDiagnostic> diagnostics) {
            const auto *const quantile_name = config.quantile == HistoricalQuantileConvention::NearestRank
                                                      ? "nearest-rank"
                                                      : "linear-interpolation";
            const auto *const tail_name =
                    config.expected_shortfall_tail == ExpectedShortfallTailRule::IncludeBoundaryTies
                            ? "include-boundary-ties"
                            : "fractional-boundary-weight";
            return MetricResult<double>{
                    .identity = {.name = name, .version = "1"},
                    .unit = {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = {}},
                    .scope = {.kind = MetricScopeKind::Run,
                              .instrument_id = std::nullopt,
                              .currency_id = std::nullopt,
                              .label = {}},
                    .status = status,
                    .value = value,
                    .parameters = {{.name = "confidence-basis-points",
                                    .value = std::to_string(config.confidence_basis_points)},
                                   {.name = "minimum-observations",
                                    .value = std::to_string(config.minimum_observations)},
                                   {.name = "horizon-periods", .value = "1"},
                                   {.name = "quantile-convention", .value = quantile_name},
                                   {.name = "expected-shortfall-tail-rule", .value = tail_name},
                                   {.name = "sample-count", .value = std::to_string(sample_count)}},
                    .diagnostics = std::move(diagnostics)};
        }

        [[nodiscard]] inline bool equal_period_lengths(
                const std::vector<PortfolioReturnPeriod> &periods) noexcept {
            if (periods.size() < 2) {
                return true;
            }
            const auto first_start = periods.front().start_at.time_since_epoch().count();
            const auto first_end = periods.front().end_at.time_since_epoch().count();
            if (first_start < 0 &&
                first_end > std::numeric_limits<std::int64_t>::max() + first_start) {
                return false;
            }
            const auto length = first_end - first_start;
            return std::ranges::all_of(periods, [length](const PortfolioReturnPeriod &period) {
                const auto start = period.start_at.time_since_epoch().count();
                const auto end = period.end_at.time_since_epoch().count();
                if (start < 0 && end > std::numeric_limits<std::int64_t>::max() + start) {
                    return false;
                }
                return end - start == length;
            });
        }

        [[nodiscard]] inline long double tail_mass(const std::size_t count,
                                                   const std::uint16_t tail_basis_points) noexcept {
            return (static_cast<long double>(count) *
                    static_cast<long double>(tail_basis_points)) / 10'000.0L;
        }

        [[nodiscard]] inline double selected_quantile(
                const std::vector<double> &sorted_returns, const long double tail_probability,
                const HistoricalQuantileConvention convention) noexcept {
            if (convention == HistoricalQuantileConvention::NearestRank) {
                const auto scaled_rank = tail_probability *
                                         static_cast<long double>(sorted_returns.size());
                const auto rank = std::max(1.0L, std::ceil(scaled_rank));
                const auto index = static_cast<std::size_t>(rank - 1.0L);
                return sorted_returns.at(std::min(index, sorted_returns.size() - 1));
            }
            const auto position = tail_probability *
                                  static_cast<long double>(sorted_returns.size() - 1);
            const auto lower = static_cast<std::size_t>(std::floor(position));
            const auto upper = std::min(lower + 1, sorted_returns.size() - 1);
            const auto weight = position - static_cast<long double>(lower);
            const auto first = static_cast<long double>(sorted_returns.at(lower));
            const auto second = static_cast<long double>(sorted_returns.at(upper));
            return static_cast<double>(first + ((second - first) * weight));
        }

        struct ExpectedShortfallRequest {
            double threshold{};
            long double mass{};
        };

        [[nodiscard]] inline std::optional<double> expected_shortfall(
                const std::vector<double> &sorted_returns,
                const ExpectedShortfallRequest request,
                const ExpectedShortfallTailRule rule) noexcept {
            if (rule == ExpectedShortfallTailRule::IncludeBoundaryTies) {
                auto sum = 0.0L;
                auto count = std::size_t{};
                for (const auto value : sorted_returns) {
                    if (value > request.threshold) {
                        break;
                    }
                    sum += static_cast<long double>(value);
                    ++count;
                }
                return count == 0
                               ? std::nullopt
                               : std::optional{static_cast<double>(
                                         sum / static_cast<long double>(count))};
            }
            if (request.mass <= 0.0L) {
                return std::nullopt;
            }
            const auto whole = static_cast<std::size_t>(std::floor(request.mass));
            const auto fraction = request.mass - static_cast<long double>(whole);
            auto sum = 0.0L;
            for (std::size_t index = 0; index < whole; ++index) {
                sum += static_cast<long double>(sorted_returns.at(index));
            }
            auto included = static_cast<long double>(whole);
            if (fraction > 0.0L && whole < sorted_returns.size()) {
                sum += static_cast<long double>(sorted_returns.at(whole)) * fraction;
                included += fraction;
            }
            return included == 0.0L
                           ? std::nullopt
                           : std::optional{static_cast<double>(sum / included)};
        }

    } // namespace historical_tail_detail

    /// Deterministic empirical one-period VaR and expected-shortfall calculation.
    class HistoricalTailRiskPolicy {
    public:
        /// Stores all required sample and finite-sample conventions.
        explicit constexpr HistoricalTailRiskPolicy(const HistoricalTailRiskConfig &config) noexcept
            : config_{config} {}

        /**
         * @brief Calculates lower-tail historical loss metrics from aligned returns.
         * @param series Time-weighted periods with explicit schedule and completeness.
         * @return VaR and expected shortfall in return units with all conventions recorded.
         * @throws std::bad_alloc If sorted sample or metric diagnostics require storage.
         *
         * The policy accepts only equal-duration periods and never annualizes or
         * scales risk by the square root of time. An incomplete return series may
         * produce partial values marked Incomplete when enough valid samples exist.
         */
        [[nodiscard]] Result<HistoricalTailRiskReport, HistoricalTailRiskError> calculate(
                const PortfolioReturnSeries &series) const {
            using Outcome = Result<HistoricalTailRiskReport, HistoricalTailRiskError>;
            if (!config_.is_valid()) {
                return Outcome::failure(HistoricalTailRiskError::InvalidConfiguration);
            }
            if (!series.is_consistent()) {
                return Outcome::failure(HistoricalTailRiskError::InvalidReturnSeries);
            }
            auto returns = std::vector<double>{};
            returns.reserve(series.periods.size());
            for (const auto &period : series.periods) {
                if (!period.is_consistent()) {
                    return Outcome::failure(HistoricalTailRiskError::InvalidReturnSeries);
                }
                returns.push_back(period.simple_return);
            }
            std::ranges::sort(returns);
            auto diagnostics = series.status == MetricStatus::Incomplete
                                       ? series.diagnostics
                                       : std::vector<MetricDiagnostic>{};
            if (series.status != MetricStatus::Valid && series.status != MetricStatus::Incomplete) {
                diagnostics = series.diagnostics;
                const auto risk = historical_tail_detail::metric(
                        "risk.value_at_risk", series.status, std::nullopt,
                        config_, returns.size(), diagnostics);
                const auto shortfall = historical_tail_detail::metric(
                        "risk.expected_shortfall", series.status, std::nullopt,
                        config_, returns.size(), std::move(diagnostics));
                return Outcome::success({.value_at_risk = risk,
                                         .expected_shortfall = shortfall,
                                         .sample_count = returns.size()});
            }
            if (!historical_tail_detail::equal_period_lengths(series.periods)) {
                diagnostics.push_back({.code = "irregular-period-durations",
                                       .message = "The empirical policy requires equally sized return periods."});
                const auto risk = historical_tail_detail::metric(
                        "risk.value_at_risk", MetricStatus::NotApplicable, std::nullopt,
                        config_, returns.size(), diagnostics);
                const auto shortfall = historical_tail_detail::metric(
                        "risk.expected_shortfall", MetricStatus::NotApplicable, std::nullopt,
                        config_, returns.size(), std::move(diagnostics));
                return Outcome::success({.value_at_risk = risk,
                                         .expected_shortfall = shortfall,
                                         .sample_count = returns.size()});
            }
            if (returns.size() < config_.minimum_observations) {
                diagnostics.push_back({.code = "insufficient-return-sample",
                                       .message = "The configured minimum return sample was not met."});
                const auto status = series.status == MetricStatus::Incomplete
                                            ? MetricStatus::Incomplete
                                            : MetricStatus::InsufficientInput;
                const auto risk = historical_tail_detail::metric(
                        "risk.value_at_risk", status, std::nullopt,
                        config_, returns.size(), diagnostics);
                const auto shortfall = historical_tail_detail::metric(
                        "risk.expected_shortfall", status, std::nullopt,
                        config_, returns.size(), std::move(diagnostics));
                return Outcome::success({.value_at_risk = risk,
                                         .expected_shortfall = shortfall,
                                         .sample_count = returns.size()});
            }
            const auto tail_basis_points = static_cast<std::uint16_t>(
                    10'000U - config_.confidence_basis_points);
            const auto tail_probability = static_cast<long double>(tail_basis_points) / 10'000.0L;
            const auto threshold = historical_tail_detail::selected_quantile(
                    returns, tail_probability, config_.quantile);
            const auto shortfall_return = historical_tail_detail::expected_shortfall(
                    returns,
                    {.threshold = threshold,
                     .mass = historical_tail_detail::tail_mass(returns.size(), tail_basis_points)},
                    config_.expected_shortfall_tail);
            if (!shortfall_return || !std::isfinite(threshold) ||
                !std::isfinite(*shortfall_return)) {
                return Outcome::failure(HistoricalTailRiskError::ArithmeticOutOfRange);
            }
            const auto status = series.status == MetricStatus::Incomplete
                                        ? MetricStatus::Incomplete
                                        : MetricStatus::Valid;
            if (status == MetricStatus::Incomplete) {
                diagnostics.push_back({.code = "return-series-incomplete",
                                       .message = "Tail estimates use the retained aligned subset of return periods."});
            }
            auto risk = historical_tail_detail::metric(
                    "risk.value_at_risk", status, std::optional{-threshold},
                    config_, returns.size(), diagnostics);
            auto shortfall = historical_tail_detail::metric(
                    "risk.expected_shortfall", status, std::optional{-*shortfall_return},
                    config_, returns.size(), diagnostics);
            if ((risk.status == MetricStatus::Valid && !risk.is_valid()) ||
                (shortfall.status == MetricStatus::Valid && !shortfall.is_valid())) {
                return Outcome::failure(HistoricalTailRiskError::ArithmeticOutOfRange);
            }
            return Outcome::success({.value_at_risk = std::move(risk),
                                     .expected_shortfall = std::move(shortfall),
                                     .sample_count = returns.size()});
        }

    private:
        HistoricalTailRiskConfig config_;
    };

} // namespace orvyquant

#endif
