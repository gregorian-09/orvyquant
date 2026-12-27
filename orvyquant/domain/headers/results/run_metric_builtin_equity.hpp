#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_EQUITY_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_EQUITY_HPP

#include "orvyquant/domain/headers/results/run_metric_builtin_detail.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace orvyquant::run_metric_detail {

    inline void calculate_equity_metrics(const RunResultView<> &view,
                                         const PeriodicMetricInputs &periodic,
                                         const Path &path,
                                         BuiltInRunMetrics &output) {
        const auto unit = currency_unit(view.metadata().reporting_currency);
        const auto &opening = view.initial_equity();
        const auto opening_equity = opening ? opening->reporting_equity : std::nullopt;
        const bool opening_valid =
                opening && opening->effective_at == view.metadata().simulation_start &&
                opening->status == EquityObservationStatus::Complete && opening_equity &&
                opening_equity->currency_id() == view.metadata().reporting_currency &&
                opening->is_consistent(view.metadata().reporting_currency);
        if (opening_valid) {
            output.starting_equity = metric<Money>("run.starting_equity", unit,
                                                   MetricStatus::Valid, opening_equity);
        } else if (opening && opening->status == EquityObservationStatus::Complete &&
                   opening_equity) {
            output.starting_equity = metric<Money>("run.starting_equity", unit,
                                                   MetricStatus::Failed, std::nullopt,
                                                   "invalid-opening-equity");
        } else {
            output.starting_equity = metric<Money>("run.starting_equity", unit, path.status,
                                                   std::nullopt, path.issue);
        }
        if (path.status != MetricStatus::Valid || path.points.empty()) {
            output.ending_equity = path_issue<Money>("run.ending_equity", unit, path);
            output.equity_change = path_issue<Money>("run.equity_change", unit, path);
            output.net_pnl = path_issue<Money>("run.net_pnl", unit, path);
            output.cumulative_return = path_issue<double>("run.cumulative_return",
                                                          ratio_unit(), path);
            output.drawdown = path_issue<DrawdownSummary>("run.drawdown",
                                                          custom_unit("reporting-currency drawdown"), path);
            output.periodic_volatility = path_issue<double>("run.periodic_volatility", ratio_unit(), path);
            output.periodic_sharpe = path_issue<double>("run.periodic_sharpe", ratio_unit(), path);
            output.periodic_sortino = path_issue<double>("run.periodic_sortino", ratio_unit(), path);
            return;
        }
        if (!opening_equity) {
            output.ending_equity = path_issue<Money>("run.ending_equity", unit, path);
            output.equity_change = path_issue<Money>("run.equity_change", unit, path);
            output.net_pnl = path_issue<Money>("run.net_pnl", unit, path);
            output.cumulative_return = path_issue<double>("run.cumulative_return", ratio_unit(), path);
            output.drawdown = path_issue<DrawdownSummary>(
                    "run.drawdown", custom_unit("reporting-currency drawdown"), path);
            output.periodic_volatility = path_issue<double>("run.periodic_volatility", ratio_unit(), path);
            output.periodic_sharpe = path_issue<double>("run.periodic_sharpe", ratio_unit(), path);
            output.periodic_sortino = path_issue<double>("run.periodic_sortino", ratio_unit(), path);
            return;
        }
        const auto &opening_amount = *opening_equity;
        const auto &first = path.points.front();
        const auto &last = path.points.back();
        const auto ending = Money::from_scaled_units(path.currency, last.units, path.scale);
        const auto opening_units = rescale(opening_amount, path.scale);
        const auto starting = opening_units
                                      ? Money::from_scaled_units(path.currency, *opening_units, path.scale)
                                      : std::nullopt;
        const auto change = ending && starting ? ending->checked_subtract(*starting) : std::nullopt;
        const auto flow = has_external_flows(view);
        output.ending_equity = metric<Money>("run.ending_equity", unit, MetricStatus::Valid, ending);
        output.equity_change = change
                                       ? metric<Money>("run.equity_change", unit, MetricStatus::Valid, change)
                                       : metric<Money>("run.equity_change", unit, MetricStatus::Failed,
                                                       std::nullopt, "equity-change-overflow");
        output.net_pnl = flow
                                 ? metric<Money>("run.net_pnl", unit, MetricStatus::NotApplicable,
                                                 std::nullopt, "external-cash-flow")
                                 : output.equity_change;
        if (flow) {
            output.cumulative_return = metric<double>("run.cumulative_return",
                                                      ratio_unit(), MetricStatus::NotApplicable,
                                                      std::nullopt, "external-cash-flow");
        } else if (!opening_units || *opening_units <= 0) {
            output.cumulative_return = metric<double>("run.cumulative_return",
                                                      ratio_unit(), MetricStatus::NotApplicable,
                                                      std::nullopt, "non-positive-starting-equity");
        } else {
            const auto value = static_cast<double>(static_cast<long double>(last.units) -
                                                   static_cast<long double>(*opening_units)) /
                               static_cast<double>(*opening_units);
            output.cumulative_return = metric<double>("run.cumulative_return",
                                                      ratio_unit(), std::isfinite(value) ? MetricStatus::Valid : MetricStatus::Failed,
                                                      std::isfinite(value) ? std::optional{value} : std::nullopt,
                                                      "non-finite-return");
        }

        const auto zero_drawdown = Money::from_scaled_units(
                path.currency, std::int64_t{0}, path.scale);
        auto summary = DrawdownSummary{.maximum_amount = opening_amount,
                                       .maximum_percent = std::nullopt,
                                       .peak_at = {},
                                       .trough_at = {},
                                       .recovered_at = std::nullopt,
                                       .duration = std::chrono::nanoseconds{0},
                                       .longest_duration = std::chrono::nanoseconds{0},
                                       .has_drawdown = false};
        bool drawdown_valid = zero_drawdown.has_value();
        if (zero_drawdown) {
            summary.maximum_amount = *zero_drawdown;
        }
        auto peak = first;
        std::optional<std::size_t> active_peak;
        std::optional<std::size_t> max_peak;
        std::optional<std::size_t> max_trough;
        std::int64_t max_units = 0;
        for (std::size_t index = 1; index < path.points.size(); ++index) {
            const auto &point = path.points.at(index);
            if (point.units >= peak.units) {
                if (active_peak) {
                    const auto duration = duration_ns(path.points.at(*active_peak).time, point.time);
                    if (!duration) {
                        drawdown_valid = false;
                        break;
                    }
                    summary.longest_duration = std::max(summary.longest_duration,
                                                        std::chrono::nanoseconds{*duration});
                    if (max_peak == active_peak) {
                        summary.recovered_at = point.time;
                    }
                    active_peak.reset();
                }
                peak = point;
                continue;
            }
            if (!active_peak) {
                active_peak = index - 1;
            }
            if (point.units < 0 && peak.units > std::numeric_limits<std::int64_t>::max() + point.units) {
                drawdown_valid = false;
                break;
            }
            const auto decline = peak.units - point.units;
            if (decline > max_units) {
                max_units = decline;
                max_peak = active_peak;
                max_trough = index;
            }
        }
        if (active_peak) {
            const auto duration = duration_ns(path.points.at(*active_peak).time, last.time);
            if (duration) {
                summary.longest_duration = std::max(summary.longest_duration,
                                                    std::chrono::nanoseconds{*duration});
            } else {
                drawdown_valid = false;
            }
        }
        if (max_peak && max_trough) {
            summary.has_drawdown = true;
            const auto maximum_amount =
                    Money::from_scaled_units(path.currency, max_units, path.scale);
            if (maximum_amount) {
                summary.maximum_amount = *maximum_amount;
            } else {
                drawdown_valid = false;
            }
            summary.peak_at = path.points.at(*max_peak).time;
            summary.trough_at = path.points.at(*max_trough).time;
            const auto duration = duration_ns(path.points.at(*max_peak).time,
                                              path.points.at(*max_trough).time);
            if (duration) {
                summary.duration = std::chrono::nanoseconds{*duration};
            } else {
                drawdown_valid = false;
            }
            const auto peak_units = path.points.at(*max_peak).units;
            if (peak_units > 0) {
                summary.maximum_percent = static_cast<double>(max_units) /
                                          static_cast<double>(peak_units);
            }
        }
        if (flow) {
            output.drawdown = metric<DrawdownSummary>("run.drawdown",
                                                      custom_unit("reporting-currency drawdown"), MetricStatus::NotApplicable,
                                                      std::nullopt, "external-cash-flow");
        } else if (!drawdown_valid) {
            output.drawdown = metric<DrawdownSummary>("run.drawdown",
                                                      custom_unit("reporting-currency drawdown"), MetricStatus::Failed,
                                                      std::nullopt, "drawdown-arithmetic-overflow");
        } else {
            output.drawdown = metric<DrawdownSummary>("run.drawdown",
                                                      custom_unit("reporting-currency drawdown"), MetricStatus::Valid, summary);
        }

        auto returns = std::vector<long double>{};
        std::optional<std::int64_t> first_period_length;
        bool regular_periods = true;
        auto prior = first;
        bool return_valid = opening_units && *opening_units > 0;
        for (std::size_t index = 1; index < path.points.size(); ++index) {
            const auto &current = path.points.at(index);
            if (current.time == prior.time) {
                prior = current;
                continue;
            }
            if (prior.units <= 0) {
                return_valid = false;
                break;
            }
            returns.push_back((static_cast<long double>(current.units) -
                               static_cast<long double>(prior.units)) /
                              static_cast<long double>(prior.units));
            const auto duration = duration_ns(prior.time, current.time);
            if (!duration || *duration <= 0) {
                return_valid = false;
                break;
            }
            if (!first_period_length) {
                first_period_length = duration;
            } else if (*duration != *first_period_length) {
                regular_periods = false;
            }
            prior = current;
        }
        const auto enough = returns.size() >= 2;
        const auto deviation = enough ? sample_deviation(returns) : std::nullopt;
        const auto period_length = first_period_length.value_or(0);
        if (flow) {
            output.periodic_volatility = metric<double>("run.periodic_volatility",
                                                        ratio_unit(), MetricStatus::NotApplicable,
                                                        std::nullopt, "external-cash-flow");
            output.periodic_sharpe = output.periodic_volatility;
            output.periodic_sortino = output.periodic_volatility;
        } else if (!return_valid || !enough || !regular_periods || !deviation) {
            auto state = MetricStatus::Failed;
            const char *code = "periodic-variance-overflow";
            if (!return_valid) {
                state = MetricStatus::NotApplicable;
                code = "non-positive-equity-denominator";
            } else if (!regular_periods) {
                state = MetricStatus::NotApplicable;
                code = "irregular-period-duration";
            } else if (!enough) {
                state = MetricStatus::InsufficientInput;
                code = "fewer-than-two-periods";
            }
            output.periodic_volatility = metric<double>("run.periodic_volatility",
                                                        ratio_unit(), state, std::nullopt, code);
            output.periodic_sharpe = metric<double>("run.periodic_sharpe",
                                                    ratio_unit(), state, std::nullopt, code);
            output.periodic_sortino = metric<double>("run.periodic_sortino",
                                                     ratio_unit(), state, std::nullopt, code);
        } else {
            output.periodic_volatility = metric<double>("run.periodic_volatility",
                                                        ratio_unit(), MetricStatus::Valid, deviation);
            output.periodic_volatility.parameters = {
                    {.name = "standard-deviation", .value = "sample-n-minus-one"},
                    {.name = "annualized", .value = "false"},
                    {.name = "schedule", .value = view.metadata().observation_schedule.name + "@" + view.metadata().observation_schedule.version},
                    {.name = "period-length-ns", .value = std::to_string(period_length)}};
            auto ratio = [&](const std::vector<double> &baseline,
                             const ResultComponentDescriptor &source, const bool downside,
                             const std::string_view name) {
                if (!source.is_valid() || baseline.size() != returns.size()) {
                    return metric<double>(name, ratio_unit(),
                                          MetricStatus::InsufficientInput, std::nullopt, "unaligned-period-input");
                }
                auto excess = std::vector<long double>{};
                excess.reserve(returns.size());
                long double mean = 0;
                long double shortfall_squares = 0;
                for (std::size_t index = 0; index < returns.size(); ++index) {
                    const auto value = returns.at(index) - static_cast<long double>(baseline.at(index));
                    if (!std::isfinite(value)) {
                        return metric<double>(name, ratio_unit(),
                                              MetricStatus::Failed, std::nullopt, "non-finite-period-input");
                    }
                    excess.push_back(value);
                    mean += value;
                    if (downside && value < 0) {
                        shortfall_squares += value * value;
                    }
                    if (!std::isfinite(mean) || !std::isfinite(shortfall_squares)) {
                        return metric<double>(name, ratio_unit(), MetricStatus::Failed,
                                              std::nullopt, "period-statistic-overflow");
                    }
                }
                mean /= static_cast<long double>(excess.size());
                const auto excess_deviation = downside ? std::optional<double>{}
                                                       : sample_deviation(excess);
                if (!downside && !excess_deviation) {
                    return metric<double>(name, ratio_unit(), MetricStatus::Failed,
                                          std::nullopt, "excess-variance-overflow");
                }
                const auto denominator = downside
                                                 ? std::sqrt(shortfall_squares / static_cast<long double>(excess.size()))
                                                 : static_cast<long double>(*excess_deviation);
                if (denominator == 0 || !std::isfinite(denominator)) {
                    return metric<double>(name, ratio_unit(),
                                          MetricStatus::NotApplicable, std::nullopt, "zero-deviation");
                }
                const auto value = static_cast<double>(mean / denominator);
                auto result = metric<double>(name, ratio_unit(),
                                             std::isfinite(value) ? MetricStatus::Valid : MetricStatus::Failed,
                                             std::isfinite(value) ? std::optional{value} : std::nullopt,
                                             "non-finite-ratio");
                result.parameters.push_back({.name = "baseline-source", .value = source.name});
                result.parameters.push_back({.name = "baseline-version", .value = source.version});
                result.parameters.push_back({.name = "period-count", .value = std::to_string(excess.size())});
                result.parameters.push_back({.name = "annualized", .value = "false"});
                result.parameters.push_back({.name = "denominator",
                                             .value = downside ? "rms-negative-shortfall-all-periods"
                                                               : "sample-standard-deviation-excess-returns"});
                return result;
            };
            output.periodic_sharpe = ratio(periodic.risk_free_returns, periodic.risk_free_source,
                                           false, "run.periodic_sharpe");
            output.periodic_sortino = ratio(periodic.target_returns, periodic.target_source,
                                            true, "run.periodic_sortino");
        }
    }

} // namespace orvyquant::run_metric_detail

#endif
