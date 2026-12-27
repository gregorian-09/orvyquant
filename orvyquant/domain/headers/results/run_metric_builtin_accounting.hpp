#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_ACCOUNTING_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_ACCOUNTING_HPP

#include "orvyquant/domain/headers/results/run_metric_builtin_detail.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace orvyquant::run_metric_detail {

    inline void calculate_accounting_metrics(const RunResultView<> &view,
                                             const Path &path,
                                             BuiltInRunMetrics &output) {
        const auto &opening = view.initial_equity();
        auto cash = std::vector<RunCashChange>{};
        if (view.accounting_capture() != RunAccountingCaptureStatus::Complete ||
            !view.initial_account() || !view.final_account()) {
            output.cash_by_currency = metric<std::vector<RunCashChange>>("run.cash_by_currency",
                                                                         custom_unit("cash by currency"), MetricStatus::InsufficientInput,
                                                                         std::nullopt, "accounting-capture-unavailable");
        } else {
            bool valid = true;
            for (const auto &start : view.initial_account()->cash) {
                const auto found = std::ranges::find(view.final_account()->cash, start.currency_id,
                                                     &RunCashBalance::currency_id);
                const auto end = found == view.final_account()->cash.end()
                                         ? Money::from_scaled_units(start.currency_id, std::int64_t{0}, start.amount.decimal_places())
                                         : std::optional<Money>{found->amount};
                const auto delta = end ? difference(*end, start.amount) : std::nullopt;
                if (!end || !delta) {
                    valid = false;
                    break;
                }
                cash.push_back({.currency_id = start.currency_id, .opening = start.amount, .ending = *end, .change = *delta});
            }
            for (const auto &end : view.final_account()->cash) {
                const auto found = std::ranges::find(view.initial_account()->cash, end.currency_id,
                                                     &RunCashBalance::currency_id);
                if (found != view.initial_account()->cash.end()) {
                    continue;
                }
                const auto zero = Money::from_scaled_units(end.currency_id, std::int64_t{0},
                                                           end.amount.decimal_places());
                const auto delta = zero ? difference(end.amount, *zero) : std::nullopt;
                if (!zero || !delta) {
                    valid = false;
                    break;
                }
                cash.push_back({.currency_id = end.currency_id, .opening = *zero, .ending = end.amount, .change = *delta});
            }
            output.cash_by_currency = metric<std::vector<RunCashChange>>("run.cash_by_currency",
                                                                         custom_unit("cash by currency"), valid ? MetricStatus::Valid : MetricStatus::Failed,
                                                                         valid ? std::optional{std::move(cash)} : std::nullopt,
                                                                         "cash-change-overflow");
            if (valid) {
                std::ranges::sort(*output.cash_by_currency.value, {}, &RunCashChange::currency_id);
                output.cash_by_currency.parameters = {
                        {.name = "formula", .value = "ending-cash-minus-opening-cash"},
                        {.name = "external-flows", .value = "included"}};
            }
        }

        const EquityObservation *ending_observation = nullptr;
        if (opening.has_value()) {
            if (view.metadata().simulation_end == view.metadata().simulation_start) {
                const auto found = std::ranges::find(view.observations(), view.metadata().simulation_end,
                                                     &EquityObservation::effective_at);
                if (found == view.observations().end()) {
                    ending_observation = std::addressof(opening.value());
                } else {
                    ending_observation = std::addressof(*found);
                }
            } else if (!view.observations().empty()) {
                ending_observation = std::addressof(view.observations().back());
            }
        }
        auto pnl = std::vector<RunCurrencyPnl>{};
        if (path.status != MetricStatus::Valid || (ending_observation == nullptr)) {
            output.pnl_by_source_currency = path_issue<std::vector<RunCurrencyPnl>>(
                    "run.pnl_by_source_currency", custom_unit("P&L contribution by source currency"), path);
        } else if (has_external_flows(view)) {
            output.pnl_by_source_currency = metric<std::vector<RunCurrencyPnl>>(
                    "run.pnl_by_source_currency", custom_unit("P&L contribution by source currency"),
                    MetricStatus::NotApplicable, std::nullopt, "external-cash-flow");
        } else {
            struct ComponentValue {
                CurrencyId source_currency;
                bool ending;
                Money reporting_value;
            };
            auto values = std::vector<ComponentValue>{};
            for (const auto &component : opening->components) {
                if (!component.reporting_value) {
                    values.clear();
                    break;
                }
                values.push_back({.source_currency = component.source_currency, .ending = false, .reporting_value = *component.reporting_value});
            }
            bool valid = values.size() == opening->components.size();
            if (valid) {
                for (const auto &component : ending_observation->components) {
                    if (!component.reporting_value) {
                        valid = false;
                        break;
                    }
                    values.push_back({.source_currency = component.source_currency, .ending = true, .reporting_value = *component.reporting_value});
                }
            }
            std::ranges::sort(values, {}, &ComponentValue::source_currency);
            for (std::size_t begin = 0; valid && begin < values.size();) {
                auto end = begin;
                auto opening_total = std::optional<Money>{};
                auto ending_total = std::optional<Money>{};
                while (end < values.size() && values.at(end).source_currency == values.at(begin).source_currency) {
                    auto &total = values.at(end).ending ? ending_total : opening_total;
                    total = total ? sum(*total, values.at(end).reporting_value)
                                  : std::optional<Money>{values.at(end).reporting_value};
                    if (!total) {
                        valid = false;
                        break;
                    }
                    ++end;
                }
                if (!valid) {
                    break;
                }
                const auto &known = opening_total ? *opening_total : *ending_total;
                const auto zero = Money::from_scaled_units(known.currency_id(), std::int64_t{0},
                                                           known.decimal_places());
                const auto start = opening_total ? opening_total : zero;
                const auto finish = ending_total ? ending_total : zero;
                const auto change = start && finish ? difference(*finish, *start) : std::nullopt;
                if (!change) {
                    valid = false;
                    break;
                }
                pnl.push_back({.source_currency = values.at(begin).source_currency, .reporting_change = *change});
                begin = end;
            }
            output.pnl_by_source_currency = metric<std::vector<RunCurrencyPnl>>(
                    "run.pnl_by_source_currency", custom_unit("P&L contribution by source currency"),
                    valid ? MetricStatus::Valid : MetricStatus::Failed,
                    valid ? std::optional{std::move(pnl)} : std::nullopt, "currency-pnl-overflow");
            if (valid) {
                output.pnl_by_source_currency.parameters = {
                        {.name = "method", .value = "reporting-value-change-grouped-by-source-currency"},
                        {.name = "external-flows", .value = "none"}};
            }
        }

        auto fees = std::vector<Money>{};
        auto execution_fee_count = std::size_t{0};
        auto lifecycle_fee_count = std::size_t{0};
        if (view.accounting_capture() != RunAccountingCaptureStatus::Complete) {
            output.fees_by_currency = metric<std::vector<RunFeeByCurrency>>("run.fees_by_currency",
                                                                            custom_unit("fees by source currency"), MetricStatus::InsufficientInput,
                                                                            std::nullopt, "accounting-capture-unavailable");
        } else {
            for (const auto &execution : view.committed_facts().executions) {
                for (const auto &fee : execution.fees) {
                    fees.push_back(fee.amount);
                    ++execution_fee_count;
                }
            }
            for (const auto &event : view.committed_facts().lifecycle_fees) {
                for (const auto &fee : event.fees) {
                    fees.push_back(fee.amount);
                    ++lifecycle_fee_count;
                }
            }
            std::ranges::sort(fees, {}, &Money::currency_id);
            auto totals = std::vector<RunFeeByCurrency>{};
            bool valid = true;
            for (std::size_t begin = 0; begin < fees.size();) {
                auto end = begin + 1;
                auto scale = fees.at(begin).decimal_places();
                while (end < fees.size() && fees.at(end).currency_id() == fees.at(begin).currency_id()) {
                    scale = std::max(scale, fees.at(end).decimal_places());
                    ++end;
                }
                auto units = std::int64_t{0};
                for (auto index = begin; index < end; ++index) {
                    const auto converted = rescale(fees.at(index), scale);
                    if (!converted || (*converted > 0 && units > std::numeric_limits<std::int64_t>::max() - *converted) ||
                        (*converted < 0 && units < std::numeric_limits<std::int64_t>::min() - *converted)) {
                        valid = false;
                        break;
                    }
                    units += *converted;
                }
                const auto amount = Money::from_scaled_units(fees.at(begin).currency_id(), units, scale);
                if (!amount) {
                    valid = false;
                    break;
                }
                totals.push_back({.currency_id = fees.at(begin).currency_id(), .net_amount = *amount});
                begin = end;
            }
            output.fees_by_currency = metric<std::vector<RunFeeByCurrency>>("run.fees_by_currency",
                                                                            custom_unit("fees by source currency"), valid ? MetricStatus::Valid : MetricStatus::Failed,
                                                                            valid ? std::optional{std::move(totals)} : std::nullopt, "fee-total-overflow");
            if (valid) {
                output.fees_by_currency.parameters = {
                        {.name = "sign", .value = "positive-charge-negative-rebate"},
                        {.name = "grouping", .value = "source-currency"}};
            }
        }

        if (view.accounting_capture() != RunAccountingCaptureStatus::Complete) {
            output.activity = metric<RunActivitySummary>("run.activity", custom_unit("committed activity"),
                                                         MetricStatus::InsufficientInput, std::nullopt, "accounting-capture-unavailable");
        } else {
            auto position_changes = view.committed_facts().executions.size();
            bool count_valid = true;
            for (const auto &event : view.committed_facts().lifecycle_events) {
                if (event.plan.positions.size() > std::numeric_limits<std::size_t>::max() - position_changes) {
                    count_valid = false;
                    break;
                }
                position_changes += event.plan.positions.size();
            }
            output.activity = metric<RunActivitySummary>("run.activity", custom_unit("committed activity"),
                                                         count_valid ? MetricStatus::Valid : MetricStatus::Failed,
                                                         count_valid ? std::optional{RunActivitySummary{
                                                                               .accepted_orders = view.committed_facts().orders.size(),
                                                                               .executions = view.committed_facts().executions.size(),
                                                                               .position_changes = position_changes,
                                                                               .execution_fee_postings = execution_fee_count,
                                                                               .lifecycle_fee_postings = lifecycle_fee_count,
                                                                               .lifecycle_events = view.committed_facts().lifecycle_events.size(),
                                                                               .cash_transfers = view.committed_facts().cash_transfers.size()}}
                                                                     : std::nullopt,
                                                         "activity-count-overflow");
        }
        const auto &initial_observation = view.initial_equity();
        const auto opening_complete = initial_observation.has_value() &&
                                      initial_observation->status == EquityObservationStatus::Complete &&
                                      initial_observation->reporting_equity.has_value() &&
                                      initial_observation->is_consistent(view.metadata().reporting_currency);
        auto completeness = RunCompletenessSummary{.completion = view.completion(),
                                                   .capture = view.capture_status(),
                                                   .accounting = view.accounting_capture(),
                                                   .observations = view.observations().size(),
                                                   .incomplete_observations = 0,
                                                   .diagnostics = view.diagnostics().size(),
                                                   .opening_observation_present = initial_observation.has_value(),
                                                   .opening_observation_complete = opening_complete};
        if (initial_observation) {
            for (const auto &component : initial_observation->components) {
                if (!component.diagnostic.empty()) {
                    ++completeness.diagnostics;
                }
            }
        }
        for (const auto &sample : view.observations()) {
            if (sample.status != EquityObservationStatus::Complete || !sample.reporting_equity ||
                !sample.is_consistent(view.metadata().reporting_currency)) {
                ++completeness.incomplete_observations;
            }
            for (const auto &component : sample.components) {
                if (!component.diagnostic.empty()) {
                    ++completeness.diagnostics;
                }
            }
        }
        output.completeness = metric<RunCompletenessSummary>("run.completeness",
                                                             custom_unit("run completeness"), MetricStatus::Valid, completeness);
    }

} // namespace orvyquant::run_metric_detail

#endif
