#ifndef ORVYQUANT_DOMAIN_CSCV_PBO_HPP
#define ORVYQUANT_DOMAIN_CSCV_PBO_HPP

#include "orvyquant/domain/headers/results/experiment_selection.hpp"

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

    /// Candidate score used to select an in-sample winner in CSCV.
    enum class CscvSelectionMetric : std::uint8_t {
        Unspecified,
        MeanReturn,
        Sharpe,
    };

    /// Out-of-sample rank assigned to exact ties with the selected candidate.
    enum class CscvRankTieRule : std::uint8_t {
        Unspecified,
        Midrank,
        WorstRank,
    };

    /// Explicit CSCV partition, score, tie, and work-bound parameters.
    struct CscvPboConfig {
        std::uint16_t contiguous_blocks{};                                      ///< Even number of contiguous time blocks, at least four.
        CscvSelectionMetric selection_metric{CscvSelectionMetric::Unspecified}; ///< Higher score wins in sample and ranks better out of sample.
        CscvRankTieRule rank_tie_rule{CscvRankTieRule::Unspecified};            ///< Tie treatment for selected OOS candidate ranks.
        std::size_t maximum_partitions{};                                       ///< Hard cap on exact symmetric partitions to bound calculation work.

        /// Checks block count, partition budget, and policy enumerators.
        [[nodiscard]] bool is_valid() const noexcept {
            return contiguous_blocks >= 4 && contiguous_blocks % 2 == 0 && maximum_partitions > 0 &&
                   (selection_metric == CscvSelectionMetric::MeanReturn ||
                    selection_metric == CscvSelectionMetric::Sharpe) &&
                   (rank_tie_rule == CscvRankTieRule::Midrank ||
                    rank_tie_rule == CscvRankTieRule::WorstRank);
        }
    };

    /// CSCV PBO probability plus the per-partition OOS rank-logit audit trail.
    struct CscvPboReport {
        MetricResult<double> probability;            ///< Fraction of selected trials ranked below the OOS median.
        std::vector<double> rank_logits;             ///< Logit of each selected trial's normalized OOS rank.
        std::vector<std::string> selected_trial_ids; ///< In-sample winner for every enumerated partition.
        std::size_t trial_count{};                   ///< Number of complete, comparable candidates in the matrix.
        std::size_t partition_count{};               ///< Number of symmetric partitions included in the estimate.

        /// Checks finite logit values and agreement between vectors and the result value.
        [[nodiscard]] bool is_consistent() const noexcept {
            return !probability.identity.name.empty() && probability.identity.version == "1" &&
                   probability.unit.kind == MetricUnitKind::Ratio && probability.unit.is_valid() &&
                   probability.scope.is_valid() &&
                   (probability.status != MetricStatus::Valid || probability.value.has_value()) &&
                   (!probability.value || (std::isfinite(*probability.value) &&
                                           *probability.value >= 0.0 && *probability.value <= 1.0)) &&
                   rank_logits.size() == partition_count &&
                   selected_trial_ids.size() == partition_count &&
                   std::ranges::all_of(rank_logits, [](const double value) {
                       return std::isfinite(value);
                   }) &&
                   (partition_count == 0 || trial_count > 0);
        }
    };

    /// Invalid trial matrix, unsupported partition budget, or undefined score/rank.
    enum class CscvPboError : std::uint8_t {
        InvalidConfiguration,
        InvalidExperiment,
        InsufficientTrials,
        InsufficientPeriods,
        PartitionLimitExceeded,
        UndefinedSelectionMetric,
        ArithmeticOutOfRange,
    };

    namespace experiment_selection_detail {

        struct PartitionLimits {
            std::size_t block_count{};
            std::size_t maximum{};
        };

        [[nodiscard]] inline std::optional<std::size_t> partition_count(
                const PartitionLimits limits) noexcept {
            const auto block_count = limits.block_count;
            const auto maximum = limits.maximum;
            const auto choose = block_count / 2;
            auto count = 1.0L;
            for (std::size_t index = 1; index <= choose; ++index) {
                count *= static_cast<long double>(block_count - choose + index) /
                         static_cast<long double>(index);
                if (!std::isfinite(count) || count > static_cast<long double>(maximum)) {
                    return std::nullopt;
                }
            }
            return static_cast<std::size_t>(count);
        }

        [[nodiscard]] inline std::optional<double> block_score(
                const PortfolioReturnSeries &series, const std::vector<std::size_t> &in_sample_blocks,
                const std::size_t block_count, const bool in_sample,
                const CscvSelectionMetric metric) noexcept {
            const auto period_count = series.periods.size();
            const auto base_size = period_count / block_count;
            const auto remainder = period_count % block_count;
            auto sum = 0.0L;
            auto count = std::size_t{};
            for (std::size_t block = 0; block < block_count; ++block) {
                const auto selected = std::ranges::binary_search(in_sample_blocks, block);
                if (selected != in_sample) {
                    continue;
                }
                const auto start = (block * base_size) + std::min(block, remainder);
                const auto length = base_size + static_cast<std::size_t>(block < remainder);
                for (std::size_t offset = 0; offset < length; ++offset) {
                    sum += static_cast<long double>(series.periods.at(start + offset).simple_return);
                    ++count;
                }
            }
            if (count == 0) {
                return std::nullopt;
            }
            const auto mean = sum / static_cast<long double>(count);
            if (metric == CscvSelectionMetric::MeanReturn) {
                const auto score = static_cast<double>(mean);
                return std::isfinite(score) ? std::optional{score} : std::nullopt;
            }
            if (count < 2) {
                return std::nullopt;
            }
            auto squared = 0.0L;
            for (std::size_t block = 0; block < block_count; ++block) {
                const auto selected = std::ranges::binary_search(in_sample_blocks, block);
                if (selected != in_sample) {
                    continue;
                }
                const auto start = (block * base_size) + std::min(block, remainder);
                const auto length = base_size + static_cast<std::size_t>(block < remainder);
                for (std::size_t offset = 0; offset < length; ++offset) {
                    const auto value = static_cast<long double>(
                            series.periods.at(start + offset).simple_return);
                    const auto delta = value - mean;
                    squared += delta * delta;
                }
            }
            const auto variance = squared / static_cast<long double>(count - 1);
            if (!std::isfinite(variance) || variance <= 0.0L) {
                return std::nullopt;
            }
            const auto score = static_cast<double>(mean / std::sqrt(variance));
            return std::isfinite(score) ? std::optional{score} : std::nullopt;
        }

        [[nodiscard]] inline bool next_combination(std::vector<std::size_t> &combination,
                                                   const std::size_t block_count) noexcept {
            for (std::size_t reverse = 0; reverse < combination.size(); ++reverse) {
                const auto index = combination.size() - reverse - 1;
                const auto maximum = block_count - combination.size() + index;
                if (combination.at(index) < maximum) {
                    ++combination.at(index);
                    for (std::size_t next = index + 1; next < combination.size(); ++next) {
                        combination.at(next) = combination.at(next - 1) + 1;
                    }
                    return true;
                }
            }
            return false;
        }

    } // namespace experiment_selection_detail

    /// Deterministic CSCV estimate over all balanced contiguous-block partitions.
    class CscvPboPolicy {
    public:
        explicit constexpr CscvPboPolicy(const CscvPboConfig config) noexcept : config_{config} {}

        /**
         * @brief Computes PBO from a rectangular set of complete, comparable trial returns.
         * @param experiment Attempt history, comparison key, and aligned eligible matrix.
         * @return PBO with all selected winners and normalized OOS rank logits.
         * @throws std::bad_alloc If score vectors or partition audit data need storage.
         *
         * The policy exhaustively enumerates every half-block partition within
         * `maximum_partitions`. It uses no random sampling and does not interpret
         * the result as a probability of live-trading failure.
         */
        [[nodiscard]] Result<CscvPboReport, CscvPboError> calculate(
                const ExperimentResult &experiment) const {
            using Outcome = Result<CscvPboReport, CscvPboError>;
            if (!config_.is_valid()) {
                return Outcome::failure(CscvPboError::InvalidConfiguration);
            }
            if (!experiment.is_consistent()) {
                return Outcome::failure(CscvPboError::InvalidExperiment);
            }
            struct EligibleTrial {
                std::string_view trial_id;
                const PortfolioReturnSeries *returns{};
            };
            auto trials = std::vector<EligibleTrial>{};
            for (const auto &attempt : experiment.attempts) {
                if (attempt.status == ExperimentTrialStatus::Eligible) {
                    if (!attempt.returns.has_value()) {
                        return Outcome::failure(CscvPboError::InvalidExperiment);
                    }
                    trials.push_back(
                            {.trial_id = attempt.trial_id,
                             .returns = std::addressof(attempt.returns.value())});
                }
            }
            if (trials.size() < 2) {
                return Outcome::failure(CscvPboError::InsufficientTrials);
            }
            const auto period_count = trials.front().returns->periods.size();
            if (period_count < config_.contiguous_blocks) {
                return Outcome::failure(CscvPboError::InsufficientPeriods);
            }
            const auto partitions = experiment_selection_detail::partition_count(
                    {.block_count = config_.contiguous_blocks,
                     .maximum = config_.maximum_partitions});
            if (!partitions) {
                return Outcome::failure(CscvPboError::PartitionLimitExceeded);
            }
            auto combination = std::vector<std::size_t>(config_.contiguous_blocks / 2);
            for (std::size_t index = 0; index < combination.size(); ++index) {
                combination.at(index) = index;
            }
            auto logits = std::vector<double>{};
            auto winners = std::vector<std::string>{};
            auto in_sample_scores = std::vector<double>{};
            auto out_sample_scores = std::vector<double>{};
            logits.reserve(*partitions);
            winners.reserve(*partitions);
            in_sample_scores.reserve(trials.size());
            out_sample_scores.reserve(trials.size());
            auto below_median = std::size_t{};
            auto has_partition = true;
            while (has_partition) {
                in_sample_scores.clear();
                out_sample_scores.clear();
                for (const auto &trial : trials) {
                    const auto &series = *trial.returns;
                    const auto in_score = experiment_selection_detail::block_score(
                            series, combination, config_.contiguous_blocks, true,
                            config_.selection_metric);
                    const auto out_score = experiment_selection_detail::block_score(
                            series, combination, config_.contiguous_blocks, false,
                            config_.selection_metric);
                    if (!in_score || !out_score) {
                        return Outcome::failure(CscvPboError::UndefinedSelectionMetric);
                    }
                    in_sample_scores.push_back(*in_score);
                    out_sample_scores.push_back(*out_score);
                }
                auto winner = std::size_t{};
                for (std::size_t index = 1; index < trials.size(); ++index) {
                    if (in_sample_scores.at(index) > in_sample_scores.at(winner) ||
                        (in_sample_scores.at(index) == in_sample_scores.at(winner) &&
                         trials.at(index).trial_id < trials.at(winner).trial_id)) {
                        winner = index;
                    }
                }
                const auto selected_score = out_sample_scores.at(winner);
                auto strictly_worse = std::size_t{};
                auto tied = std::size_t{};
                for (const auto score : out_sample_scores) {
                    strictly_worse += static_cast<std::size_t>(score < selected_score);
                    tied += static_cast<std::size_t>(score == selected_score);
                }
                const auto rank = config_.rank_tie_rule == CscvRankTieRule::Midrank
                                          ? static_cast<long double>(strictly_worse) +
                                                    ((static_cast<long double>(tied) + 1.0L) / 2.0L)
                                          : static_cast<long double>(strictly_worse) +
                                                    static_cast<long double>(tied);
                const auto omega = rank / (static_cast<long double>(trials.size()) + 1.0L);
                const auto logit = static_cast<double>(std::log(omega / (1.0L - omega)));
                if (!std::isfinite(logit)) {
                    return Outcome::failure(CscvPboError::ArithmeticOutOfRange);
                }
                below_median += static_cast<std::size_t>(omega < 0.5L);
                logits.push_back(logit);
                winners.emplace_back(trials.at(winner).trial_id);
                has_partition = experiment_selection_detail::next_combination(
                        combination, config_.contiguous_blocks);
            }

            const auto probability = static_cast<double>(below_median) /
                                     static_cast<double>(logits.size());
            auto status = MetricStatus::Valid;
            auto diagnostics = std::vector<MetricDiagnostic>{};
            const auto eligible_count = trials.size();
            if (!experiment.search_history_complete || eligible_count != experiment.attempts.size()) {
                status = MetricStatus::Incomplete;
                diagnostics.push_back({.code = "trial-history-incomplete",
                                       .message = "PBO uses only eligible trials; the search history contains unknown or ineligible attempts."});
            }
            auto parameters = std::vector<MetricParameter>{
                    {.name = "method", .value = "combinatorially-symmetric-cross-validation-v1"},
                    {.name = "contiguous-blocks", .value = std::to_string(config_.contiguous_blocks)},
                    {.name = "selection-metric",
                     .value = config_.selection_metric == CscvSelectionMetric::Sharpe
                                      ? "period-sharpe"
                                      : "mean-period-return"},
                    {.name = "selection-tie-rule", .value = "ascending-stable-trial-id"},
                    {.name = "rank-tie-rule",
                     .value = config_.rank_tie_rule == CscvRankTieRule::Midrank ? "midrank" : "worst-rank"},
                    {.name = "trial-count", .value = std::to_string(eligible_count)},
                    {.name = "partition-count", .value = std::to_string(logits.size())},
                    {.name = "rank-normalization", .value = "ascending-performance-rank-over-trial-count-plus-one"}};
            auto metric = experiment_selection_detail::experiment_metric(
                    "selection.probability_backtest_overfitting", status, probability,
                    std::move(parameters), std::move(diagnostics));
            return Outcome::success({.probability = std::move(metric),
                                     .rank_logits = std::move(logits),
                                     .selected_trial_ids = std::move(winners),
                                     .trial_count = eligible_count,
                                     .partition_count = *partitions});
        }

    private:
        CscvPboConfig config_;
    };

} // namespace orvyquant

#endif
