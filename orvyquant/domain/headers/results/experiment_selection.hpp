#ifndef ORVYQUANT_DOMAIN_EXPERIMENT_SELECTION_HPP
#define ORVYQUANT_DOMAIN_EXPERIMENT_SELECTION_HPP

#include "orvyquant/domain/headers/results/experiment_result.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Explicit inputs for a one-period, non-annualized DSR estimate.
    struct DeflatedSharpeConfig {
        std::optional<double> per_period_risk_free_return; ///< Explicit risk-free return in each sample period.
        std::size_t minimum_observations{};                ///< Minimum eligible periods required for moments.
        double effective_independent_trials{};             ///< User-estimated independent trial count; values above one apply deflation.
        std::string trial_count_method;                    ///< Provenance for the independent-trial estimate.

        /// Checks finite risk-free input, sample floor, and trial-count metadata.
        [[nodiscard]] bool is_valid() const noexcept {
            return per_period_risk_free_return && std::isfinite(*per_period_risk_free_return) &&
                   minimum_observations > 1 &&
                   std::isfinite(effective_independent_trials) && effective_independent_trials >= 1.0 &&
                   !trial_count_method.empty();
        }
    };

    /// DSR probability and the estimated maximum Sharpe used as its benchmark.
    struct DeflatedSharpeReport {
        MetricResult<double> probability;             ///< Probability that the selected Sharpe exceeds its deflated benchmark.
        MetricResult<double> expected_maximum_sharpe; ///< Selection-adjusted null benchmark in period Sharpe units.

        /// Checks probability bounds and consistent metric statuses and provenance.
        [[nodiscard]] bool is_consistent() const noexcept {
            return probability_metric_is_consistent(probability, true) &&
                   probability_metric_is_consistent(expected_maximum_sharpe, false) &&
                   probability.status == expected_maximum_sharpe.status &&
                   probability.value.has_value() == expected_maximum_sharpe.value.has_value();
        }

    private:
        [[nodiscard]] static bool probability_metric_is_consistent(
                const MetricResult<double> &metric, const bool bounded) noexcept {
            return !metric.identity.name.empty() && !metric.identity.version.empty() &&
                   metric.unit.kind == MetricUnitKind::Ratio && metric.unit.is_valid() &&
                   metric.scope.kind == MetricScopeKind::Custom && metric.scope.is_valid() &&
                   (metric.status != MetricStatus::Valid || metric.value.has_value()) &&
                   (!metric.value || std::isfinite(*metric.value)) &&
                   (!bounded || !metric.value || (*metric.value >= 0.0 && *metric.value <= 1.0));
        }
    };

    /// Invalid experiment inputs, unsupported trial counts, or unrepresentable moments.
    enum class DeflatedSharpeError : std::uint8_t {
        InvalidConfiguration,
        InvalidExperiment,
        TrialNotEligible,
        ArithmeticOutOfRange,
    };

    namespace experiment_selection_detail {

        [[nodiscard]] inline double inverse_normal_cdf(const double probability) noexcept {
            constexpr auto a1 = -3.969683028665376e+01;
            constexpr auto a2 = 2.209460984245205e+02;
            constexpr auto a3 = -2.759285104469687e+02;
            constexpr auto a4 = 1.383577518672690e+02;
            constexpr auto a5 = -3.066479806614716e+01;
            constexpr auto a6 = 2.506628277459239e+00;
            constexpr auto b1 = -5.447609879822406e+01;
            constexpr auto b2 = 1.615858368580409e+02;
            constexpr auto b3 = -1.556989798598866e+02;
            constexpr auto b4 = 6.680131188771972e+01;
            constexpr auto b5 = -1.328068155288572e+01;
            constexpr auto c1 = -7.784894002430293e-03;
            constexpr auto c2 = -3.223964580411365e-01;
            constexpr auto c3 = -2.400758277161838e+00;
            constexpr auto c4 = -2.549732539343734e+00;
            constexpr auto c5 = 4.374664141464968e+00;
            constexpr auto c6 = 2.938163982698783e+00;
            constexpr auto d1 = 7.784695709041462e-03;
            constexpr auto d2 = 3.224671290700398e-01;
            constexpr auto d3 = 2.445134137142996e+00;
            constexpr auto d4 = 3.754408661907416e+00;
            constexpr auto lower = 0.02425;
            constexpr auto upper = 1.0 - lower;
            if (probability < lower) {
                const auto q = std::sqrt(-2.0 * std::log(probability));
                return ((((((((((c1 * q) + c2) * q) + c3) * q) + c4) * q) + c5) * q) + c6) /
                       ((((((((d1 * q) + d2) * q) + d3) * q) + d4) * q) + 1.0);
            }
            if (probability > upper) {
                const auto q = std::sqrt(-2.0 * std::log(1.0 - probability));
                return -((((((((((c1 * q) + c2) * q) + c3) * q) + c4) * q) + c5) * q) + c6) /
                       ((((((((d1 * q) + d2) * q) + d3) * q) + d4) * q) + 1.0);
            }
            const auto q = probability - 0.5;
            const auto r = q * q;
            return ((((((((((a1 * r) + a2) * r) + a3) * r) + a4) * r) + a5) * r) + a6) * q /
                   ((((((((((b1 * r) + b2) * r) + b3) * r) + b4) * r) + b5) * r) + 1.0);
        }

        [[nodiscard]] inline MetricResult<double> experiment_metric(
                const std::string &name, const MetricStatus status,
                const std::optional<double> value, std::vector<MetricParameter> parameters,
                std::vector<MetricDiagnostic> diagnostics) {
            return MetricResult<double>{.identity = {.name = name, .version = "1"},
                                        .unit = {.kind = MetricUnitKind::Ratio,
                                                 .currency = std::nullopt,
                                                 .label = {}},
                                        .scope = {.kind = MetricScopeKind::Custom,
                                                  .instrument_id = std::nullopt,
                                                  .currency_id = std::nullopt,
                                                  .label = "experiment"},
                                        .status = status,
                                        .value = value,
                                        .parameters = std::move(parameters),
                                        .diagnostics = std::move(diagnostics)};
        }

        [[nodiscard]] inline std::optional<std::vector<double>> excess_returns(
                const PortfolioReturnSeries &series, const double risk_free_return) {
            auto values = std::vector<double>{};
            values.reserve(series.periods.size());
            for (const auto &period : series.periods) {
                const auto excess = period.simple_return - risk_free_return;
                if (!std::isfinite(excess)) {
                    return std::nullopt;
                }
                values.push_back(excess);
            }
            return values;
        }

        struct ReturnMoments {
            long double mean{};
            long double standard_deviation{};
            long double skewness{};
            long double pearson_kurtosis{};
            long double sharpe{};
            long double sharpe_variance_factor{};
        };

        [[nodiscard]] inline std::optional<ReturnMoments> moments(
                const std::vector<double> &values) noexcept {
            if (values.size() < 2) {
                return std::nullopt;
            }
            auto sum = 0.0L;
            for (const auto value : values) {
                sum += static_cast<long double>(value);
            }
            const auto count = static_cast<long double>(values.size());
            const auto mean = sum / count;
            auto second = 0.0L;
            auto third = 0.0L;
            auto fourth = 0.0L;
            for (const auto value : values) {
                const auto delta = static_cast<long double>(value) - mean;
                const auto square = delta * delta;
                second += square;
                third += square * delta;
                fourth += square * square;
            }
            const auto population_second = second / count;
            const auto variance = second / static_cast<long double>(values.size() - 1);
            if (!std::isfinite(mean) || !std::isfinite(population_second) ||
                !std::isfinite(variance) || population_second <= 0.0L || variance <= 0.0L) {
                return std::nullopt;
            }
            const auto deviation = std::sqrt(variance);
            const auto skewness = (third / count) / std::pow(population_second, 1.5L);
            const auto kurtosis = (fourth / count) / (population_second * population_second);
            const auto sharpe = mean / deviation;
            const auto factor = 1.0L - (skewness * sharpe) +
                                (((kurtosis - 1.0L) / 4.0L) * sharpe * sharpe);
            if (!std::isfinite(deviation) || !std::isfinite(skewness) ||
                !std::isfinite(kurtosis) || !std::isfinite(sharpe) ||
                !std::isfinite(factor) || factor <= 0.0L) {
                return std::nullopt;
            }
            return ReturnMoments{.mean = mean,
                                 .standard_deviation = deviation,
                                 .skewness = skewness,
                                 .pearson_kurtosis = kurtosis,
                                 .sharpe = sharpe,
                                 .sharpe_variance_factor = factor};
        }

    } // namespace experiment_selection_detail

    /**
     * @brief Calculates the DSR for one eligible trial using an explicit effective trial count.
     * @param experiment Complete attempt history and common comparison contract.
     * @param selected_trial_id Stable identity of the candidate under evaluation.
     * @return DSR probability and expected-maximum-Sharpe benchmark in period units.
     * @throws std::bad_alloc If sample, parameter, or diagnostic storage is needed.
     *
     * Uses the Bailey-López de Prado finite-sample non-normality correction. It
     * does not annualize returns; the caller supplies the risk-free return in the
     * same period units and an effective independent-trial estimate with method.
     */
    class DeflatedSharpePolicy {
    public:
        explicit DeflatedSharpePolicy(DeflatedSharpeConfig config)
            : config_{std::move(config)} {}

        [[nodiscard]] Result<DeflatedSharpeReport, DeflatedSharpeError> calculate(
                const ExperimentResult &experiment, const std::string &selected_trial_id) const {
            using Outcome = Result<DeflatedSharpeReport, DeflatedSharpeError>;
            if (!config_.is_valid()) {
                return Outcome::failure(DeflatedSharpeError::InvalidConfiguration);
            }
            if (!experiment.is_consistent()) {
                return Outcome::failure(DeflatedSharpeError::InvalidExperiment);
            }
            const auto selected = std::ranges::find(experiment.attempts, selected_trial_id,
                                                    &ExperimentTrial::trial_id);
            if (selected == experiment.attempts.end() ||
                selected->status != ExperimentTrialStatus::Eligible) {
                return Outcome::failure(DeflatedSharpeError::TrialNotEligible);
            }
            if (!selected->returns.has_value()) {
                return Outcome::failure(DeflatedSharpeError::TrialNotEligible);
            }
            const auto &series = selected->returns.value();
            const auto risk_free_return = config_.per_period_risk_free_return.value_or(0.0);
            if (series.periods.size() < config_.minimum_observations) {
                auto diagnostics = std::vector<MetricDiagnostic>{{.code = "insufficient-return-sample",
                                                                  .message = "The configured DSR sample minimum was not met."}};
                return Outcome::success(make_nonvalid_report(
                        experiment, MetricStatus::InsufficientInput, std::move(diagnostics),
                        series.periods.size()));
            }
            if (config_.effective_independent_trials <= 1.0) {
                auto diagnostics = std::vector<MetricDiagnostic>{{.code = "single-effective-trial",
                                                                  .message = "DSR selection deflation is not applicable with one effective trial."}};
                return Outcome::success(make_nonvalid_report(
                        experiment, MetricStatus::NotApplicable, std::move(diagnostics),
                        series.periods.size()));
            }
            const auto sample = experiment_selection_detail::excess_returns(
                    series, risk_free_return);
            if (sample && std::ranges::all_of(*sample, [first = sample->at(0)](const double value) {
                    return value == first;
                })) {
                auto diagnostics = std::vector<MetricDiagnostic>{{.code = "constant-return-sample",
                                                                  .message = "Sharpe-based deflation is not applicable to a zero-variance return sample."}};
                return Outcome::success(make_nonvalid_report(
                        experiment, MetricStatus::NotApplicable, std::move(diagnostics),
                        series.periods.size()));
            }
            const auto sample_moments = sample ? experiment_selection_detail::moments(*sample)
                                               : std::nullopt;
            if (!sample_moments) {
                return Outcome::failure(DeflatedSharpeError::ArithmeticOutOfRange);
            }
            const auto bounded_one = std::nextafter(1.0, 0.0);
            const auto trials = config_.effective_independent_trials;
            const auto first_probability = std::min(bounded_one, 1.0 - (1.0 / trials));
            constexpr auto e = std::numbers::e;
            const auto second_probability = std::min(bounded_one, 1.0 - (1.0 / (trials * e)));
            constexpr auto euler_gamma = std::numbers::egamma;
            const auto expected_max_z =
                    ((1.0 - euler_gamma) * experiment_selection_detail::inverse_normal_cdf(first_probability)) +
                    (euler_gamma * experiment_selection_detail::inverse_normal_cdf(second_probability));
            const auto sample_count = static_cast<long double>(series.periods.size());
            const auto standard_error = std::sqrt(
                    sample_moments->sharpe_variance_factor / (sample_count - 1.0L));
            const auto expected_maximum = standard_error * static_cast<long double>(expected_max_z);
            const auto z_score = (sample_moments->sharpe - expected_maximum) / standard_error;
            const auto probability = 0.5L * std::erfc(-z_score / std::numbers::sqrt2_v<long double>);
            const auto probability_double = static_cast<double>(probability);
            const auto expected_double = static_cast<double>(expected_maximum);
            const auto skewness_double = static_cast<double>(sample_moments->skewness);
            const auto kurtosis_double = static_cast<double>(sample_moments->pearson_kurtosis);
            const auto sharpe_double = static_cast<double>(sample_moments->sharpe);
            if (!std::isfinite(probability) || !std::isfinite(expected_maximum) ||
                !std::isfinite(probability_double) || !std::isfinite(expected_double) ||
                !std::isfinite(skewness_double) || !std::isfinite(kurtosis_double) ||
                !std::isfinite(sharpe_double) ||
                probability_double < 0.0 || probability_double > 1.0) {
                return Outcome::failure(DeflatedSharpeError::ArithmeticOutOfRange);
            }
            auto diagnostics = std::vector<MetricDiagnostic>{};
            auto status = MetricStatus::Valid;
            const auto has_ineligible_attempt = std::ranges::any_of(
                    experiment.attempts, [](const ExperimentTrial &attempt) {
                        return attempt.status != ExperimentTrialStatus::Eligible;
                    });
            if (!experiment.search_history_complete || has_ineligible_attempt) {
                status = MetricStatus::Incomplete;
                diagnostics.push_back({.code = "trial-history-incomplete",
                                       .message = "The DSR uses the supplied trial-count estimate, but search history contains unknown or ineligible attempts."});
            }
            auto parameters = std::vector<MetricParameter>{
                    {.name = "formula", .value = "bailey-lopez-de-prado-dsr-v1"},
                    {.name = "risk-free-per-period", .value = std::to_string(risk_free_return)},
                    {.name = "effective-independent-trials", .value = std::to_string(trials)},
                    {.name = "trial-count-method", .value = config_.trial_count_method},
                    {.name = "sample-count", .value = std::to_string(series.periods.size())},
                    {.name = "skewness", .value = std::to_string(skewness_double)},
                    {.name = "pearson-kurtosis", .value = std::to_string(kurtosis_double)},
                    {.name = "observed-period-sharpe", .value = std::to_string(sharpe_double)}};
            auto probability_metric = experiment_selection_detail::experiment_metric(
                    "risk.deflated_sharpe_probability", status, probability_double,
                    parameters, diagnostics);
            auto benchmark_metric = experiment_selection_detail::experiment_metric(
                    "risk.expected_maximum_sharpe", status, expected_double,
                    std::move(parameters), std::move(diagnostics));
            return Outcome::success({.probability = std::move(probability_metric),
                                     .expected_maximum_sharpe = std::move(benchmark_metric)});
        }

    private:
        [[nodiscard]] DeflatedSharpeReport make_nonvalid_report(
                const ExperimentResult &experiment, const MetricStatus status,
                std::vector<MetricDiagnostic> diagnostics, const std::size_t sample_count) const {
            if (!experiment.search_history_complete && status != MetricStatus::Failed) {
                diagnostics.push_back({.code = "trial-history-incomplete",
                                       .message = "The supplied search history is incomplete."});
            }
            auto parameters = std::vector<MetricParameter>{
                    {.name = "formula", .value = "bailey-lopez-de-prado-dsr-v1"},
                    {.name = "effective-independent-trials",
                     .value = std::to_string(config_.effective_independent_trials)},
                    {.name = "trial-count-method", .value = config_.trial_count_method},
                    {.name = "sample-count", .value = std::to_string(sample_count)}};
            auto probability = experiment_selection_detail::experiment_metric(
                    "risk.deflated_sharpe_probability", status, std::nullopt,
                    parameters, diagnostics);
            auto benchmark = experiment_selection_detail::experiment_metric(
                    "risk.expected_maximum_sharpe", status, std::nullopt,
                    std::move(parameters), std::move(diagnostics));
            return {.probability = std::move(probability),
                    .expected_maximum_sharpe = std::move(benchmark)};
        }

        DeflatedSharpeConfig config_;
    };

} // namespace orvyquant

#endif
