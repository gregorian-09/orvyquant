#include "orvyquant/domain/headers/results/portfolio_return_series.hpp"
#include "orvyquant/domain/headers/results/portfolio_risk_analysis.hpp"
#include "orvyquant/domain/headers/results/run_performance_analysis.hpp"
#include "orvyquant/domain/headers/results/trade_result_report.hpp"
#include "orvyquant/concepts/headers/concepts.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

    using namespace orvyquant;

    constexpr auto usd = static_cast<CurrencyId>(1);

    static_assert(PortfolioReturnPolicy<TimeWeightedPortfolioReturnPolicy>);
    static_assert(TailRiskPolicy<HistoricalTailRiskPolicy>);

    MarketTimestamp time(const std::int64_t nanoseconds) {
        return MarketTimestamp{std::chrono::nanoseconds{nanoseconds}};
    }

    EquityObservation mark(const MarketTimestamp at, const std::int64_t cents) {
        const auto equity_result = Money::from_scaled_units(usd, cents, 2);
        if (!equity_result.has_value()) {
            return {.effective_at = at,
                    .status = EquityObservationStatus::Incomplete,
                    .reporting_equity = std::nullopt,
                    .components = {}};
        }
        const auto equity = equity_result.value();
        return {.effective_at = at,
                .status = EquityObservationStatus::Complete,
                .reporting_equity = equity,
                .components = {{.kind = EquityComponentKind::Cash,
                                .instrument_id = std::nullopt,
                                .source_currency = usd,
                                .source_value = equity,
                                .reporting_value = equity,
                                .mark = std::nullopt,
                                .conversion = std::nullopt,
                                .diagnostic = {}}}};
    }

    RunResult<> base_run(const MarketTimestamp end) {
        auto run = RunResult<>{};
        run.metadata = {.schema_version = 1,
                        .run_id = "return-series-test",
                        .engine_version = "test",
                        .simulation_start = time(0),
                        .simulation_end = end,
                        .reporting_currency = usd,
                        .strategy = {.name = "test-strategy",
                                     .version = "1",
                                     .configuration = {}},
                        .observation_schedule = {.name = "test-schedule",
                                                 .version = "1",
                                                 .configuration = {}},
                        .policies = {},
                        .inputs = {}};
        run.initial_equity = mark(time(0), 10'000);
        return run;
    }

    /** @brief Flow-free samples become simple returns with exact valuation endpoints. */
    bool builds_flow_free_returns() {
        auto run = base_run(time(20));
        run.observations = {mark(time(10), 11'000), mark(time(20), 12'100)};
        const auto series = make_portfolio_return_series(RunResultView<>{run}, {});
        return series && series.value().status == MetricStatus::Valid &&
               series.value().periods.size() == 2 &&
               std::abs(series.value().periods.at(0).simple_return - 0.1) < 1e-12 &&
               std::abs(series.value().periods.at(1).simple_return - 0.1) < 1e-12 &&
               series.value().periods.at(0).start_equity.scaled_units() == 10'000 &&
               series.value().periods.at(1).end_equity.scaled_units() == 12'100;
    }

    /** @brief The last complete sample at a timestamp starts the next return interval. */
    bool uses_last_same_time_observation_for_returns() {
        auto run = base_run(time(20));
        run.observations = {mark(time(10), 11'000), mark(time(10), 12'000),
                            mark(time(20), 13'200)};
        const auto series = make_portfolio_return_series(RunResultView<>{run}, {});
        return series && series.value().status == MetricStatus::Valid &&
               series.value().periods.size() == 2 &&
               std::abs(series.value().periods.at(0).simple_return - 0.2) < 1e-12 &&
               std::abs(series.value().periods.at(1).simple_return - 0.1) < 1e-12;
    }

    /** @brief An incomplete mark breaks the return path instead of bridging across the gap. */
    bool does_not_bridge_incomplete_equity_observations() {
        auto run = base_run(time(30));
        run.observations = {mark(time(10), 11'000),
                            {.effective_at = time(15),
                             .status = EquityObservationStatus::Incomplete,
                             .reporting_equity = std::nullopt,
                             .components = {}},
                            mark(time(20), 12'000),
                            mark(time(30), 13'200)};
        const auto series = make_portfolio_return_series(RunResultView<>{run}, {});
        return series && series.value().status == MetricStatus::Incomplete &&
               series.value().periods.size() == 2 &&
               series.value().periods.at(0).start_at == time(0) &&
               series.value().periods.at(0).end_at == time(10) &&
               series.value().periods.at(1).start_at == time(20) &&
               series.value().periods.at(1).end_at == time(30) &&
               std::abs(series.value().periods.at(1).simple_return - 0.1) < 1e-12;
    }

    /** @brief Explicit pre/post-flow values remove a deposit from the measured return. */
    bool splits_returns_at_external_flow() {
        auto run = base_run(time(30));
        run.observations = {mark(time(10), 10'500), mark(time(20), 21'000),
                            mark(time(30), 23'100)};
        const auto deposit = Money::from_scaled_units(usd, 10'000, 2);
        if (!deposit.has_value()) {
            return false;
        }
        run.committed_facts.cash_transfers.push_back(
                {.amount = deposit.value(),
                 .source = CashTransferId{1},
                 .posting_time = time(20)});
        const auto boundary = PortfolioFlowBoundary{.effective_at = time(20),
                                                    .before_flow = mark(time(20), 11'000),
                                                    .after_flow = mark(time(20), 21'000)};
        const auto series = make_portfolio_return_series(
                RunResultView<>{run}, std::span<const PortfolioFlowBoundary>{&boundary, 1});
        auto json = std::string{};
        if (series) {
            RunMetricJsonAdapter<PortfolioReturnSeries>::append(json, series.value());
        }
        return series && series.value().status == MetricStatus::Valid &&
               series.value().source_run_id == run.metadata.run_id &&
               series.value().source_observation_count == run.observations.size() &&
               series.value().periods.size() == 3 &&
               std::abs(series.value().periods.at(0).simple_return - 0.05) < 1e-12 &&
               std::abs(series.value().periods.at(1).simple_return - (11'000.0 / 10'500.0 - 1.0)) < 1e-12 &&
               std::abs(series.value().periods.at(2).simple_return - 0.1) < 1e-12 &&
               series.value().periods.at(1).end_equity.scaled_units() == 11'000 &&
               series.value().periods.at(2).start_equity.scaled_units() == 21'000 &&
               series.value().periods.at(0).start_source.kind ==
                       PortfolioReturnPointKind::OpeningEquity &&
               series.value().periods.at(0).end_source.kind ==
                       PortfolioReturnPointKind::ScheduledObservation &&
               series.value().periods.at(1).end_source.kind ==
                       PortfolioReturnPointKind::PreFlowBoundary &&
               series.value().periods.at(2).start_source.kind ==
                       PortfolioReturnPointKind::PostFlowBoundary &&
               series.value().periods.at(2).end_source.index == 2 &&
               json.find(R"("source_run_id":"return-series-test")") != std::string::npos &&
               json.find("\"source_observation_count\":3") != std::string::npos &&
               json.find("\"observation_schedule\"") != std::string::npos &&
               json.find(R"("flow_boundaries":[{"effective_at_ns":20)") != std::string::npos &&
               json.find("\"before_flow\"") != std::string::npos &&
               json.find("\"after_flow\"") != std::string::npos &&
               json.find(R"("start_source":{"kind":"opening_equity")") != std::string::npos &&
               json.find(R"("start_source":{"kind":"post_flow_boundary")") != std::string::npos &&
               json.find(R"("end_source":{"kind":"scheduled_observation")") != std::string::npos;
    }

    /** @brief Removes a withdrawal from the measured return using explicit boundary marks. */
    bool splits_returns_at_external_withdrawal() {
        auto run = base_run(time(30));
        run.observations = {mark(time(10), 10'500), mark(time(20), 11'000),
                            mark(time(30), 1'100)};
        const auto withdrawal = Money::from_scaled_units(usd, -10'000, 2);
        if (!withdrawal.has_value()) {
            return false;
        }
        run.committed_facts.cash_transfers.push_back(
                {.amount = withdrawal.value(),
                 .source = CashTransferId{4},
                 .posting_time = time(20)});
        const auto boundary = PortfolioFlowBoundary{.effective_at = time(20),
                                                    .before_flow = mark(time(20), 11'000),
                                                    .after_flow = mark(time(20), 1'000)};
        const auto series = make_portfolio_return_series(
                RunResultView<>{run}, std::span<const PortfolioFlowBoundary>{&boundary, 1});
        return series && series.value().status == MetricStatus::Valid &&
               series.value().periods.size() == 3 &&
               std::abs(series.value().periods.at(0).simple_return - 0.05) < 1e-12 &&
               std::abs(series.value().periods.at(1).simple_return - (11'000.0 / 10'500.0 - 1.0)) <
                       1e-12 &&
               std::abs(series.value().periods.at(2).simple_return - 0.1) < 1e-12 &&
               series.value().periods.at(2).start_equity.scaled_units() == 1'000 &&
               series.value().periods.at(2).end_equity.scaled_units() == 1'100;
    }

    /** @brief Rejects out-of-range endpoint provenance without indexing past owned evidence. */
    bool rejects_invalid_return_endpoint_reference() {
        auto run = base_run(time(20));
        run.observations = {mark(time(10), 10'500), mark(time(20), 22'000)};
        const auto transfer = Money::from_scaled_units(usd, 10'000, 2);
        if (!transfer.has_value()) {
            return false;
        }
        run.committed_facts.cash_transfers.push_back(
                {.amount = transfer.value(),
                 .source = CashTransferId{3},
                 .posting_time = time(10)});
        const auto boundary = PortfolioFlowBoundary{.effective_at = time(10),
                                                    .before_flow = mark(time(10), 11'000),
                                                    .after_flow = mark(time(10), 21'000)};
        auto series = make_portfolio_return_series(
                RunResultView<>{run}, std::span<const PortfolioFlowBoundary>{&boundary, 1});
        if (!series || series.value().periods.empty()) {
            return false;
        }
        series.value().periods.at(0).end_source.index = 1;
        return !series.value().is_consistent();
    }

    /** @brief A transfer without explicit boundary valuations makes the series incomplete. */
    bool rejects_unvalued_flow_boundary_as_incomplete() {
        auto run = base_run(time(20));
        run.observations = {mark(time(10), 11'000), mark(time(20), 22'000)};
        const auto transfer = Money::from_scaled_units(usd, 10'000, 2);
        if (!transfer.has_value()) {
            return false;
        }
        run.committed_facts.cash_transfers.push_back(
                {.amount = transfer.value(),
                 .source = CashTransferId{2},
                 .posting_time = time(10)});
        const auto series = make_portfolio_return_series(RunResultView<>{run}, {});
        return series && series.value().status == MetricStatus::Incomplete &&
               series.value().periods.empty() && !series.value().diagnostics.empty() &&
               series.value().diagnostics.at(0).code == "flow-boundary-valuations-missing";
    }

    /** @brief Invalid boundary order is rejected before any return values are emitted. */
    bool rejects_duplicate_flow_boundaries() {
        auto run = base_run(time(20));
        const auto boundary = PortfolioFlowBoundary{.effective_at = time(10),
                                                    .before_flow = mark(time(10), 11'000),
                                                    .after_flow = mark(time(10), 21'000)};
        const auto boundaries = std::vector<PortfolioFlowBoundary>{boundary, boundary};
        const auto series = make_portfolio_return_series(
                RunResultView<>{run}, std::span<const PortfolioFlowBoundary>{boundaries});
        return !series && series.error() == PortfolioReturnError::InvalidFlowBoundary;
    }

    /** @brief Runs return construction and historical VaR/ES through the public analysis pipeline. */
    bool analyzes_flow_adjusted_returns_with_tail_risk() {
        auto run = base_run(time(30));
        run.observations = {mark(time(10), 9'000), mark(time(20), 11'000),
                            mark(time(30), 10'500)};
        const auto tail = HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                .confidence_basis_points = 8'000,
                .minimum_observations = 2,
                .quantile = HistoricalQuantileConvention::NearestRank,
                .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}};
        const auto result = analyze_portfolio_risk(
                RunResultView<>{run}, {}, TimeWeightedPortfolioReturnPolicy{}, tail);
        if (!result || result.value().returns.status != MetricStatus::Valid ||
            result.value().returns.periods.size() != 3 ||
            !result.value().tail_risk.value_at_risk.is_valid() ||
            !result.value().tail_risk.expected_shortfall.is_valid() ||
            !result.value().tail_risk.value_at_risk.value.has_value()) {
            return false;
        }
        return std::abs(result.value().tail_risk.value_at_risk.value.value() - 0.10) < 1e-12;
    }

    /** @brief Runs all per-run trade and portfolio-risk defaults through one public entry point. */
    bool analyzes_all_default_run_metrics_without_trades() {
        auto run = base_run(time(30));
        run.initial_equity = mark(time(0), 10'000);
        run.observations = {mark(time(10), 10'100), mark(time(20), 10'200),
                            mark(time(30), 10'300)};
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{.effective_at = time(0), .cash = {}, .positions = {}};
        run.final_account = RunAccountSnapshot{.effective_at = time(30), .cash = {}, .positions = {}};
        const auto result = analyze_run_performance(
                RunResultView<>{run}, {}, CashAssetFifoRealizationPolicy{{}},
                PositionCycleTradeGroupingPolicy{},
                ExecutionQuantityTradeCostPolicy{RoundingMode::HalfEven,
                                                 TradeCostRemainderDestination::ClosingCycle},
                DefaultTradeStatisticsPolicy{RoundingMode::HalfEven},
                TimeWeightedPortfolioReturnPolicy{},
                HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                        .confidence_basis_points = 8'000,
                        .minimum_observations = 2,
                        .quantile = HistoricalQuantileConvention::NearestRank,
                        .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}});
        return result && result.value().trade.statistics.by_currency.empty() &&
               result.value().portfolio.returns.periods.size() == 3 &&
               result.value().portfolio.tail_risk.value_at_risk.is_valid();
    }

    /** @brief One immutable run feeds trade grouping, cost accounting, returns, and tail metrics. */
    bool analyzes_trade_and_portfolio_metrics_end_to_end() {
        constexpr auto instrument = InstrumentId{9};
        auto run = base_run(time(30));
        run.observations = {mark(time(10), 10'100), mark(time(20), 10'099),
                            mark(time(30), 10'100)};
        run.accounting_capture = RunAccountingCaptureStatus::Complete;
        run.initial_account = RunAccountSnapshot{.effective_at = time(0), .cash = {}, .positions = {}};
        run.final_account = RunAccountSnapshot{.effective_at = time(30), .cash = {}, .positions = {}};
        auto position = Position{instrument};
        const auto price_scale = PriceScale::from_decimal_places(2);
        if (!price_scale) {
            return false;
        }
        const auto buy_price = Price::from_scaled_units(10'000);
        const auto sell_price = Price::from_scaled_units(10'100);
        const auto one_share = Quantity::from_scaled_units(1);
        if (!buy_price.has_value() || !sell_price.has_value() || !one_share.has_value()) {
            return false;
        }
        const auto buy = Fill::from_execution(
                ExecutionId{1}, OrderId{1}, instrument, OrderSide::Buy, buy_price.value(),
                one_share.value(), time(10));
        const auto sell = Fill::from_execution(
                ExecutionId{2}, OrderId{2}, instrument, OrderSide::Sell, sell_price.value(),
                one_share.value(), time(20));
        if (!buy || !sell) {
            return false;
        }
        const auto before_buy = position;
        if (!position.apply_fill(buy.value())) {
            return false;
        }
        const auto before_sell = position;
        if (!position.apply_fill(sell.value())) {
            return false;
        }
        const auto zero_amount = Money::from_scaled_units(usd, 0, 2);
        if (!zero_amount.has_value()) {
            return false;
        }
        const auto zero = zero_amount.value();
        run.committed_facts.executions = {
                {.fill = buy.value(),
                 .cash_posting = {.amount = zero, .source = ExecutionId{1}, .posting_time = time(10)},
                 .fees = {},
                 .price_scale = price_scale,
                 .quantity_decimal_places = 0,
                 .accounting_sequence = 1},
                {.fill = sell.value(),
                 .cash_posting = {.amount = zero, .source = ExecutionId{2}, .posting_time = time(20)},
                 .fees = {},
                 .price_scale = price_scale,
                 .quantity_decimal_places = 0,
                 .accounting_sequence = 2}};
        run.committed_facts.position_transitions = {
                {.accounting_sequence = 1,
                 .instrument_id = instrument,
                 .before = before_buy,
                 .after = before_sell,
                 .effective_at = time(10),
                 .applied_at = time(10),
                 .source_kind = PositionAccountingSourceKind::Execution,
                 .quantity_decimal_places = 0},
                {.accounting_sequence = 2,
                 .instrument_id = instrument,
                 .before = before_sell,
                 .after = position,
                 .effective_at = time(20),
                 .applied_at = time(20),
                 .source_kind = PositionAccountingSourceKind::Execution,
                 .quantity_decimal_places = 0}};
        const auto terms = StockTerms::from_share_decimal_places(usd, 0);
        const auto realization_scale = PriceScale::from_decimal_places(2);
        if (!terms || !realization_scale) {
            return false;
        }
        const auto result = analyze_run_performance(
                RunResultView<>{run}, {},
                CashAssetFifoRealizationPolicy{{{.instrument_id = instrument,
                                                 .stock_terms = terms.value(),
                                                 .output_scale = realization_scale.value(),
                                                 .rounding = RoundingMode::HalfEven}}},
                PositionCycleTradeGroupingPolicy{},
                ExecutionQuantityTradeCostPolicy{RoundingMode::HalfEven,
                                                 TradeCostRemainderDestination::ClosingCycle},
                DefaultTradeStatisticsPolicy{RoundingMode::HalfEven},
                TimeWeightedPortfolioReturnPolicy{},
                HistoricalTailRiskPolicy{HistoricalTailRiskConfig{
                        .confidence_basis_points = 8'000,
                        .minimum_observations = 2,
                        .quantile = HistoricalQuantileConvention::NearestRank,
                        .expected_shortfall_tail = ExpectedShortfallTailRule::IncludeBoundaryTies}});
        return result && result.value().trade.outcomes.closed_cycles.size() == 1 &&
               result.value().trade.statistics.by_currency.size() == 1 &&
               result.value().trade.statistics.by_currency.at(0).win_rate.is_valid() &&
               result.value().portfolio.returns.periods.size() == 3 &&
               result.value().portfolio.tail_risk.value_at_risk.is_valid();
    }

} // namespace

int main() try {
    if (!builds_flow_free_returns()) {
        std::cerr << "flow-free return series is incorrect\n";
        return 1;
    }
    if (!uses_last_same_time_observation_for_returns()) {
        std::cerr << "same-time observations were not coalesced for return intervals\n";
        return 2;
    }
    if (!does_not_bridge_incomplete_equity_observations()) {
        std::cerr << "return series bridged an incomplete equity observation\n";
        return 3;
    }
    if (!splits_returns_at_external_flow()) {
        std::cerr << "external flow was not removed from measured return\n";
        return 4;
    }
    if (!rejects_invalid_return_endpoint_reference()) {
        std::cerr << "invalid return evidence reference was accepted\n";
        return 10;
    }
    if (!splits_returns_at_external_withdrawal()) {
        std::cerr << "withdrawal was not removed from measured return\n";
        return 11;
    }
    if (!rejects_unvalued_flow_boundary_as_incomplete()) {
        std::cerr << "missing flow valuations did not mark returns incomplete\n";
        return 5;
    }
    if (!rejects_duplicate_flow_boundaries()) {
        std::cerr << "duplicate flow boundaries were accepted\n";
        return 6;
    }
    if (!analyzes_flow_adjusted_returns_with_tail_risk()) {
        std::cerr << "portfolio return and tail-risk pipeline failed\n";
        return 7;
    }
    if (!analyzes_all_default_run_metrics_without_trades()) {
        std::cerr << "combined run-performance analysis did not complete\n";
        return 8;
    }
    if (!analyzes_trade_and_portfolio_metrics_end_to_end()) {
        std::cerr << "trade and portfolio metrics did not compose end-to-end\n";
        return 9;
    }
    return 0;
} catch (...) {
    return 99;
}
