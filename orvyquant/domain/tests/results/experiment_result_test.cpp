#include "orvyquant/domain/headers/results/experiment_result.hpp"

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

    /** @brief A completed trial factory verifies its run against the shared comparison contract. */
    bool derives_trial_contract_from_run_metadata() {
        const auto schedule = ResultComponentDescriptor{
                .name = "daily-close", .version = "1", .configuration = ""};
        const auto metadata = RunMetadata{.schema_version = 1,
                                          .run_id = "candidate-run",
                                          .engine_version = "test",
                                          .simulation_start = time(0),
                                          .simulation_end = time(40),
                                          .reporting_currency = static_cast<CurrencyId>(1),
                                          .strategy = {.name = "mean-reversion",
                                                       .version = "3",
                                                       .configuration = "candidate-parameters"},
                                          .observation_schedule = schedule,
                                          .policies = {{.name = "next-bar-open",
                                                        .version = "1",
                                                        .configuration = ""}},
                                          .inputs = {{.source = {.name = "fixture",
                                                                 .version = "1",
                                                                 .configuration = ""},
                                                      .content_id = "fixture-content-id",
                                                      .capabilities = {"bars"}}}};
        const auto universe = std::vector<InstrumentId>{static_cast<InstrumentId>(1)};
        const auto key = make_experiment_comparability_key(
                metadata, std::span<const InstrumentId>{universe});
        const auto trial_returns = return_series({0.01, -0.02, 0.03, 0.0}, schedule,
                                                 metadata.run_id);
        const auto trial = key ? make_eligible_experiment_trial(
                                         "trial-verified", "parameters-sha256", metadata,
                                         std::span<const InstrumentId>{universe}, trial_returns,
                                         key.value())
                               : Result<ExperimentTrial, ExperimentTrialError>::failure(
                                         ExperimentTrialError::InvalidRunMetadata);
        auto alternate_metadata = metadata;
        alternate_metadata.run_id = "candidate-run-with-other-parameters";
        alternate_metadata.strategy.configuration = "different-candidate-parameters";
        const auto alternate_returns = return_series({0.01, -0.02, 0.03, 0.0}, schedule,
                                                     alternate_metadata.run_id);
        const auto alternate_trial = key ? make_eligible_experiment_trial(
                                                   "trial-alternate", "different-parameters-sha256",
                                                   alternate_metadata,
                                                   std::span<const InstrumentId>{universe},
                                                   alternate_returns, key.value())
                                         : Result<ExperimentTrial, ExperimentTrialError>::failure(
                                                   ExperimentTrialError::InvalidRunMetadata);
        const auto stale_returns = return_series({0.01, -0.02, 0.03, 0.0}, schedule,
                                                 metadata.run_id);
        const auto stale_source = key ? make_eligible_experiment_trial(
                                                "trial-stale-source", "parameters-sha256",
                                                alternate_metadata,
                                                std::span<const InstrumentId>{universe},
                                                stale_returns, key.value())
                                      : Result<ExperimentTrial, ExperimentTrialError>::failure(
                                                ExperimentTrialError::InvalidRunMetadata);
        return key && key.value().strategy.configuration.empty() && trial &&
               trial.value().is_consistent() && trial.value().run_id == metadata.run_id &&
               alternate_trial && alternate_trial.value().is_consistent() &&
               alternate_trial.value().run_id == alternate_metadata.run_id && !stale_source &&
               stale_source.error() == ExperimentTrialError::InvalidReturnSeries;
    }

} // namespace

int main() try {
    return derives_trial_contract_from_run_metadata() ? 0 : 1;
} catch (...) {
    return 99;
}
