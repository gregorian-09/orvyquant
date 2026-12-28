#include "orvyquant/domain/headers/results/experiment_selection.hpp"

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

    /** @brief DSR records its sample, moment, trial-count, and formula assumptions. */
    bool calculates_deflated_sharpe_with_explicit_trial_count() {
        const auto samples = std::vector<std::vector<double>>{
                {-0.03, 0.02, 0.01, 0.04, -0.01, 0.02},
                {-0.01, 0.03, 0.00, 0.02, -0.02, 0.05}};
        const auto experiment = experiment_with(samples);
        const auto policy = DeflatedSharpePolicy{DeflatedSharpeConfig{
                .per_period_risk_free_return = 0.0,
                .minimum_observations = 4,
                .effective_independent_trials = 20.0,
                .trial_count_method = "fixture-independent-count"}};
        const auto report = policy.calculate(experiment, "trial-0");
        if (!experiment.is_consistent() || !report || !report.value().is_consistent() ||
            !report.value().probability.is_valid() ||
            !report.value().expected_maximum_sharpe.value.has_value() ||
            !report.value().probability.value.has_value()) {
            return false;
        }
        const auto probability = report.value().probability.value.value();
        return probability >= 0.0 && probability <= 1.0 &&
               report.value().probability.parameters.at(0).value == "bailey-lopez-de-prado-dsr-v1";
    }

    /** @brief Matches the finite-sample DSR formula on a non-normal reference sample. */
    bool matches_non_normal_deflated_sharpe_reference_values() {
        const auto experiment = experiment_with(
                {{0.01, 0.02, -0.04, 0.03, 0.05, 0.0, 0.08, -0.01},
                 {-0.02, 0.01, 0.00, 0.03, -0.01, 0.02, 0.04, 0.01}});
        const auto policy = DeflatedSharpePolicy{DeflatedSharpeConfig{
                .per_period_risk_free_return = 0.0,
                .minimum_observations = 8,
                .effective_independent_trials = 10.0,
                .trial_count_method = "reference-independent-count"}};
        const auto report = policy.calculate(experiment, "trial-0");
        if (!report || !report.value().is_consistent() ||
            !report.value().probability.is_valid() ||
            !report.value().expected_maximum_sharpe.is_valid() ||
            !report.value().expected_maximum_sharpe.value.has_value() ||
            !report.value().probability.value.has_value()) {
            return false;
        }
        return std::abs(report.value().expected_maximum_sharpe.value.value() - 0.592209882706747) <
                       1e-6 &&
               std::abs(report.value().probability.value.value() - 0.376433070378425) < 1e-6;
    }

    /** @brief DSR marks unknown search history incomplete and constant returns not applicable. */
    bool exposes_dsr_history_and_degenerate_sample_state() {
        const auto policy = DeflatedSharpePolicy{DeflatedSharpeConfig{
                .per_period_risk_free_return = 0.0,
                .minimum_observations = 3,
                .effective_independent_trials = 4.0,
                .trial_count_method = "declared"}};
        const auto partial = policy.calculate(
                experiment_with({{0.01, 0.02, 0.00, 0.03}, {-0.01, 0.02, 0.01, 0.02}}, false),
                "trial-0");
        const auto constant = policy.calculate(
                experiment_with({{0.02, 0.02, 0.02, 0.02}, {0.01, 0.01, 0.01, 0.01}}),
                "trial-0");
        return partial && partial.value().probability.status == MetricStatus::Incomplete &&
               constant && constant.value().probability.status == MetricStatus::NotApplicable &&
               !constant.value().probability.value.has_value();
    }

} // namespace

int main() try {
    if (!calculates_deflated_sharpe_with_explicit_trial_count()) {
        std::cerr << "DSR did not produce an auditable finite result\n";
        return 1;
    }
    if (!matches_non_normal_deflated_sharpe_reference_values()) {
        std::cerr << "DSR did not match non-normal reference values\n";
        return 2;
    }
    if (!exposes_dsr_history_and_degenerate_sample_state()) {
        std::cerr << "DSR did not preserve history or degenerate-sample status\n";
        return 3;
    }
    return 0;
} catch (...) {
    return 99;
}
