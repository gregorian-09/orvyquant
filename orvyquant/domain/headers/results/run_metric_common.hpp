#ifndef ORVYQUANT_DOMAIN_RUN_METRIC_COMMON_HPP
#define ORVYQUANT_DOMAIN_RUN_METRIC_COMMON_HPP

#include "orvyquant/domain/headers/results/run_metric_types.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace orvyquant::run_metric_detail {
    template <typename Value>
    [[nodiscard]] MetricResult<Value> metric(const std::string_view name,
                                             const MetricUnit &unit,
                                             const MetricStatus status,
                                             std::optional<Value> value = std::nullopt,
                                             const std::string_view issue = {}) {
        MetricResult<Value> result{.identity = {.name = std::string{name}, .version = "1"},
                                   .unit = unit,
                                   .scope = {.kind = MetricScopeKind::Run,
                                             .instrument_id = std::nullopt,
                                             .currency_id = std::nullopt,
                                             .label = {}},
                                   .status = status,
                                   .value = std::move(value),
                                   .parameters = {},
                                   .diagnostics = {}};
        if (status != MetricStatus::Valid && !issue.empty()) {
            result.diagnostics.push_back({.code = std::string{issue},
                                          .message = "Metric input or calculation is unavailable."});
        }
        return result;
    }

    [[nodiscard]] inline MetricUnit currency_unit(const CurrencyId currency) {
        return {.kind = MetricUnitKind::Currency, .currency = currency, .label = {}};
    }

    [[nodiscard]] inline MetricUnit custom_unit(const std::string_view label) {
        return {.kind = MetricUnitKind::Custom, .currency = std::nullopt, .label = std::string{label}};
    }

    [[nodiscard]] inline MetricUnit ratio_unit() noexcept {
        return {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = {}};
    }

} // namespace orvyquant::run_metric_detail

#endif
