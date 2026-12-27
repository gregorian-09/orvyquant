#include "orvyquant/domain/headers/results/run_metric_builtin_equity.hpp"

#include <chrono>

namespace {

    using namespace orvyquant;

    [[nodiscard]] EquityObservation equity(const MarketTimestamp time, const Money amount) {
        return {
                .effective_at = time,
                .status = EquityObservationStatus::Complete,
                .reporting_equity = amount,
                .components = {{.kind = EquityComponentKind::Cash,
                                .instrument_id = std::nullopt,
                                .source_currency = amount.currency_id(),
                                .source_value = amount,
                                .reporting_value = amount,
                                .mark = std::nullopt,
                                .conversion = std::nullopt,
                                .diagnostic = {}}}};
    }

    /** @brief Starting equity rejects invalid time, currency, and component totals. */
    [[nodiscard]] bool rejects_malformed_opening_equity() {
        const auto opening_amount = Money::from_scaled_units(CurrencyId{1}, 10000, 2);
        const auto foreign_amount = Money::from_scaled_units(CurrencyId{2}, 10000, 2);
        const auto inconsistent_amount = Money::from_scaled_units(CurrencyId{1}, 10001, 2);
        if (!opening_amount || !foreign_amount || !inconsistent_amount) {
            return false;
        }

        const auto start = MarketTimestamp{std::chrono::seconds{0}};
        const auto end = MarketTimestamp{std::chrono::seconds{1}};
        auto valid_result = RunResult<>{};
        valid_result.metadata.reporting_currency = CurrencyId{1};
        valid_result.metadata.simulation_start = start;
        valid_result.metadata.simulation_end = end;
        valid_result.initial_equity = equity(start, *opening_amount);

        auto wrong_time = valid_result;
        wrong_time.initial_equity.value().effective_at = end;
        auto wrong_currency = valid_result;
        wrong_currency.initial_equity.value().reporting_equity = *foreign_amount;
        auto wrong_components = valid_result;
        wrong_components.initial_equity.value().reporting_equity = *inconsistent_amount;

        const auto starting_status = [](const RunResult<> &result) {
            const auto view = RunResultView<>{result};
            const auto path = run_metric_detail::make_path(view);
            auto output = BuiltInRunMetrics{};
            run_metric_detail::calculate_equity_metrics(view, PeriodicMetricInputs{}, path, output);
            return output.starting_equity.status;
        };
        return starting_status(wrong_time) == MetricStatus::Failed &&
               starting_status(wrong_currency) == MetricStatus::Failed &&
               starting_status(wrong_components) == MetricStatus::Failed;
    }

} // namespace

int main() {
    return rejects_malformed_opening_equity() ? 0 : 1;
}
