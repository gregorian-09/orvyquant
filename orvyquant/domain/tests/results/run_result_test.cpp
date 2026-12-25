#include "orvyquant/domain/headers/results/results.hpp"

#include <chrono>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    constexpr auto usd = static_cast<CurrencyId>(1);

    RunMetadata valid_metadata() { return {.schema_version = 1, .run_id = "run-1", .engine_version = "0.1.0", .simulation_start = {}, .simulation_end = {}, .reporting_currency = usd, .strategy = {.name = "example", .version = "2", .configuration = "{}"}, .observation_schedule = {.name = "every-event-time", .version = "1", .configuration = "{}"}, .policies = {}, .inputs = {}}; }

    template <typename Value>
    MetricResult<Value> metric(const std::string_view name, const MetricUnitKind unit_kind,
                               const MetricStatus status, std::optional<Value> value) {
        return {.identity = {.name = std::string{name}, .version = "1"},
                .unit = {.kind = unit_kind, .currency = unit_kind == MetricUnitKind::Currency ? std::optional{usd} : std::nullopt, .label = unit_kind == MetricUnitKind::Percentage ? "percentage-points" : ""},
                .scope = {.kind = MetricScopeKind::Run, .instrument_id = std::nullopt, .currency_id = std::nullopt, .label = ""},
                .status = status,
                .value = std::move(value),
                .parameters = {},
                .diagnostics = {}};
    }

    /** @brief A throwing finish hook leaves completed simulation facts intact. */
    bool separates_run_completion_from_finish_hook_outcome() {
        RunResult<> completed{.metadata = valid_metadata(), .completion = SimulationCompletion::Completed, .finish_hook = FinishHookOutcome::Failed, .failure = std::nullopt, .observations = {}, .diagnostics = {{.code = "finish-hook", .message = "callback threw", .effective_at = std::nullopt, .instrument_id = std::nullopt}}, .metrics = {}};
        auto aborted = completed;
        aborted.completion = SimulationCompletion::Aborted;
        aborted.finish_hook = FinishHookOutcome::NotRun;
        aborted.failure = RunFailure{.event_index = 3, .effective_at = {}, .callback = "on_event", .diagnostic = "callback threw"};
        auto inconsistent = completed;
        inconsistent.failure = aborted.failure;
        return completed.has_consistent_completion() && aborted.has_consistent_completion() &&
               !inconsistent.has_consistent_completion();
    }

    /** @brief Missing marks preserve known cash while withholding consolidated equity. */
    bool preserves_components_when_equity_is_incomplete() {
        const auto cash_result = Money::from_scaled_units(usd, 10'000, 2);
        if (!cash_result) {
            return false;
        }
        const auto cash = cash_result.value();
        const EquityObservation incomplete{.effective_at = {}, .status = EquityObservationStatus::Incomplete, .reporting_equity = std::nullopt, .components = {{.kind = EquityComponentKind::Cash, .instrument_id = std::nullopt, .source_currency = usd, .source_value = cash, .reporting_value = cash, .mark = std::nullopt, .conversion = std::nullopt, .diagnostic = ""}, {.kind = EquityComponentKind::Position, .instrument_id = InstrumentId{7}, .source_currency = usd, .source_value = std::nullopt, .reporting_value = std::nullopt, .mark = std::nullopt, .conversion = std::nullopt, .diagnostic = "no eligible mark"}}};
        const EquityObservation complete{.effective_at = {}, .status = EquityObservationStatus::Complete, .reporting_equity = cash, .components = {incomplete.components.at(0)}};
        auto falsely_incomplete = complete;
        falsely_incomplete.status = EquityObservationStatus::Incomplete;
        falsely_incomplete.reporting_equity = std::nullopt;
        return incomplete.is_consistent(usd) && complete.is_consistent(usd) &&
               !falsely_incomplete.is_consistent(usd) &&
               !incomplete.reporting_equity.has_value() &&
               incomplete.components.at(0).reporting_value == cash;
    }

    /** @brief Complete equity requires a checked, same-scale sum of reporting components. */
    bool rejects_inconsistent_equity_totals() {
        const auto total = Money::from_scaled_units(usd, 10'000, 2);
        const auto other_total = Money::from_scaled_units(usd, 99'900, 2);
        const auto wrong_scale = Money::from_scaled_units(usd, 100'000, 3);
        const auto maximum = Money::from_scaled_units(usd, std::numeric_limits<std::int64_t>::max(), 0);
        const auto one = Money::from_scaled_units(usd, 1, 0);
        if (!total || !other_total || !wrong_scale || !maximum || !one) {
            return false;
        }
        const auto component = [](const Money value) { return EquityObservationComponent{.kind = EquityComponentKind::Cash, .instrument_id = std::nullopt, .source_currency = usd, .source_value = value, .reporting_value = value, .mark = std::nullopt, .conversion = std::nullopt, .diagnostic = ""}; };
        const auto rejects_sum = [&](const Money equity, const std::initializer_list<Money> values) {
            std::vector<EquityObservationComponent> components;
            for (const auto value : values) {
                components.push_back(component(value));
            }
            return !EquityObservation{.effective_at = {}, .status = EquityObservationStatus::Complete, .reporting_equity = equity, .components = std::move(components)}.is_consistent(usd);
        };
        return rejects_sum(other_total.value(), {total.value()}) && rejects_sum(total.value(), {wrong_scale.value()}) &&
               rejects_sum(maximum.value(), {maximum.value(), one.value()});
    }
    /** @brief A valuation cannot use a mark or FX rate before it becomes available. */
    bool rejects_future_conversion_evidence() {
        constexpr auto eur = static_cast<CurrencyId>(2);
        const auto source = Money::from_scaled_units(eur, 10'000, 2);
        const auto converted = Money::from_scaled_units(usd, 11'000, 2);
        const auto rate = Price::from_scaled_units(11'000);
        const auto scale = PriceScale::from_decimal_places(4);
        if (!source || !converted || !rate || !scale) {
            return false;
        }
        const auto time = MarketTimestamp{std::chrono::nanoseconds{10}};
        EquityObservation observation{
                .effective_at = time,
                .status = EquityObservationStatus::Complete,
                .reporting_equity = converted,
                .components = {{.kind = EquityComponentKind::Position,
                                .instrument_id = static_cast<InstrumentId>(7),
                                .source_currency = eur,
                                .source_value = source,
                                .reporting_value = converted,
                                .mark = EquityMarkEvidence{.source = "trade-print", .observed_at = time, .available_at = time, .price = rate.value(), .price_scale = scale.value()},
                                .conversion = EquityConversionEvidence{
                                        .source_instrument_id = static_cast<InstrumentId>(8),
                                        .route = "EUR/USD",
                                        .base_currency = eur,
                                        .quote_currency = usd,
                                        .orientation = EquityRateOrientation::Direct,
                                        .observed_at = time,
                                        .available_at = time + std::chrono::nanoseconds{1},
                                        .rate = rate.value(),
                                        .rate_scale = scale.value()},
                                .diagnostic = ""}}};
        const auto rejects_future_rate = !observation.is_consistent(usd);
        auto &component = observation.components.at(0);
        if (!component.conversion.has_value() || !component.mark.has_value()) {
            return false;
        }
        component.conversion.value().available_at = time;
        component.mark.value().available_at = time + std::chrono::nanoseconds{1};
        const auto rejects_future_mark = !observation.is_consistent(usd);
        component.mark.value().available_at = time;
        component.conversion.value().available_at = time - std::chrono::nanoseconds{1};
        const auto rejects_early_rate = !observation.is_consistent(usd);
        component.conversion.value().available_at = time;
        component.mark.value().available_at = time - std::chrono::nanoseconds{1};
        return rejects_future_rate && rejects_future_mark && rejects_early_rate && !observation.is_consistent(usd);
    }

    /** @brief Heterogeneous metric values retain status and shape behind a read-only borrowed view. */
    bool exposes_a_const_view_over_heterogeneous_metrics() {
        using Metrics = std::tuple<MetricResult<double>, MetricResult<std::vector<double>>>;
        static_assert(!std::is_constructible_v<RunResultView<Metrics>, RunResult<Metrics> &&> && !std::is_constructible_v<RunResultView<Metrics>, const RunResult<Metrics> &&>);
        static_assert(std::is_same_v<decltype(std::declval<const RunResultView<Metrics> &>().observations()), std::span<const EquityObservation>>);
        const RunResult<Metrics> result{.metadata = valid_metadata(), .completion = SimulationCompletion::Completed, .finish_hook = FinishHookOutcome::NotConfigured, .failure = std::nullopt, .observations = {}, .diagnostics = {}, .metrics = {metric("net-pnl", MetricUnitKind::Currency, MetricStatus::Valid, std::optional<double>{125.0}), metric("path", MetricUnitKind::Percentage, MetricStatus::Incomplete, std::optional<std::vector<double>>{{1.0, 1.1}})}};
        const RunResultView<Metrics> view{result};
        const auto &path = std::get<1>(view.metrics());
        const auto missing = metric<double>("sharpe", MetricUnitKind::Ratio, MetricStatus::Valid, std::nullopt);
        const MetricScope ambiguous{.kind = MetricScopeKind::Custom, .instrument_id = InstrumentId{7}, .currency_id = std::nullopt, .label = "strategy-sleeve"};
        return result.metadata.is_valid() && result.has_consistent_completion() &&
               view.completion() == SimulationCompletion::Completed &&
               std::get<0>(view.metrics()).is_valid() && !path.is_valid() && path.value.has_value() &&
               path.value.value().size() == 2 && !missing.is_valid() && !ambiguous.is_valid();
    }

} // namespace

int main() {
    return static_cast<int>(!separates_run_completion_from_finish_hook_outcome() || !preserves_components_when_equity_is_incomplete() || !rejects_inconsistent_equity_totals() || !rejects_future_conversion_evidence() || !exposes_a_const_view_over_heterogeneous_metrics());
}
