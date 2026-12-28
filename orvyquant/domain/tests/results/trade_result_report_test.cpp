#include "orvyquant/domain/headers/results/trade_result_report.hpp"
#include "orvyquant/concepts/headers/concepts.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <span>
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

    /** @brief Experiment JSON retains comparison inputs, attempt state, and return periods. */
    bool serializes_the_complete_experiment_ledger() {
        const auto experiment = experiment_with({{0.01, -0.02, 0.03, 0.00},
                                                 {-0.01, 0.02, 0.00, 0.05}});
        const auto report = experiment_result_json(experiment);
        return report && report.value().find("orvyquant.experiment_report") != std::string::npos &&
               report.value().find("instrument_universe") != std::string::npos &&
               report.value().find("configuration_digest") != std::string::npos &&
               report.value().find("simple_return") != std::string::npos;
    }

    /** @brief All default metric families have direct JSON adapters for result bundles. */
    bool serializes_metric_aggregates() {
        auto output = std::string{};
        RunMetricJsonAdapter<TradeStatisticsReport>::append(output, TradeStatisticsReport{});
        output.push_back('|');
        RunMetricJsonAdapter<HistoricalTailRiskReport>::append(output, HistoricalTailRiskReport{});
        output.push_back('|');
        RunMetricJsonAdapter<DeflatedSharpeReport>::append(output, DeflatedSharpeReport{});
        output.push_back('|');
        RunMetricJsonAdapter<CscvPboReport>::append(output, CscvPboReport{});
        output.push_back('|');
        RunMetricJsonAdapter<RunPerformanceAnalysis>::append(output, RunPerformanceAnalysis{});
        return output.find("by_currency") != std::string::npos &&
               output.find("expected_shortfall") != std::string::npos &&
               output.find("expected_maximum_sharpe") != std::string::npos &&
               output.find("rank_logits") != std::string::npos &&
               output.find("portfolio") != std::string::npos;
    }

} // namespace

int main() try {
    if (!serializes_the_complete_experiment_ledger()) {
        std::cerr << "experiment report omitted comparison or attempt fields\n";
        return 1;
    }
    if (!serializes_metric_aggregates()) {
        std::cerr << "metric aggregate adapters omitted expected fields\n";
        return 2;
    }
    return 0;
} catch (...) {
    return 99;
}
