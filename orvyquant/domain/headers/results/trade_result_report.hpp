#ifndef ORVYQUANT_DOMAIN_TRADE_RESULT_REPORT_HPP
#define ORVYQUANT_DOMAIN_TRADE_RESULT_REPORT_HPP

#include "orvyquant/domain/headers/results/cscv_pbo.hpp"
#include "orvyquant/domain/headers/results/historical_tail_risk.hpp"
#include "orvyquant/domain/headers/results/run_result_report.hpp"
#include "orvyquant/domain/headers/results/run_performance_analysis.hpp"
#include "orvyquant/domain/headers/results/trade_statistics.hpp"

#include <string>
#include <string_view>
#include <cstdint>
#include <utility>

namespace orvyquant {

    namespace trade_report_detail {

        inline void append_metric_diagnostic(std::string &output,
                                             const MetricDiagnostic &diagnostic) {
            result_report_detail::append_metric_diagnostic(output, diagnostic);
        }

        inline void append_counts(std::string &output, const TradeMetricCounts &counts) {
            output.append("{\"closed_cycles\":");
            result_report_detail::append_integer(output, counts.closed_cycles);
            output.append(",\"complete_cycles\":");
            result_report_detail::append_integer(output, counts.complete_cycles);
            output.append(",\"incomplete_cycles\":");
            result_report_detail::append_integer(output, counts.incomplete_cycles);
            output.append(",\"winners\":");
            result_report_detail::append_integer(output, counts.winners);
            output.append(",\"losers\":");
            result_report_detail::append_integer(output, counts.losers);
            output.append(",\"break_even\":");
            result_report_detail::append_integer(output, counts.break_even);
            output.append(",\"unallocated_costs\":");
            result_report_detail::append_integer(output, counts.unallocated_costs);
            output.push_back('}');
        }

        inline void append_streaks(std::string &output, const TradeStreakSummary &streaks) {
            output.append("{\"current_wins\":");
            result_report_detail::append_integer(output, streaks.current_wins);
            output.append(",\"maximum_wins\":");
            result_report_detail::append_integer(output, streaks.maximum_wins);
            output.append(",\"current_losses\":");
            result_report_detail::append_integer(output, streaks.current_losses);
            output.append(",\"maximum_losses\":");
            result_report_detail::append_integer(output, streaks.maximum_losses);
            output.push_back('}');
        }

        inline void append_holding_time(std::string &output,
                                        const TradeHoldingDurationSummary &holding) {
            output.append("{\"measured_cycles\":");
            result_report_detail::append_integer(output, holding.measured_cycles);
            output.append(",\"total_ns\":");
            result_report_detail::append_integer(output, holding.total.count());
            output.append(",\"average_ns\":");
            result_report_detail::append_integer(output, holding.average.count());
            output.push_back('}');
        }

        inline void append_trial_status(std::string &output, const ExperimentTrialStatus status) {
            switch (status) {
            case ExperimentTrialStatus::Eligible:
                result_report_detail::append_string(output, "eligible");
                return;
            case ExperimentTrialStatus::Failed:
                result_report_detail::append_string(output, "failed");
                return;
            case ExperimentTrialStatus::Incomplete:
                result_report_detail::append_string(output, "incomplete");
                return;
            case ExperimentTrialStatus::Excluded:
                result_report_detail::append_string(output, "excluded");
                return;
            }
            output.append("null");
        }

        inline void append_input(std::string &output, const RunInputDescriptor &input) {
            output.append("{\"source\":");
            result_report_detail::append_descriptor(output, input.source);
            output.append(",\"content_id\":");
            result_report_detail::append_string(output, input.content_id);
            output.append(",\"capabilities\":");
            result_report_detail::append_sequence(
                    output, input.capabilities,
                    [](std::string &target, const std::string &capability) {
                        result_report_detail::append_string(target, capability);
                    });
            output.push_back('}');
        }

        inline void append_experiment_key(std::string &output,
                                          const ExperimentComparabilityKey &key) {
            output.append("{\"strategy\":");
            result_report_detail::append_descriptor(output, key.strategy);
            output.append(",\"simulation_start_ns\":");
            result_report_detail::append_timestamp(output, key.simulation_start);
            output.append(",\"simulation_end_ns\":");
            result_report_detail::append_timestamp(output, key.simulation_end);
            output.append(",\"reporting_currency_id\":");
            result_report_detail::append_identifier(output, key.reporting_currency);
            output.append(",\"observation_schedule\":");
            result_report_detail::append_descriptor(output, key.observation_schedule);
            output.append(",\"inputs\":");
            result_report_detail::append_sequence(output, key.inputs, append_input);
            output.append(",\"instrument_universe\":");
            result_report_detail::append_sequence(output, key.instrument_universe,
                                                  result_report_detail::append_identifier<InstrumentId>);
            output.append(",\"policies\":");
            result_report_detail::append_sequence(output, key.policies,
                                                  result_report_detail::append_descriptor);
            output.push_back('}');
        }

        inline void append_return_point_source(std::string &output,
                                               const PortfolioReturnPointSource &source) {
            output.append("{\"kind\":");
            switch (source.kind) {
            case PortfolioReturnPointKind::OpeningEquity:
                result_report_detail::append_string(output, "opening_equity");
                break;
            case PortfolioReturnPointKind::ScheduledObservation:
                result_report_detail::append_string(output, "scheduled_observation");
                break;
            case PortfolioReturnPointKind::PreFlowBoundary:
                result_report_detail::append_string(output, "pre_flow_boundary");
                break;
            case PortfolioReturnPointKind::PostFlowBoundary:
                result_report_detail::append_string(output, "post_flow_boundary");
                break;
            default:
                output.append("null");
                break;
            }
            output.append(",\"index\":");
            result_report_detail::append_integer(output, source.index);
            output.push_back('}');
        }

        inline void append_return_series(std::string &output, const PortfolioReturnSeries &series) {
            output.append("{\"policy\":");
            result_report_detail::append_descriptor(
                    output, {.name = series.policy.name,
                             .version = series.policy.version,
                             .configuration = {}});
            output.append(",\"status\":");
            result_report_detail::append_string(output, result_report_detail::name(series.status));
            output.append(",\"reporting_currency_id\":");
            result_report_detail::append_identifier(output, series.reporting_currency);
            output.append(",\"source_run_id\":");
            result_report_detail::append_string(output, series.source_run_id);
            output.append(",\"source_observation_count\":");
            result_report_detail::append_integer(output, series.source_observation_count);
            output.append(",\"observation_schedule\":");
            result_report_detail::append_descriptor(output, series.observation_schedule);
            output.append(",\"flow_boundaries\":");
            result_report_detail::append_sequence(
                    output, series.flow_boundaries,
                    [](std::string &target, const PortfolioFlowBoundary &boundary) {
                        target.append("{\"effective_at_ns\":");
                        result_report_detail::append_timestamp(target, boundary.effective_at);
                        target.append(",\"before_flow\":");
                        result_report_detail::append_equity(target, boundary.before_flow);
                        target.append(",\"after_flow\":");
                        result_report_detail::append_equity(target, boundary.after_flow);
                        target.push_back('}');
                    });
            output.append(",\"periods\":");
            result_report_detail::append_sequence(
                    output, series.periods,
                    [](std::string &target, const PortfolioReturnPeriod &period) {
                        target.append("{\"start_ns\":");
                        result_report_detail::append_timestamp(target, period.start_at);
                        target.append(",\"end_ns\":");
                        result_report_detail::append_timestamp(target, period.end_at);
                        target.append(",\"start_equity\":");
                        result_report_detail::append_money(target, period.start_equity);
                        target.append(",\"end_equity\":");
                        result_report_detail::append_money(target, period.end_equity);
                        target.append(",\"simple_return\":");
                        result_report_detail::append_number(target, period.simple_return);
                        target.append(",\"start_source\":");
                        append_return_point_source(target, period.start_source);
                        target.append(",\"end_source\":");
                        append_return_point_source(target, period.end_source);
                        target.push_back('}');
                    });
            output.push_back('}');
        }

        inline void append_trial(std::string &output, const ExperimentTrial &trial) {
            output.append("{\"trial_id\":");
            result_report_detail::append_string(output, trial.trial_id);
            output.append(",\"run_id\":");
            result_report_detail::append_string(output, trial.run_id);
            output.append(",\"configuration_digest\":");
            result_report_detail::append_string(output, trial.configuration_digest);
            output.append(",\"status\":");
            append_trial_status(output, trial.status);
            output.append(",\"reason\":");
            result_report_detail::append_string(output, trial.reason);
            output.append(",\"returns\":");
            result_report_detail::append_optional(output, trial.returns, append_return_series);
            output.push_back('}');
        }

    } // namespace trade_report_detail

    template <>
    struct RunMetricJsonAdapter<TradeMetricCounts> {
        static void append(std::string &output, const TradeMetricCounts &counts) {
            trade_report_detail::append_counts(output, counts);
        }
    };

    template <>
    struct RunMetricJsonAdapter<TradeStreakSummary> {
        static void append(std::string &output, const TradeStreakSummary &streaks) {
            trade_report_detail::append_streaks(output, streaks);
        }
    };

    template <>
    struct RunMetricJsonAdapter<TradeHoldingDurationSummary> {
        static void append(std::string &output, const TradeHoldingDurationSummary &holding) {
            trade_report_detail::append_holding_time(output, holding);
        }
    };

    template <>
    struct RunMetricJsonAdapter<TradeStatisticsByCurrency> {
        static void append(std::string &output, const TradeStatisticsByCurrency &value) {
            output.append("{\"currency_id\":");
            result_report_detail::append_identifier(output, value.currency_id);
            output.append(",\"counts\":");
            result_report_detail::append_metric(output, value.counts);
            output.append(",\"win_rate\":");
            result_report_detail::append_metric(output, value.win_rate);
            output.append(",\"net_profit\":");
            result_report_detail::append_metric(output, value.net_profit);
            output.append(",\"gross_profit\":");
            result_report_detail::append_metric(output, value.gross_profit);
            output.append(",\"gross_loss\":");
            result_report_detail::append_metric(output, value.gross_loss);
            output.append(",\"profit_factor\":");
            result_report_detail::append_metric(output, value.profit_factor);
            output.append(",\"expectancy\":");
            result_report_detail::append_metric(output, value.expectancy);
            output.append(",\"average_win\":");
            result_report_detail::append_metric(output, value.average_win);
            output.append(",\"average_loss\":");
            result_report_detail::append_metric(output, value.average_loss);
            output.append(",\"streaks\":");
            result_report_detail::append_metric(output, value.streaks);
            output.append(",\"holding_duration\":");
            result_report_detail::append_metric(output, value.holding_duration);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<TradeStatisticsReport> {
        static void append(std::string &output, const TradeStatisticsReport &value) {
            output.append("{\"by_currency\":");
            result_report_detail::append_sequence(output, value.by_currency,
                                                  RunMetricJsonAdapter<TradeStatisticsByCurrency>::append);
            output.append(",\"open_cycle_count\":");
            result_report_detail::append_integer(output, value.open_cycle_count);
            output.append(",\"diagnostics\":");
            result_report_detail::append_sequence(output, value.diagnostics,
                                                  trade_report_detail::append_metric_diagnostic);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<HistoricalTailRiskReport> {
        static void append(std::string &output, const HistoricalTailRiskReport &value) {
            output.append("{\"sample_count\":");
            result_report_detail::append_integer(output, value.sample_count);
            output.append(",\"value_at_risk\":");
            result_report_detail::append_metric(output, value.value_at_risk);
            output.append(",\"expected_shortfall\":");
            result_report_detail::append_metric(output, value.expected_shortfall);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<PortfolioReturnSeries> {
        static void append(std::string &output, const PortfolioReturnSeries &value) {
            trade_report_detail::append_return_series(output, value);
        }
    };

    template <>
    struct RunMetricJsonAdapter<PortfolioRiskAnalysis> {
        static void append(std::string &output, const PortfolioRiskAnalysis &value) {
            output.append("{\"returns\":");
            trade_report_detail::append_return_series(output, value.returns);
            output.append(",\"tail_risk\":");
            RunMetricJsonAdapter<HistoricalTailRiskReport>::append(output, value.tail_risk);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<TradeOutcomeAnalysis> {
        static void append(std::string &output, const TradeOutcomeAnalysis &value) {
            output.append("{\"closed_cycles\":");
            result_report_detail::append_integer(output, value.outcomes.closed_cycles.size());
            output.append(",\"open_cycles\":");
            result_report_detail::append_integer(output, value.outcomes.open_cycles.size());
            output.append(",\"unallocated_costs\":");
            result_report_detail::append_integer(output, value.net_outcomes.unallocated_costs.size());
            output.append(",\"statistics\":");
            RunMetricJsonAdapter<TradeStatisticsReport>::append(output, value.statistics);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunPerformanceAnalysis> {
        static void append(std::string &output, const RunPerformanceAnalysis &value) {
            output.append("{\"trade\":");
            RunMetricJsonAdapter<TradeOutcomeAnalysis>::append(output, value.trade);
            output.append(",\"portfolio\":");
            RunMetricJsonAdapter<PortfolioRiskAnalysis>::append(output, value.portfolio);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<DeflatedSharpeReport> {
        static void append(std::string &output, const DeflatedSharpeReport &value) {
            output.append("{\"probability\":");
            result_report_detail::append_metric(output, value.probability);
            output.append(",\"expected_maximum_sharpe\":");
            result_report_detail::append_metric(output, value.expected_maximum_sharpe);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<CscvPboReport> {
        static void append(std::string &output, const CscvPboReport &value) {
            output.append("{\"probability\":");
            result_report_detail::append_metric(output, value.probability);
            output.append(",\"trial_count\":");
            result_report_detail::append_integer(output, value.trial_count);
            output.append(",\"partition_count\":");
            result_report_detail::append_integer(output, value.partition_count);
            output.append(",\"rank_logits\":");
            result_report_detail::append_sequence(output, value.rank_logits,
                                                  result_report_detail::append_number);
            output.append(",\"selected_trial_ids\":");
            result_report_detail::append_sequence(output, value.selected_trial_ids,
                                                  result_report_detail::append_string);
            output.push_back('}');
        }
    };

    /// Invalid experiment data is rejected before JSON output is returned.
    enum class ExperimentReportError : std::uint8_t { InvalidExperiment };

    /**
     * @brief Serializes the full experiment search ledger and aligned trial returns.
     * @param experiment Comparable inputs, all attempted trials, and retained returns.
     * @return Deterministic JSON or `InvalidExperiment` for inconsistent trial data.
     * @throws std::bad_alloc If the JSON output cannot be allocated.
     */
    [[nodiscard]] inline Result<std::string, ExperimentReportError> experiment_result_json(
            const ExperimentResult &experiment) {
        using Outcome = Result<std::string, ExperimentReportError>;
        if (!experiment.is_consistent()) {
            return Outcome::failure(ExperimentReportError::InvalidExperiment);
        }
        auto output = std::string{R"({"schema":"orvyquant.experiment_report","version":1,"identity":)"};
        result_report_detail::append_descriptor(output, experiment.identity);
        output.append(",\"search_history_complete\":");
        result_report_detail::append_bool(output, experiment.search_history_complete);
        output.append(",\"comparability\":");
        trade_report_detail::append_experiment_key(output, experiment.comparability);
        output.append(",\"attempts\":");
        result_report_detail::append_sequence(output, experiment.attempts,
                                              trade_report_detail::append_trial);
        output.push_back('}');
        return Outcome::success(std::move(output));
    }

} // namespace orvyquant

#endif
