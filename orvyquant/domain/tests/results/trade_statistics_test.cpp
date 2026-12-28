#include "orvyquant/domain/headers/results/trade_statistics.hpp"
#include "orvyquant/concepts/headers/concepts.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;

    constexpr auto usd = static_cast<CurrencyId>(1);
    constexpr auto eur = static_cast<CurrencyId>(2);
    constexpr auto instrument = InstrumentId{7};

    static_assert(TradeStatisticsPolicy<DefaultTradeStatisticsPolicy>);

    struct CycleInput {
        std::uint64_t id{};
        std::uint64_t sequence{};
        std::int64_t gross{};
        std::int64_t costs{};
        std::int64_t opened_at{};
        std::int64_t closed_at{};
        CurrencyId currency{usd};
    };

    TradeNetCycleOutcome cycle(const CycleInput input) {
        const auto gross_result = Money::from_scaled_units(input.currency, input.gross, 2);
        const auto costs_result = Money::from_scaled_units(input.currency, input.costs, 2);
        if (!gross_result.has_value() || !costs_result.has_value()) {
            throw std::logic_error("trade-cycle money fixture is out of range");
        }
        const auto gross_amount = gross_result.value();
        const auto cost_amount = costs_result.value();
        const auto net_result = gross_amount.checked_subtract(cost_amount);
        if (!net_result.has_value()) {
            throw std::logic_error("trade-cycle net fixture is out of range");
        }
        const auto net_amount = net_result.value();
        return {.cycle_id = input.id,
                .instrument_id = instrument,
                .state = TradeOutcomeState::Closed,
                .closed_sequence = input.sequence,
                .opened_at = MarketTimestamp{std::chrono::nanoseconds{input.opened_at}},
                .closed_at = MarketTimestamp{std::chrono::nanoseconds{input.closed_at}},
                .realization_complete = true,
                .realization_model = {.name = "cash-asset-fifo", .version = "1"},
                .currency_components = {{.currency_id = input.currency,
                                         .gross_realized = gross_amount,
                                         .signed_costs = cost_amount,
                                         .net_realized = net_amount}},
                .diagnostics = {}};
    }

    TradeNetOutcomeSeries series_with(std::vector<TradeNetCycleOutcome> cycles) {
        return {.cost_policy = {.name = "execution-quantity", .version = "1"},
                .closed_cycles = std::move(cycles),
                .open_cycles = {},
                .unallocated_costs = {},
                .diagnostics = {}};
    }

    /** @brief Counts include break-even trades and use net outcomes after costs. */
    bool computes_payoff_streak_and_holding_metrics() {
        auto input = series_with({cycle({.id = 1, .sequence = 1, .gross = 10'000,
                                         .costs = 100, .opened_at = 0, .closed_at = 10}),
                                  cycle({.id = 2, .sequence = 2, .gross = -5'000,
                                         .costs = 100, .opened_at = 10, .closed_at = 30}),
                                  cycle({.id = 3, .sequence = 3, .gross = 100,
                                         .costs = 100, .opened_at = 30, .closed_at = 60})});
        if (!input.is_consistent()) {
            std::cerr << "constructed net outcome series is inconsistent\n";
            return false;
        }
        for (const auto &trade : input.closed_cycles) {
            if (!trade.is_consistent()) {
                std::cerr << "constructed trade cycle is inconsistent: " << trade.cycle_id << "\n";
                return false;
            }
        }
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(input);
        if (!result) {
            std::cerr << "statistics calculation error: "
                      << static_cast<unsigned>(result.error()) << "\n";
            return false;
        }
        if (result.value().by_currency.size() != 1 || !result.value().is_consistent()) {
            std::cerr << "statistics report consistency failed: currencies="
                      << result.value().by_currency.size() << " consistent="
                      << result.value().is_consistent() << "\n";
            return false;
        }
        const auto &metrics = result.value().by_currency.at(0);
        if (!metrics.counts.value.has_value() || !metrics.win_rate.value.has_value() ||
            !metrics.net_profit.value.has_value() || !metrics.gross_profit.value.has_value() ||
            !metrics.gross_loss.value.has_value() || !metrics.profit_factor.value.has_value() ||
            !metrics.expectancy.value.has_value() || !metrics.average_win.value.has_value() ||
            !metrics.average_loss.value.has_value() || !metrics.streaks.value.has_value() ||
            !metrics.holding_duration.value.has_value()) {
            return false;
        }
        const auto &counts = metrics.counts.value.value();
        const auto &streaks = metrics.streaks.value.value();
        const auto &duration = metrics.holding_duration.value.value();
        return metrics.counts.is_valid() && counts.closed_cycles == 3 &&
               counts.winners == 1 && counts.losers == 1 && counts.break_even == 1 &&
               metrics.win_rate.is_valid() &&
               std::abs(metrics.win_rate.value.value() - (1.0 / 3.0)) < 1e-12 &&
               metrics.net_profit.value.value().scaled_units() == 4'800 &&
               metrics.gross_profit.value.value().scaled_units() == 9'900 &&
               metrics.gross_loss.value.value().scaled_units() == -5'100 &&
               metrics.profit_factor.is_valid() &&
               std::abs(metrics.profit_factor.value.value() - (99.0 / 51.0)) < 1e-12 &&
               metrics.expectancy.value.value().scaled_units() == 1'600 &&
               metrics.average_win.value.value().scaled_units() == 9'900 &&
               metrics.average_loss.value.value().scaled_units() == -5'100 &&
               streaks.maximum_wins == 1 && streaks.maximum_losses == 1 &&
               streaks.current_wins == 0 && streaks.current_losses == 0 &&
               duration.measured_cycles == 3 && duration.total.count() == 60 &&
               duration.average.count() == 20;
    }

    /** @brief Streak maxima span adjacent wins/losses and break-even resets both runs. */
    bool tracks_consecutive_wins_losses_and_break_even_resets() {
        const auto input = series_with({cycle({.id = 1, .sequence = 1, .gross = 200,
                                               .opened_at = 0, .closed_at = 1}),
                                        cycle({.id = 2, .sequence = 2, .gross = 300,
                                               .opened_at = 1, .closed_at = 2}),
                                        cycle({.id = 3, .sequence = 3, .gross = -100,
                                               .opened_at = 2, .closed_at = 3}),
                                        cycle({.id = 4, .sequence = 4, .gross = -200,
                                               .opened_at = 3, .closed_at = 4}),
                                        cycle({.id = 5, .sequence = 5, .gross = 100, .costs = 100,
                                               .opened_at = 4, .closed_at = 5}),
                                        cycle({.id = 6, .sequence = 6, .gross = 400,
                                               .opened_at = 5, .closed_at = 6})});
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(input);
        if (!result || result.value().by_currency.size() != 1) {
            return false;
        }
        const auto &streaks = result.value().by_currency.at(0).streaks;
        if (!streaks.value.has_value()) {
            return false;
        }
        return streaks.is_valid() && streaks.value.value().maximum_wins == 2 &&
               streaks.value.value().maximum_losses == 2 &&
               streaks.value.value().current_wins == 1 &&
               streaks.value.value().current_losses == 0;
    }

    /** @brief A missing loss denominator is not rendered as an infinite profit factor. */
    bool marks_profit_factor_not_applicable_without_losses() {
        const auto input = series_with({cycle({.id = 1, .sequence = 1, .gross = 100,
                                               .opened_at = 0, .closed_at = 1}),
                                        cycle({.id = 2, .sequence = 2, .gross = 200,
                                               .opened_at = 1, .closed_at = 2})});
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::TowardZero}.calculate(input);
        return result && result.value().by_currency.size() == 1 &&
               result.value().by_currency.at(0).profit_factor.status == MetricStatus::NotApplicable &&
               !result.value().by_currency.at(0).profit_factor.value &&
               result.value().by_currency.at(0).average_loss.status == MetricStatus::NotApplicable;
    }

    /** @brief Profit factor compares monetary values after honoring differing decimal scales. */
    bool normalizes_profit_factor_money_scales() {
        auto winning_cycle = cycle({.id = 1, .sequence = 1, .gross = 100,
                                    .opened_at = 0, .closed_at = 1});
        auto losing_cycle = cycle({.id = 2, .sequence = 2, .gross = -100,
                                   .opened_at = 1, .closed_at = 2});
        const auto zero_units = Money::from_scaled_units(usd, 0, 0);
        const auto one_unit = Money::from_scaled_units(usd, 1, 0);
        const auto negative_one_unit = Money::from_scaled_units(usd, -1, 0);
        if (!zero_units || !one_unit || !negative_one_unit) {
            return false;
        }
        losing_cycle.currency_components.at(0) = TradeCurrencyOutcome{
                .currency_id = usd,
                .gross_realized = zero_units.value(),
                .signed_costs = one_unit.value(),
                .net_realized = negative_one_unit.value()};
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(
                series_with({std::move(winning_cycle), std::move(losing_cycle)}));
        if (!result || result.value().by_currency.size() != 1) {
            return false;
        }
        const auto &profit_factor = result.value().by_currency.at(0).profit_factor;
        if (!profit_factor.is_valid() || !profit_factor.value.has_value()) {
            return false;
        }
        return std::abs(profit_factor.value.value() - 1.0) < 1e-12;
    }

    /** @brief Multi-currency cycles remain incomplete instead of being summed without FX. */
    bool does_not_combine_currencies() {
        auto mixed = cycle({.id = 1, .sequence = 1, .gross = 10'000,
                            .opened_at = 0, .closed_at = 10});
        const auto eur_amount = Money::from_scaled_units(eur, -2'000, 2);
        const auto eur_costs = Money::from_scaled_units(eur, 0, 2);
        if (!eur_amount.has_value() || !eur_costs.has_value()) {
            return false;
        }
        const auto eur_value = eur_amount.value();
        mixed.currency_components.push_back({.currency_id = eur,
                                             .gross_realized = eur_value,
                                             .signed_costs = eur_costs.value(),
                                             .net_realized = eur_value});
        std::ranges::sort(mixed.currency_components, {}, &TradeCurrencyOutcome::currency_id);
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(
                series_with({std::move(mixed)}));
        return result && result.value().by_currency.size() == 2 &&
               std::ranges::all_of(result.value().by_currency, [](const auto &entry) {
                   return entry.counts.status == MetricStatus::Incomplete &&
                          entry.counts.value.has_value() &&
                          entry.counts.value.value().closed_cycles == 1 &&
                          entry.counts.value.value().complete_cycles == 0 &&
                          entry.win_rate.status == MetricStatus::Incomplete &&
                          !entry.win_rate.value;
               });
    }

    /** @brief Unknown trade realization breaks the streak and marks payoff inputs incomplete. */
    bool marks_incomplete_realization() {
        auto unknown = cycle({.id = 2, .sequence = 2, .gross = 900,
                              .opened_at = 1, .closed_at = 2});
        unknown.realization_complete = false;
        unknown.realization_model = {};
        const auto input = series_with({cycle({.id = 1, .sequence = 1, .gross = 100,
                                               .opened_at = 0, .closed_at = 1}),
                                        std::move(unknown),
                                        cycle({.id = 3, .sequence = 3, .gross = 100,
                                               .opened_at = 2, .closed_at = 3})});
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(input);
        if (!result || result.value().by_currency.size() != 1) {
            return false;
        }
        const auto &metrics = result.value().by_currency.at(0);
        if (!metrics.counts.value.has_value() || !metrics.streaks.value.has_value()) {
            return false;
        }
        return metrics.counts.status == MetricStatus::Incomplete &&
               metrics.counts.value.value().incomplete_cycles == 1 &&
               metrics.win_rate.status == MetricStatus::Incomplete &&
               metrics.streaks.value.value().maximum_wins == 1 &&
               metrics.streaks.value.value().current_wins == 1 &&
               metrics.holding_duration.status == MetricStatus::Valid;
    }

    /** @brief No closed cycles carry an explicit diagnostic instead of synthetic zero metrics. */
    bool reports_no_closed_cycles() {
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(
                series_with({}));
        return result && result.value().by_currency.empty() &&
               !result.value().diagnostics.empty() &&
               result.value().diagnostics.at(0).code == "no-completed-trade-cycles";
    }

    /** @brief Checked currency accumulation rejects an unrepresentable net total. */
    bool rejects_checked_total_overflow() {
        auto maximum = cycle({.id = 1, .sequence = 1,
                              .gross = std::numeric_limits<std::int64_t>::max(),
                              .opened_at = 0, .closed_at = 1});
        auto one = cycle({.id = 2, .sequence = 2, .gross = 1,
                          .opened_at = 1, .closed_at = 2});
        const auto result = DefaultTradeStatisticsPolicy{RoundingMode::HalfEven}.calculate(
                series_with({std::move(maximum), std::move(one)}));
        return !result && result.error() == TradeStatisticsError::ArithmeticOutOfRange;
    }

} // namespace

int main() try {
    if (!computes_payoff_streak_and_holding_metrics()) {
        std::cerr << "payoff, streak, or duration metrics are incorrect\n";
        return 1;
    }
    if (!tracks_consecutive_wins_losses_and_break_even_resets()) {
        std::cerr << "consecutive win/loss counts or break-even reset behavior is incorrect\n";
        return 2;
    }
    if (!marks_profit_factor_not_applicable_without_losses()) {
        std::cerr << "profit factor without a loss denominator was not marked inapplicable\n";
        return 3;
    }
    if (!normalizes_profit_factor_money_scales()) {
        std::cerr << "profit factor did not normalize different money scales\n";
        return 4;
    }
    if (!does_not_combine_currencies()) {
        std::cerr << "multi-currency trade outcomes were combined or misreported\n";
        return 5;
    }
    if (!marks_incomplete_realization()) {
        std::cerr << "incomplete realization was not visible in statistics\n";
        return 6;
    }
    if (!reports_no_closed_cycles()) {
        std::cerr << "empty completed-trade input was not diagnosed\n";
        return 7;
    }
    if (!rejects_checked_total_overflow()) {
        std::cerr << "unrepresentable trade totals were not rejected\n";
        return 7;
    }
    return 0;
} catch (...) {
    return 99;
}
