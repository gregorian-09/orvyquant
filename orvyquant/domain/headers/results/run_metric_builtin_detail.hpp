#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_DETAIL_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_BUILTIN_DETAIL_HPP

#include "orvyquant/domain/headers/results/run_metric_common.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace orvyquant::run_metric_detail {
    [[nodiscard]] inline std::optional<std::int64_t> rescale(const Money amount,
                                                             const int scale) noexcept {
        if (scale < amount.decimal_places()) {
            return std::nullopt;
        }
        auto units = amount.scaled_units();
        for (auto place = amount.decimal_places(); place < scale; ++place) {
            if ((units > 0 && units > std::numeric_limits<std::int64_t>::max() / 10) ||
                (units < 0 && units < std::numeric_limits<std::int64_t>::min() / 10)) {
                return std::nullopt;
            }
            units *= 10;
        }
        return units;
    }

    [[nodiscard]] inline std::optional<Money> difference(const Money ending,
                                                         const Money opening) noexcept {
        if (ending.currency_id() != opening.currency_id()) {
            return std::nullopt;
        }
        const auto scale = std::max(ending.decimal_places(), opening.decimal_places());
        const auto end_units = rescale(ending, scale);
        const auto start_units = rescale(opening, scale);
        if (!end_units || !start_units) {
            return std::nullopt;
        }
        const auto end = Money::from_scaled_units(ending.currency_id(), *end_units, scale);
        const auto start = Money::from_scaled_units(opening.currency_id(), *start_units, scale);
        return end && start ? end->checked_subtract(*start) : std::nullopt;
    }

    [[nodiscard]] inline std::optional<Money> sum(const Money first,
                                                  const Money second) noexcept {
        if (first.currency_id() != second.currency_id()) {
            return std::nullopt;
        }
        const auto scale = std::max(first.decimal_places(), second.decimal_places());
        const auto left = rescale(first, scale);
        const auto right = rescale(second, scale);
        if (!left || !right) {
            return std::nullopt;
        }
        const auto lhs = Money::from_scaled_units(first.currency_id(), *left, scale);
        const auto rhs = Money::from_scaled_units(second.currency_id(), *right, scale);
        return lhs && rhs ? lhs->checked_add(*rhs) : std::nullopt;
    }

    struct Point {
        MarketTimestamp time;
        std::int64_t units{};
    };

    struct Path {
        MetricStatus status{MetricStatus::InsufficientInput};
        std::string_view issue{"opening-equity-missing"};
        CurrencyId currency{};
        int scale{};
        std::vector<Point> points;
    };

    [[nodiscard]] inline Path failed_path(const MetricStatus status, const std::string_view issue) {
        return {.status = status, .issue = issue, .currency = {}, .scale = 0, .points = {}};
    }

    [[nodiscard]] inline Path make_path(const RunResultView<> &view) {
        if (view.metadata().simulation_end < view.metadata().simulation_start) {
            return failed_path(MetricStatus::Failed, "invalid-run-interval");
        }
        if (view.completion() != SimulationCompletion::Completed) {
            return failed_path(MetricStatus::Incomplete, "aborted-run-prefix");
        }
        if (view.capture_status() != RunCaptureStatus::Complete) {
            return failed_path(MetricStatus::Incomplete, "capture-incomplete");
        }
        const auto &opening = view.initial_equity();
        if (!opening) {
            return {};
        }
        if (opening->effective_at != view.metadata().simulation_start) {
            return failed_path(MetricStatus::Failed, "invalid-opening-equity-boundary");
        }
        if (opening->status != EquityObservationStatus::Complete || !opening->reporting_equity) {
            return failed_path(MetricStatus::Incomplete, "opening-equity-incomplete");
        }
        if (opening->reporting_equity->currency_id() != view.metadata().reporting_currency ||
            !opening->is_consistent(view.metadata().reporting_currency)) {
            return failed_path(MetricStatus::Failed, "opening-reporting-currency-mismatch");
        }
        Path path{.status = MetricStatus::Valid,
                  .issue = {},
                  .currency = opening->reporting_equity->currency_id(),
                  .scale = opening->reporting_equity->decimal_places(),
                  .points = {}};
        path.points.push_back({.time = opening->effective_at, .units = opening->reporting_equity->scaled_units()});
        for (const auto &sample : view.observations()) {
            if (sample.effective_at < opening->effective_at ||
                sample.effective_at > view.metadata().simulation_end) {
                return failed_path(MetricStatus::Failed, "sample-outside-run-interval");
            }
            if (sample.status != EquityObservationStatus::Complete || !sample.reporting_equity) {
                return failed_path(MetricStatus::Incomplete, "incomplete-observation");
            }
            if (sample.reporting_equity->currency_id() != path.currency ||
                !sample.is_consistent(view.metadata().reporting_currency)) {
                return failed_path(MetricStatus::Failed, "reporting-currency-mismatch");
            }
            path.scale = std::max(path.scale, sample.reporting_equity->decimal_places());
        }
        for (const auto &sample : view.observations()) {
            if (sample.effective_at < opening->effective_at) {
                continue;
            }
            if (!sample.reporting_equity) {
                return failed_path(MetricStatus::Incomplete, "incomplete-observation");
            }
            const auto units = rescale(*sample.reporting_equity, path.scale);
            if (!units || sample.effective_at < path.points.back().time) {
                return failed_path(MetricStatus::Failed, "invalid-equity-path");
            }
            path.points.push_back({.time = sample.effective_at, .units = *units});
        }
        if (view.metadata().simulation_end > view.metadata().simulation_start &&
            path.points.back().time != view.metadata().simulation_end) {
            return failed_path(MetricStatus::Incomplete, "final-equity-missing");
        }
        const auto units = rescale(*opening->reporting_equity, path.scale);
        if (!units) {
            return failed_path(MetricStatus::Failed, "equity-rescale-overflow");
        }
        path.points.at(0).units = *units;
        return path;
    }

    [[nodiscard]] inline bool has_external_flows(const RunResultView<> &view) noexcept {
        return !view.committed_facts().cash_transfers.empty();
    }

    [[nodiscard]] inline std::optional<std::int64_t> duration_ns(const MarketTimestamp start,
                                                                 const MarketTimestamp end) noexcept {
        const auto first = start.time_since_epoch().count();
        const auto last = end.time_since_epoch().count();
        if (last < first || (first < 0 && last > std::numeric_limits<std::int64_t>::max() + first)) {
            return std::nullopt;
        }
        return last - first;
    }

    [[nodiscard]] inline MetricStatus path_status(const Path &path) noexcept {
        return path.status;
    }

    template <typename Value>
    [[nodiscard]] MetricResult<Value> path_issue(const std::string_view name,
                                                 const MetricUnit &unit,
                                                 const Path &path) {
        return metric<Value>(name, unit, path_status(path), std::nullopt, path.issue);
    }

    [[nodiscard]] inline std::optional<double> sample_deviation(
            const std::vector<long double> &values) noexcept {
        if (values.size() < 2) {
            return std::nullopt;
        }
        long double mean = 0;
        long double sum = 0;
        std::size_t count = 0;
        for (const auto value : values) {
            ++count;
            const auto delta = value - mean;
            mean += delta / static_cast<long double>(count);
            sum += delta * (value - mean);
            if (!std::isfinite(sum)) {
                return std::nullopt;
            }
        }
        const auto deviation = std::sqrt(sum / static_cast<long double>(count - 1));
        const auto narrowed = static_cast<double>(deviation);
        return std::isfinite(narrowed) ? std::optional{narrowed} : std::nullopt;
    }

} // namespace orvyquant::run_metric_detail

#endif
