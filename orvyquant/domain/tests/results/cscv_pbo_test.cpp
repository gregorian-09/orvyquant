#include "orvyquant/domain/headers/results/cscv_pbo.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

    using namespace orvyquant;

    MarketTimestamp time(const std::int64_t nanoseconds) {
        return MarketTimestamp{std::chrono::nanoseconds{nanoseconds}};
    }

    ExperimentComparabilityKey key_for(const std::size_t periods) {
        return {.strategy = {.name = "mean-reversion", .version = "3", .configuration = {}},
                .simulation_start = time(0),
                .simulation_end = time(static_cast<std::int64_t>(periods * 10)),
                .reporting_currency = static_cast<CurrencyId>(1),
                .observation_schedule = {.name = "daily-close", .version = "1", .configuration = {}},
                .inputs = {{.source = {.name = "fixture", .version = "1", .configuration = {}},
                            .content_id = "fixture-content-id",
                            .capabilities = {"bars"}}},
                .instrument_universe = {static_cast<InstrumentId>(1)},
                .policies = {{.name = "next-bar-open", .version = "1", .configuration = {}}}};
    }

    PortfolioReturnSeries return_series(const std::vector<double> &sample,
                                        const ResultComponentDescriptor &schedule,
                                        const std::string &run_id) {
        const auto currency = static_cast<CurrencyId>(1);
        const auto equity_result = Money::from_scaled_units(currency, 10'000, 2);
        if (!equity_result.has_value()) {
            return {};
        }
        const auto equity = equity_result.value();
        auto result = PortfolioReturnSeries{.policy = {.name = "flow-weighted", .version = "1"},
                                            .source_run_id = run_id,
                                            .source_observation_count = sample.size() + 1,
                                            .observation_schedule = schedule,
                                            .reporting_currency = currency,
                                            .status = MetricStatus::Valid,
                                            .periods = {},
                                            .flow_boundaries = {},
                                            .diagnostics = {}};
        auto index = std::int64_t{};
        for (const auto simple_return : sample) {
            result.periods.push_back({.start_at = time(index * 10),
                                      .end_at = time((index + 1) * 10),
                                      .start_equity = equity,
                                      .end_equity = equity,
                                      .simple_return = simple_return,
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

    ExperimentResult experiment_with(const std::vector<std::vector<double>> &samples,
                                     const bool history_complete = true) {
        const auto key = key_for(samples.front().size());
        auto experiment = ExperimentResult{.identity = {.name = "parameter-sweep",
                                                        .version = "1",
                                                        .configuration = {}},
                                           .comparability = key,
                                           .search_history_complete = history_complete,
                                           .attempts = {}};
        auto index = std::size_t{};
        for (const auto &sample : samples) {
            const auto id = "trial-" + std::to_string(index);
            experiment.attempts.push_back({.trial_id = id,
                                           .run_id = "run-" + std::to_string(index),
                                           .configuration_digest = "config-" + std::to_string(index),
                                           .status = ExperimentTrialStatus::Eligible,
                                           .reason = {},
                                           .comparability = key,
                                           .returns = return_series(sample,
                                                                    key.observation_schedule,
                                                                    "run-" + std::to_string(index))});
            ++index;
        }
        return experiment;
    }

    /** @brief CSCV enumerates every balanced split and retains the rank-logit trail. */
    bool calculates_cscv_probability_with_auditable_splits() {
        const auto experiment = experiment_with(
                {{0.10, 0.10, -0.10, -0.10, -0.10, -0.10, -0.10, -0.10},
                 {0.00, 0.00, 0.05, 0.05, 0.05, 0.05, 0.05, 0.05},
                 {0.02, 0.02, 0.02, 0.02, 0.00, 0.00, 0.00, 0.00}});
        const auto policy = CscvPboPolicy{CscvPboConfig{
                .contiguous_blocks = 4,
                .selection_metric = CscvSelectionMetric::MeanReturn,
                .rank_tie_rule = CscvRankTieRule::Midrank,
                .maximum_partitions = 6}};
        const auto report = policy.calculate(experiment);
        if (!report || !report.value().is_consistent() || !report.value().probability.is_valid() ||
            !report.value().probability.value.has_value()) {
            return false;
        }
        const auto probability = report.value().probability.value.value();
        return
               report.value().partition_count == 6 && report.value().rank_logits.size() == 6 &&
               report.value().selected_trial_ids.size() == 6 && report.value().trial_count == 3 &&
               probability >= 0.0 && probability <= 1.0;
    }

    /** @brief PBO keeps its numeric estimate but reports incomplete search history. */
    bool marks_pbo_incomplete_when_search_history_is_unknown() {
        const auto experiment = experiment_with(
                {{0.02, 0.01, 0.03, -0.01, 0.00, 0.02, -0.02, 0.01},
                 {0.01, 0.02, -0.01, 0.03, 0.02, -0.01, 0.01, 0.00}},
                false);
        const auto policy = CscvPboPolicy{CscvPboConfig{
                .contiguous_blocks = 4,
                .selection_metric = CscvSelectionMetric::MeanReturn,
                .rank_tie_rule = CscvRankTieRule::WorstRank,
                .maximum_partitions = 6}};
        const auto report = policy.calculate(experiment);
        return report && report.value().probability.status == MetricStatus::Incomplete &&
               report.value().probability.value.has_value() &&
               std::ranges::any_of(report.value().probability.diagnostics,
                                   [](const MetricDiagnostic &diagnostic) {
                                       return diagnostic.code == "trial-history-incomplete";
                                   });
    }

    /** @brief Equal candidate scores use the declared midrank and stable ID tie rules. */
    bool ranks_oos_ties_by_midrank_and_selects_by_stable_id() {
        const auto experiment = experiment_with(
                {{0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.08},
                 {0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.08}});
        const auto policy = CscvPboPolicy{CscvPboConfig{
                .contiguous_blocks = 4,
                .selection_metric = CscvSelectionMetric::MeanReturn,
                .rank_tie_rule = CscvRankTieRule::Midrank,
                .maximum_partitions = 6}};
        const auto first = policy.calculate(experiment);
        const auto second = policy.calculate(experiment);
        if (!first || !second) {
            return false;
        }
        const auto selection_tie = std::ranges::find(first.value().probability.parameters,
                                                     "selection-tie-rule", &MetricParameter::name);
        if (!first.value().probability.value.has_value()) {
            return false;
        }
        return first.value().probability.is_valid() &&
               first.value().probability.value.value() == 0.0 &&
               selection_tie != first.value().probability.parameters.end() &&
               selection_tie->value == "ascending-stable-trial-id" &&
               std::ranges::all_of(first.value().rank_logits, [](const double value) {
                   return std::abs(value) < 1e-12;
               }) &&
               std::ranges::all_of(first.value().selected_trial_ids, [](const std::string &id) {
                   return id == "trial-0";
               }) &&
               first.value().rank_logits == second.value().rank_logits && first.value().selected_trial_ids == second.value().selected_trial_ids;
    }

    /** @brief Worst-rank ties use the last rank in the tied group, including across the median. */
    bool ranks_oos_ties_at_the_worst_rank() {
        const auto tied_returns = std::vector<double>{0.01, 0.02, 0.03, 0.04,
                                                       0.05, 0.06, 0.07, 0.08};
        const auto experiment = experiment_with({tied_returns, tied_returns, tied_returns});
        const auto policy = CscvPboPolicy{CscvPboConfig{
                .contiguous_blocks = 4,
                .selection_metric = CscvSelectionMetric::MeanReturn,
                .rank_tie_rule = CscvRankTieRule::WorstRank,
                .maximum_partitions = 6}};
        const auto report = policy.calculate(experiment);
        if (!report || !report.value().probability.value.has_value()) {
            return false;
        }
        const auto worst_rank_logit = std::log(3.0);
        return report.value().probability.value.value() == 0.0 &&
               report.value().rank_logits.size() == 6 &&
               std::ranges::all_of(report.value().rank_logits, [worst_rank_logit](const double logit) {
                   return std::abs(logit - worst_rank_logit) < 1e-12;
               });
    }

    /** @brief CSCV refuses invalid matrix identities and work beyond its explicit partition cap. */
    bool rejects_incomparable_trials_and_partition_overflow() {
        auto mismatched = experiment_with({{0.01, 0.02, 0.03, 0.04},
                                           {-0.01, 0.02, 0.00, 0.05}});
        auto &mismatched_returns = mismatched.attempts.at(1).returns;
        if (!mismatched_returns.has_value()) {
            return false;
        }
        mismatched_returns.value().periods.at(1).end_at = time(19);
        const auto policy = CscvPboPolicy{CscvPboConfig{
                .contiguous_blocks = 4,
                .selection_metric = CscvSelectionMetric::MeanReturn,
                .rank_tie_rule = CscvRankTieRule::Midrank,
                .maximum_partitions = 5}};
        const auto invalid_matrix = policy.calculate(mismatched);
        const auto partition_overflow = policy.calculate(experiment_with(
                {{0.01, 0.02, 0.03, 0.04, 0.02, 0.01, -0.01, 0.0},
                 {-0.01, 0.02, 0.00, 0.05, 0.01, 0.02, 0.03, 0.01}}));
        return !invalid_matrix && invalid_matrix.error() == CscvPboError::InvalidExperiment &&
               !partition_overflow && partition_overflow.error() == CscvPboError::PartitionLimitExceeded;
    }

} // namespace

int main() try {
    if (!calculates_cscv_probability_with_auditable_splits()) {
        std::cerr << "CSCV PBO did not enumerate and retain its splits\n";
        return 1;
    }
    if (!marks_pbo_incomplete_when_search_history_is_unknown()) {
        std::cerr << "PBO hid incomplete search history\n";
        return 2;
    }
    if (!ranks_oos_ties_by_midrank_and_selects_by_stable_id()) {
        std::cerr << "CSCV midrank or stable-ID tie handling failed\n";
        return 3;
    }
    if (!ranks_oos_ties_at_the_worst_rank()) {
        std::cerr << "CSCV worst-rank tie handling failed\n";
        return 4;
    }
    if (!rejects_incomparable_trials_and_partition_overflow()) {
        std::cerr << "CSCV accepted invalid or over-budget input\n";
        return 5;
    }
    return 0;
} catch (...) {
    return 99;
}
