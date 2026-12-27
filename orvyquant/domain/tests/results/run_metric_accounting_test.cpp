#include "orvyquant/domain/headers/results/run_metric_evaluation.hpp"

#include <chrono>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace {

    using namespace orvyquant;

    [[nodiscard]] MarketTimestamp at(const std::int64_t seconds) {
        return MarketTimestamp{std::chrono::seconds{seconds}};
    }

    [[nodiscard]] Money usd(const std::int64_t units) {
        const auto amount = Money::from_scaled_units(CurrencyId{1}, units, 2);
        if (!amount) {
            throw std::logic_error("USD fixture amount is invalid");
        }
        return *amount;
    }

    [[nodiscard]] EquityObservation equity(const MarketTimestamp time, const Money amount) {
        return {.effective_at = time,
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

    [[nodiscard]] RunResult<> account_fixture() {
        auto result = RunResult<>{};
        result.metadata.reporting_currency = CurrencyId{1};
        result.metadata.simulation_start = at(0);
        result.metadata.simulation_end = at(2);
        result.metadata.observation_schedule = {
                .name = "interval", .version = "1", .configuration = "1 second"};
        result.accounting_capture = RunAccountingCaptureStatus::Complete;
        const auto initial = Money::from_scaled_units(CurrencyId{1}, 1000000, 2);
        const auto final = Money::from_scaled_units(CurrencyId{1}, 1039500, 2);
        const auto middle = Money::from_scaled_units(CurrencyId{1}, 1050000, 2);
        if (!initial || !final || !middle) {
            return result;
        }
        result.initial_account = RunAccountSnapshot{
                .effective_at = at(0), .cash = {{CurrencyId{1}, *initial}}, .positions = {}};
        result.final_account = RunAccountSnapshot{
                .effective_at = at(2), .cash = {{CurrencyId{1}, *final}}, .positions = {}};
        result.initial_equity = equity(at(0), *initial);
        result.observations = {equity(at(1), *middle), equity(at(2), *final)};
        const auto charge = Money::from_scaled_units(CurrencyId{1}, 100, 2);
        const auto rebate = Money::from_scaled_units(CurrencyId{1}, -25, 2);
        if (!charge || !rebate) {
            return result;
        }
        const auto submission = OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{1}};
        result.committed_facts.lifecycle_fees.push_back(
                {.id = {.kind = OrderLifecycleFeeKind::Accepted,
                        .source = submission,
                        .order_id = std::nullopt},
                 .effective_at = at(1),
                 .fees = {{.amount = *charge, .posting_time = at(1), .attribution = submission, .category_id = FeeCategoryId{1}},
                          {.amount = *rebate, .posting_time = at(1), .attribution = submission, .category_id = FeeCategoryId{1}}}});
        return result;
    }

    /** @brief Aggregated equity, cash, fees, and activity retain hand-calculated values. */
    [[nodiscard]] bool aggregates_accounting_and_equity_metrics() {
        const auto result = account_fixture();
        const auto periodic = PeriodicMetricInputs{
                .risk_free_returns = {0.0, 0.0},
                .risk_free_source = {.name = "cash-rate", .version = "1", .configuration = {}},
                .target_returns = {0.0, 0.0},
                .target_source = {.name = "zero-target", .version = "1", .configuration = {}}};
        const auto metrics = calculate_run_metrics(RunResultView<>{result}, periodic);
        if (!metrics.starting_equity.value || !metrics.ending_equity.value ||
            !metrics.equity_change.value || !metrics.cumulative_return.value ||
            !metrics.drawdown.value || !metrics.periodic_volatility.value ||
            !metrics.periodic_sharpe.value || !metrics.periodic_sortino.value ||
            !metrics.cash_by_currency.value || !metrics.pnl_by_source_currency.value ||
            !metrics.fees_by_currency.value || !metrics.activity.value) {
            return false;
        }
        return metrics.starting_equity.is_valid() && metrics.ending_equity.is_valid() &&
               metrics.equity_change.is_valid() && metrics.cumulative_return.is_valid() &&
               metrics.starting_equity.value->scaled_units() == 1000000 &&
               metrics.ending_equity.value->scaled_units() == 1039500 &&
               metrics.equity_change.value->scaled_units() == 39500 &&
               *metrics.cumulative_return.value == 0.0395 &&
               metrics.drawdown.value->maximum_amount.scaled_units() == 10500 &&
               metrics.drawdown.value->trough_at == at(2) &&
               std::abs(*metrics.periodic_volatility.value - std::sqrt(0.0018)) < 1e-12 &&
               std::abs(*metrics.periodic_sharpe.value - (0.02 / std::sqrt(0.0018))) < 1e-12 &&
               std::abs(*metrics.periodic_sortino.value - (0.02 / std::sqrt(0.00005))) < 1e-12 &&
               metrics.cash_by_currency.is_valid() &&
               metrics.cash_by_currency.value->at(0).change.scaled_units() == 39500 &&
               metrics.pnl_by_source_currency.is_valid() &&
               metrics.pnl_by_source_currency.value->at(0).reporting_change.scaled_units() == 39500 &&
               metrics.fees_by_currency.is_valid() &&
               metrics.fees_by_currency.value->at(0).net_amount.scaled_units() == 75 &&
               metrics.activity.is_valid() && metrics.activity.value->lifecycle_fee_postings == 2 &&
               metrics.cumulative_return.diagnostics.empty() &&
               metrics.cash_by_currency.diagnostics.empty() &&
               metrics.pnl_by_source_currency.diagnostics.empty() &&
               metrics.fees_by_currency.diagnostics.empty() && metrics.activity.diagnostics.empty();
    }

    /** @brief A scheduled opening-time mark does not replace the pre-replay baseline. */
    [[nodiscard]] bool same_time_mark_keeps_the_opening_baseline() {
        auto result = account_fixture();
        result.observations.insert(result.observations.begin(), equity(at(0), usd(1100000)));
        const auto metrics = calculate_run_metrics(RunResultView<>{result});
        if (!metrics.drawdown.value || !metrics.equity_change.value) {
            return false;
        }
        return metrics.equity_change.is_valid() && metrics.equity_change.value->scaled_units() == 39500 &&
               metrics.drawdown.is_valid() && metrics.drawdown.value->maximum_amount.scaled_units() == 60500 &&
               metrics.drawdown.value->duration == std::chrono::seconds{2};
    }

    /** @brief Irregular schedules, short paths, zero equity, and zero downside stay explicit. */
    [[nodiscard]] bool reports_period_and_denominator_gaps() {
        auto irregular = RunResult<>{};
        irregular.metadata.reporting_currency = CurrencyId{1};
        irregular.metadata.simulation_start = at(0);
        irregular.metadata.simulation_end = at(5);
        irregular.initial_equity = equity(at(0), usd(10000));
        irregular.observations = {equity(at(1), usd(11000)), equity(at(3), usd(12000)),
                                  equity(at(5), usd(13000))};
        const auto uneven = calculate_run_metrics(RunResultView<>{irregular});

        auto final_only = RunResult<>{};
        final_only.metadata.reporting_currency = CurrencyId{1};
        final_only.metadata.simulation_start = at(0);
        final_only.metadata.simulation_end = at(2);
        final_only.initial_equity = equity(at(0), usd(10000));
        final_only.observations = {equity(at(2), usd(12000))};
        const auto short_series = calculate_run_metrics(RunResultView<>{final_only});

        auto no_losses = RunResult<>{};
        no_losses.metadata.reporting_currency = CurrencyId{1};
        no_losses.metadata.simulation_start = at(0);
        no_losses.metadata.simulation_end = at(2);
        no_losses.initial_equity = equity(at(0), usd(10000));
        no_losses.observations = {equity(at(1), usd(11000)), equity(at(2), usd(12100))};
        const auto no_loss_periodic = PeriodicMetricInputs{
                .risk_free_returns = {0.0, 0.0},
                .risk_free_source = {.name = "cash-rate", .version = "1", .configuration = {}},
                .target_returns = {0.0, 0.0},
                .target_source = {.name = "zero-target", .version = "1", .configuration = {}}};
        const auto no_loss_metrics = calculate_run_metrics(RunResultView<>{no_losses}, no_loss_periodic);

        auto zero_equity = RunResult<>{};
        zero_equity.metadata.reporting_currency = CurrencyId{1};
        zero_equity.metadata.simulation_start = at(0);
        zero_equity.metadata.simulation_end = at(2);
        zero_equity.initial_equity = equity(at(0), usd(0));
        zero_equity.observations = {equity(at(2), usd(10000))};
        const auto zero_metrics = calculate_run_metrics(RunResultView<>{zero_equity});

        return uneven.periodic_volatility.status == MetricStatus::NotApplicable &&
               uneven.periodic_volatility.diagnostics.at(0).code == "irregular-period-duration" &&
               short_series.periodic_volatility.status == MetricStatus::InsufficientInput &&
               no_loss_metrics.periodic_sortino.status == MetricStatus::NotApplicable &&
               zero_metrics.cumulative_return.status == MetricStatus::NotApplicable;
    }

    /** @brief Aborted and incomplete paths do not claim complete-run metrics. */
    [[nodiscard]] bool reports_aborted_and_incomplete_paths() {
        auto aborted = account_fixture();
        aborted.completion = SimulationCompletion::Aborted;
        const auto aborted_metrics = calculate_run_metrics(RunResultView<>{aborted});

        auto incomplete = account_fixture();
        auto &sample = incomplete.observations.at(0);
        sample.status = EquityObservationStatus::Incomplete;
        sample.reporting_equity.reset();
        sample.components.at(0).reporting_value.reset();
        sample.components.at(0).diagnostic = "missing-mark";
        const auto incomplete_metrics = calculate_run_metrics(RunResultView<>{incomplete});

        if (!aborted_metrics.completeness.value || !incomplete_metrics.completeness.value) {
            return false;
        }

        return aborted_metrics.starting_equity.is_valid() &&
               aborted_metrics.ending_equity.status == MetricStatus::Incomplete &&
               aborted_metrics.net_pnl.status == MetricStatus::Incomplete &&
               aborted_metrics.completeness.value->completion == SimulationCompletion::Aborted &&
               incomplete_metrics.equity_change.status == MetricStatus::Incomplete &&
               incomplete_metrics.periodic_volatility.status == MetricStatus::Incomplete &&
               incomplete_metrics.activity.is_valid() &&
               incomplete_metrics.completeness.value->incomplete_observations == 1;
    }

    /** @brief The maximum drawdown records its first recovery and duration. */
    [[nodiscard]] bool records_drawdown_recovery() {
        auto result = RunResult<>{};
        result.metadata.reporting_currency = CurrencyId{1};
        result.metadata.simulation_start = at(0);
        result.metadata.simulation_end = at(2);
        result.initial_equity = equity(at(0), usd(10000));
        result.observations = {equity(at(1), usd(9000)), equity(at(2), usd(10000))};
        const auto metrics = calculate_run_metrics(RunResultView<>{result});
        return metrics.drawdown.value && metrics.drawdown.is_valid() && metrics.drawdown.value->has_drawdown &&
               metrics.drawdown.value->maximum_amount.scaled_units() == 1000 &&
               metrics.drawdown.value->recovered_at == at(2) &&
               metrics.drawdown.value->duration == std::chrono::seconds{1} &&
               metrics.drawdown.value->longest_duration == std::chrono::seconds{2};
    }

    /** @brief External transfers keep equity change but invalidate strategy return. */
    [[nodiscard]] bool external_transfer_is_not_reported_as_strategy_return() {
        auto result = account_fixture();
        const auto transfer = Money::from_scaled_units(CurrencyId{1}, 5000, 2);
        if (!transfer) {
            return false;
        }
        result.committed_facts.cash_transfers.push_back(
                {.amount = *transfer, .source = CashTransferId{1}, .posting_time = at(1)});
        const auto metrics = calculate_run_metrics(RunResultView<>{result});
        return metrics.equity_change.is_valid() &&
               metrics.net_pnl.status == MetricStatus::NotApplicable &&
               metrics.cumulative_return.status == MetricStatus::NotApplicable &&
               metrics.drawdown.status == MetricStatus::NotApplicable &&
               metrics.periodic_volatility.status == MetricStatus::NotApplicable;
    }

} // namespace

int main() {
    if (!aggregates_accounting_and_equity_metrics()) {
        return 1;
    }
    if (!external_transfer_is_not_reported_as_strategy_return()) {
        return 2;
    }
    if (!same_time_mark_keeps_the_opening_baseline()) {
        return 3;
    }
    if (!reports_period_and_denominator_gaps()) {
        return 4;
    }
    if (!reports_aborted_and_incomplete_paths()) {
        return 5;
    }
    if (!records_drawdown_recovery()) {
        return 6;
    }
    return 0;
}
