#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_EVALUATION_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_EVALUATION_HPP

#include "orvyquant/domain/headers/results/run_metric_types.hpp"
#include "orvyquant/domain/headers/results/run_metric_common.hpp"

#include <exception>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace orvyquant {

    /// Evaluates custom metrics independently over one immutable result view.
    template <RunMetric... Metrics>
    [[nodiscard]] auto evaluate_run_metrics(const RunResultView<> &view,
                                            const Metrics &...metrics) {
        const auto evaluate_one = [&]<RunMetric Metric>(const Metric &entry) {
            using Value = typename Metric::value_type;
            auto definition = MetricDefinition{};
            try {
                definition = entry.definition();
            } catch (...) {
                return run_metric_detail::metric<Value>("custom.metric", {.kind = MetricUnitKind::Custom, .currency = std::nullopt, .label = "unknown"}, MetricStatus::Failed,
                                                        std::nullopt, "metric-definition-exception");
            }
            auto failed = [&](const MetricStatus status, const std::string_view code) {
                auto result = run_metric_detail::metric<Value>(definition.identity.name, definition.unit,
                                                               status, std::nullopt, code);
                result.identity = definition.identity;
                result.unit = definition.unit;
                result.scope = definition.scope;
                result.parameters = definition.parameters;
                return result;
            };
            if (!definition.is_valid()) {
                return failed(MetricStatus::Failed, "invalid-metric-definition");
            }
            const auto &required = definition.requirements;
            if (!required.accepts_aborted_prefix &&
                view.completion() != SimulationCompletion::Completed) {
                return failed(MetricStatus::InsufficientInput, "run-aborted");
            }
            if (view.observations().size() < required.minimum_observations) {
                return failed(MetricStatus::InsufficientInput, "observation-count");
            }
            if (required.requires_complete_capture &&
                view.capture_status() != RunCaptureStatus::Complete) {
                return failed(MetricStatus::Incomplete, "capture-incomplete");
            }
            if (required.requires_accounting_capture &&
                view.accounting_capture() != RunAccountingCaptureStatus::Complete) {
                return failed(view.accounting_capture() == RunAccountingCaptureStatus::Incomplete
                                      ? MetricStatus::Incomplete
                                      : MetricStatus::InsufficientInput,
                              "accounting-capture");
            }
            if (required.requires_no_external_cash_flows &&
                !view.committed_facts().cash_transfers.empty()) {
                return failed(MetricStatus::NotApplicable, "external-cash-flow");
            }
            if (!required.accepts_observation_gaps &&
                std::ranges::any_of(view.observations(), [](const auto &sample) {
                    return sample.status != EquityObservationStatus::Complete;
                })) {
                return failed(MetricStatus::Incomplete, "incomplete-observation");
            }
            try {
                auto result = entry.evaluate(view);
                result.identity = definition.identity;
                result.unit = definition.unit;
                result.scope = definition.scope;
                result.parameters = definition.parameters;
                if (result.status == MetricStatus::Valid && !result.value) {
                    return failed(MetricStatus::Failed, "missing-valid-value");
                }
                return result;
            } catch (const std::exception &) {
                return failed(MetricStatus::Failed, "metric-exception");
            } catch (...) {
                return failed(MetricStatus::Failed, "metric-nonstandard-exception");
            }
        };
        return std::tuple{evaluate_one(metrics)...};
    }

    /// Moves the owned result and typed metric tuple into one result value.
    template <typename... MetricResults>
    [[nodiscard]] RunResult<std::tuple<MetricResults...>> with_run_metrics(
            RunResult<> &&result, std::tuple<MetricResults...> &&metrics) {
        auto owned = std::move(result);
        return {.metadata = std::move(owned.metadata), .completion = owned.completion, .finish_hook = owned.finish_hook, .finish_hook_issue = owned.finish_hook_issue, .failure = std::move(owned.failure), .observations = std::move(owned.observations), .diagnostics = std::move(owned.diagnostics), .capture_status = owned.capture_status, .capture_issue = owned.capture_issue, .sink_delivery = owned.sink_delivery, .sink_issue = owned.sink_issue, .accounting_capture = owned.accounting_capture, .initial_equity = std::move(owned.initial_equity), .initial_account = std::move(owned.initial_account), .final_account = std::move(owned.final_account), .committed_facts = std::move(owned.committed_facts), .metrics = std::move(metrics)};
    }

} // namespace orvyquant

#include "orvyquant/domain/headers/results/run_metric_builtin_equity.hpp"
#include "orvyquant/domain/headers/results/run_metric_builtin_accounting.hpp"

namespace orvyquant {

    /// Calculates the built-in metrics from one validated equity path.
    [[nodiscard]] inline BuiltInRunMetrics calculate_run_metrics(
            const RunResultView<> &view, const PeriodicMetricInputs &periodic = {}) {
        auto output = BuiltInRunMetrics{};
        const auto path = run_metric_detail::make_path(view);
        run_metric_detail::calculate_equity_metrics(view, periodic, path, output);
        run_metric_detail::calculate_accounting_metrics(view, path, output);
        return output;
    }

} // namespace orvyquant

#endif
