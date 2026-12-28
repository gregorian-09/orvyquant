#ifndef ORVYQUANT_DOMAIN_TRADE_STATISTICS_HPP
#define ORVYQUANT_DOMAIN_TRADE_STATISTICS_HPP

#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/results/trade_net_outcome.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Counts for completed cycles in one source currency.
    struct TradeMetricCounts {
        std::size_t closed_cycles{};     ///< Closed cycles with one source-currency component.
        std::size_t complete_cycles{};   ///< Cycles admitted to win/loss calculations.
        std::size_t incomplete_cycles{}; ///< Single-currency cycles excluded for incomplete realization.
        std::size_t winners{};           ///< Complete cycles with positive net realized P&L.
        std::size_t losers{};            ///< Complete cycles with negative net realized P&L.
        std::size_t break_even{};        ///< Complete cycles with zero net realized P&L.
        std::size_t unallocated_costs{}; ///< Run costs that did not map to a cycle.
    };

    /// Current and maximum completed-trade streak counts.
    struct TradeStreakSummary {
        std::size_t current_wins{};
        std::size_t maximum_wins{};
        std::size_t current_losses{};
        std::size_t maximum_losses{};
    };

    /// Holding duration facts for cycles with captured opening and closing times.
    struct TradeHoldingDurationSummary {
        std::size_t measured_cycles{};
        std::chrono::nanoseconds total{};
        std::chrono::nanoseconds average{};
    };

    /// Independently-statused built-in trade metrics for one source currency.
    struct TradeStatisticsByCurrency {
        CurrencyId currency_id{}; ///< Currency used by every monetary value.
        MetricResult<TradeMetricCounts> counts;
        MetricResult<double> win_rate;
        MetricResult<Money> net_profit;
        MetricResult<Money> gross_profit;
        MetricResult<Money> gross_loss;
        MetricResult<double> profit_factor;
        MetricResult<Money> expectancy;
        MetricResult<Money> average_win;
        MetricResult<Money> average_loss;
        MetricResult<TradeStreakSummary> streaks;
        MetricResult<TradeHoldingDurationSummary> holding_duration;
    };

    /// Trade statistics with open-cycle and cross-currency limitations retained.
    struct TradeStatisticsReport {
        std::vector<TradeStatisticsByCurrency> by_currency; ///< Sorted source-currency results.
        std::size_t open_cycle_count{};                     ///< Open exposures excluded from completed-trade counts.
        std::vector<MetricDiagnostic> diagnostics;          ///< Reasons some cycles were not eligible.

        /// Checks currency ordering and metadata for every metric result.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (!std::ranges::is_sorted(by_currency, {}, &TradeStatisticsByCurrency::currency_id)) {
                return false;
            }
            for (std::size_t index = 0; index < by_currency.size(); ++index) {
                const auto &entry = by_currency.at(index);
                if ((index > 0 && by_currency.at(index - 1).currency_id == entry.currency_id) ||
                    !count_metric_valid(entry.currency_id, entry.counts) ||
                    !ratio_metric_valid(entry.currency_id, entry.win_rate) ||
                    !currency_metric_valid(entry.currency_id, entry.net_profit) ||
                    !currency_metric_valid(entry.currency_id, entry.gross_profit) ||
                    !currency_metric_valid(entry.currency_id, entry.gross_loss) ||
                    !ratio_metric_valid(entry.currency_id, entry.profit_factor) ||
                    !currency_metric_valid(entry.currency_id, entry.expectancy) ||
                    !currency_metric_valid(entry.currency_id, entry.average_win) ||
                    !currency_metric_valid(entry.currency_id, entry.average_loss) ||
                    !custom_metric_valid(entry.currency_id, entry.streaks) ||
                    !custom_metric_valid(entry.currency_id, entry.holding_duration)) {
                    return false;
                }
            }
            return true;
        }

    private:
        template <typename Value>
        [[nodiscard]] static bool metadata_valid(const CurrencyId currency,
                                                 const MetricResult<Value> &metric) noexcept {
            return !metric.identity.name.empty() && !metric.identity.version.empty() &&
                   metric.unit.is_valid() && metric.scope.kind == MetricScopeKind::Currency &&
                   metric.scope.currency_id == currency && !metric.scope.instrument_id &&
                   metric.scope.label.empty() &&
                   (metric.status != MetricStatus::Valid || metric.value.has_value());
        }

        template <typename Value>
        [[nodiscard]] static bool currency_metric_valid(const CurrencyId currency,
                                                        const MetricResult<Value> &metric) noexcept {
            return metadata_valid(currency, metric) && metric.unit.kind == MetricUnitKind::Currency &&
                   metric.unit.currency == currency;
        }

        [[nodiscard]] static bool count_metric_valid(
                const CurrencyId currency, const MetricResult<TradeMetricCounts> &metric) noexcept {
            return metadata_valid(currency, metric) && metric.unit.kind == MetricUnitKind::Count &&
                   !metric.unit.currency;
        }

        [[nodiscard]] static bool ratio_metric_valid(const CurrencyId currency,
                                                     const MetricResult<double> &metric) noexcept {
            return metadata_valid(currency, metric) && metric.unit.kind == MetricUnitKind::Ratio &&
                   !metric.unit.currency;
        }

        template <typename Value>
        [[nodiscard]] static bool custom_metric_valid(const CurrencyId currency,
                                                      const MetricResult<Value> &metric) noexcept {
            return metadata_valid(currency, metric) &&
                   (metric.unit.kind == MetricUnitKind::Custom ||
                    metric.unit.kind == MetricUnitKind::Duration) &&
                   !metric.unit.currency;
        }
    };

    /// Invalid outcome data or checked monetary/time calculation failures.
    enum class TradeStatisticsError : std::uint8_t {
        InvalidNetOutcomes,   ///< Net outcome series violates its contract.
        ArithmeticOutOfRange, ///< A checked sum, average, or duration cannot be represented.
        InvalidRoundingMode,  ///< Average-money rounding value is not recognized.
    };

    namespace trade_statistics_detail {

        struct CurrencyCycles {
            std::vector<const TradeNetCycleOutcome *> cycles;
            std::vector<std::uint64_t> uncertain_sequences;
        };

        [[nodiscard]] inline bool valid_rounding(const RoundingMode rounding) noexcept {
            return rounding == RoundingMode::TowardZero || rounding == RoundingMode::AwayFromZero ||
                   rounding == RoundingMode::HalfUp || rounding == RoundingMode::HalfEven;
        }

        template <typename Value>
        [[nodiscard]] MetricResult<Value> metric(
                const std::string &name, const MetricUnit &unit, const CurrencyId currency,
                const MetricStatus status, std::optional<Value> value,
                const std::vector<MetricDiagnostic> &diagnostics = {}) {
            return MetricResult<Value>{.identity = {.name = name, .version = "1"},
                                       .unit = unit,
                                       .scope = {.kind = MetricScopeKind::Currency,
                                                 .instrument_id = std::nullopt,
                                                 .currency_id = currency,
                                                 .label = {}},
                                       .status = status,
                                       .value = std::move(value),
                                       .parameters = {},
                                       .diagnostics = diagnostics};
        }

        [[nodiscard]] inline MetricUnit count_unit() noexcept {
            return {.kind = MetricUnitKind::Count, .currency = std::nullopt, .label = {}};
        }

        [[nodiscard]] inline MetricUnit ratio_unit() noexcept {
            return {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = {}};
        }

        [[nodiscard]] inline MetricUnit money_unit(const CurrencyId currency) noexcept {
            return {.kind = MetricUnitKind::Currency, .currency = currency, .label = {}};
        }

        template <typename Value>
        inline void add_diagnostic(MetricResult<Value> &metric,
                                   const std::string &code,
                                   const std::string &message) {
            metric.diagnostics.push_back({.code = code, .message = message});
        }

        [[nodiscard]] inline std::optional<Money> add_money(const Money left,
                                                            const Money right) noexcept {
            if (left.currency_id() != right.currency_id()) {
                return std::nullopt;
            }
            const auto scale = static_cast<std::uint8_t>(
                    std::max(left.decimal_places(), right.decimal_places()));
            const auto left_rescaled = trade_net_detail::rescale(left, scale);
            const auto right_rescaled = trade_net_detail::rescale(right, scale);
            return left_rescaled && right_rescaled
                           ? left_rescaled->checked_add(*right_rescaled)
                           : std::nullopt;
        }

        [[nodiscard]] inline std::optional<double> profit_factor_ratio(
                const Money winning, const Money losing) noexcept {
            if (winning.currency_id() != losing.currency_id() || winning.scaled_units() < 0 ||
                losing.scaled_units() >= 0) {
                return std::nullopt;
            }
            const auto common_scale = std::max(winning.decimal_places(), losing.decimal_places());
            const auto at_common_scale = [common_scale](const Money amount) {
                auto scale_factor = 1.0L;
                for (auto scale = amount.decimal_places(); scale < common_scale; ++scale) {
                    scale_factor *= 10.0L;
                }
                return static_cast<long double>(amount.scaled_units()) * scale_factor;
            };
            const auto winning_units = at_common_scale(winning);
            const auto losing_units = std::abs(at_common_scale(losing));
            const auto ratio = winning_units / losing_units;
            const auto result = static_cast<double>(ratio);
            return std::isfinite(ratio) && std::isfinite(result) ? std::optional{result} : std::nullopt;
        }

        [[nodiscard]] inline std::optional<std::chrono::nanoseconds> holding_time(
                const TradeNetCycleOutcome &cycle) noexcept {
            if (!cycle.opened_at || !cycle.closed_at) {
                return std::nullopt;
            }
            const auto start = cycle.opened_at->time_since_epoch().count();
            const auto finish = cycle.closed_at->time_since_epoch().count();
            if (finish < start ||
                (start < 0 && finish > std::numeric_limits<std::int64_t>::max() + start)) {
                return std::nullopt;
            }
            return std::chrono::nanoseconds{finish - start};
        }

        [[nodiscard]] inline std::optional<Money> average(const Money total,
                                                          const std::size_t count,
                                                          const RoundingMode rounding) noexcept {
            if (count == 0 ||
                count > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
                return std::nullopt;
            }
            const auto units = checked_amount_for_ratio(
                    total.scaled_units(), std::uint64_t{1}, static_cast<std::uint64_t>(count),
                    false, rounding);
            return units ? Money::from_scaled_units(total.currency_id(), *units,
                                                    total.decimal_places())
                         : std::nullopt;
        }

        inline void add_parameters(MetricResult<double> &win_rate,
                                   MetricResult<double> &profit_factor,
                                   MetricResult<Money> &expectancy,
                                   const RoundingMode rounding) {
            const char *rounding_name = "half-even";
            switch (rounding) {
                case RoundingMode::TowardZero:
                    rounding_name = "toward-zero";
                    break;
                case RoundingMode::AwayFromZero:
                    rounding_name = "away-from-zero";
                    break;
                case RoundingMode::HalfUp:
                    rounding_name = "half-up";
                    break;
                case RoundingMode::HalfEven:
                    break;
            }
            const char *const parameter_rounding_name = rounding_name;
            win_rate.parameters = {
                    {.name = "denominator", .value = "all-complete-closed-cycles-including-break-even"},
                    {.name = "currency-treatment", .value = "single-source-currency-only"}};
            profit_factor.parameters = {
                    {.name = "numerator", .value = "positive-net-cycle-outcomes"},
                    {.name = "denominator", .value = "absolute-negative-net-cycle-outcomes"}};
            expectancy.parameters = {
                    {.name = "formula", .value = "sum-net-pnl-divided-by-complete-closed-cycles"},
                    {.name = "rounding", .value = parameter_rounding_name}};
        }

    } // namespace trade_statistics_detail

    /// Deterministic built-in metrics over complete, single-source-currency closed cycles.
    class DefaultTradeStatisticsPolicy {
    public:
        /// Selects the explicit rounding used by currency-valued per-trade averages.
        explicit constexpr DefaultTradeStatisticsPolicy(const RoundingMode average_rounding) noexcept
            : average_rounding_{average_rounding} {}

        /**
         * @brief Calculates currency-scoped trade metrics without combining currencies.
         * @param outcomes Net cycle results with realization and cost provenance.
         * @return Per-currency counts, payoff metrics, streaks, and holding times.
         *
         * A cycle with multiple source currencies is excluded from win/loss
         * statistics and makes the report incomplete. A caller that wants
         * portfolio-currency trade statistics must provide point-in-time
         * conversion evidence through another policy.
         * @throws std::bad_alloc If currency buckets or metric diagnostics need storage.
         */
        [[nodiscard]] Result<TradeStatisticsReport, TradeStatisticsError> calculate(
                const TradeNetOutcomeSeries &outcomes) const {
            using Outcome = Result<TradeStatisticsReport, TradeStatisticsError>;
            if (!outcomes.is_consistent()) {
                return Outcome::failure(TradeStatisticsError::InvalidNetOutcomes);
            }
            if (!trade_statistics_detail::valid_rounding(average_rounding_)) {
                return Outcome::failure(TradeStatisticsError::InvalidRoundingMode);
            }

            auto grouped = std::map<CurrencyId, trade_statistics_detail::CurrencyCycles>{};
            auto report = TradeStatisticsReport{.by_currency = {},
                                                .open_cycle_count = outcomes.open_cycles.size(),
                                                .diagnostics = outcomes.diagnostics};
            if (outcomes.closed_cycles.empty()) {
                report.diagnostics.push_back({.code = "no-completed-trade-cycles",
                                              .message = "No closed position cycle is available for win/loss statistics."});
            }
            auto unscoped_sequences = std::vector<std::uint64_t>{};
            for (const auto &cycle : outcomes.closed_cycles) {
                if (cycle.currency_components.size() != 1) {
                    report.diagnostics.push_back({.code = cycle.currency_components.empty()
                                                                  ? "closed-cycle-has-no-currency-outcome"
                                                                  : "multi-currency-cycle-needs-conversion",
                                                  .message = "The cycle was preserved but not combined into currency-scoped trade statistics."});
                    for (const auto &component : cycle.currency_components) {
                        auto &bucket = grouped.try_emplace(component.currency_id).first->second;
                        bucket.uncertain_sequences.push_back(cycle.closed_sequence.value_or(0));
                    }
                    if (cycle.currency_components.empty()) {
                        unscoped_sequences.push_back(cycle.closed_sequence.value_or(0));
                    }
                    continue;
                }
                const auto &component = cycle.currency_components.front();
                auto &bucket = grouped.try_emplace(component.currency_id).first->second;
                bucket.cycles.push_back(std::addressof(cycle));
            }
            for (auto &[currency, bucket] : grouped) {
                static_cast<void>(currency);
                bucket.uncertain_sequences.insert(bucket.uncertain_sequences.end(),
                                                  unscoped_sequences.begin(),
                                                  unscoped_sequences.end());
            }

            for (auto &[currency, bucket] : grouped) {
                auto entry = calculate_currency(currency, bucket, outcomes.unallocated_costs.size());
                if (!entry) {
                    return Outcome::failure(entry.error());
                }
                report.by_currency.push_back(std::move(entry).value());
            }
            if (!report.is_consistent()) {
                return Outcome::failure(TradeStatisticsError::InvalidNetOutcomes);
            }
            return Outcome::success(std::move(report));
        }

    private:
        [[nodiscard]] Result<TradeStatisticsByCurrency, TradeStatisticsError> calculate_currency(
                const CurrencyId currency, trade_statistics_detail::CurrencyCycles &bucket,
                const std::size_t unallocated_costs) const {
            using Outcome = Result<TradeStatisticsByCurrency, TradeStatisticsError>;
            std::ranges::sort(bucket.cycles, [](const TradeNetCycleOutcome *left,
                                                const TradeNetCycleOutcome *right) {
                return left->closed_sequence.value_or(0) < right->closed_sequence.value_or(0);
            });
            std::ranges::sort(bucket.uncertain_sequences);
            if (bucket.uncertain_sequences.size() >
                std::numeric_limits<std::size_t>::max() - bucket.cycles.size()) {
                return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
            }
            auto counts = TradeMetricCounts{.closed_cycles = bucket.cycles.size() +
                                                             bucket.uncertain_sequences.size(),
                                            .complete_cycles = 0,
                                            .incomplete_cycles = bucket.uncertain_sequences.size(),
                                            .winners = 0,
                                            .losers = 0,
                                            .break_even = 0,
                                            .unallocated_costs = unallocated_costs};
            auto total = Money::from_scaled_units(currency, std::int64_t{0}, 0);
            auto winning = Money::from_scaled_units(currency, std::int64_t{0}, 0);
            auto losing = Money::from_scaled_units(currency, std::int64_t{0}, 0);
            auto winning_streak = std::size_t{};
            auto losing_streak = std::size_t{};
            auto streaks = TradeStreakSummary{};
            auto duration_total = std::chrono::nanoseconds{};
            auto duration_count = std::size_t{};
            auto invalid_duration = false;
            auto uncertain_index = std::size_t{};
            if (!total || !winning || !losing) {
                return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
            }

            for (const auto *cycle : bucket.cycles) {
                const auto sequence = cycle->closed_sequence.value_or(0);
                while (uncertain_index < bucket.uncertain_sequences.size() &&
                       bucket.uncertain_sequences.at(uncertain_index) <= sequence) {
                    winning_streak = 0;
                    losing_streak = 0;
                    ++uncertain_index;
                }
                const auto duration = trade_statistics_detail::holding_time(*cycle);
                if (!duration ||
                    duration->count() >
                            std::numeric_limits<std::int64_t>::max() - duration_total.count()) {
                    invalid_duration = true;
                } else if (!invalid_duration) {
                    duration_total += *duration;
                    ++duration_count;
                }
                if (!cycle->realization_complete) {
                    ++counts.incomplete_cycles;
                    winning_streak = 0;
                    losing_streak = 0;
                    continue;
                }
                const auto &net = cycle->currency_components.front().net_realized;
                const auto next_total = trade_statistics_detail::add_money(*total, net);
                if (!next_total) {
                    return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
                }
                total = next_total;
                ++counts.complete_cycles;
                if (net.scaled_units() > 0) {
                    const auto next = trade_statistics_detail::add_money(*winning, net);
                    if (!next) {
                        return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
                    }
                    winning = next;
                    ++counts.winners;
                    ++winning_streak;
                    losing_streak = 0;
                    streaks.maximum_wins = std::max(streaks.maximum_wins, winning_streak);
                } else if (net.scaled_units() < 0) {
                    const auto next = trade_statistics_detail::add_money(*losing, net);
                    if (!next) {
                        return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
                    }
                    losing = next;
                    ++counts.losers;
                    ++losing_streak;
                    winning_streak = 0;
                    streaks.maximum_losses = std::max(streaks.maximum_losses, losing_streak);
                } else {
                    ++counts.break_even;
                    winning_streak = 0;
                    losing_streak = 0;
                }
            }
            while (uncertain_index < bucket.uncertain_sequences.size()) {
                winning_streak = 0;
                losing_streak = 0;
                ++uncertain_index;
            }
            streaks.current_wins = winning_streak;
            streaks.current_losses = losing_streak;
            const bool incomplete = counts.incomplete_cycles != 0;
            const auto metric_status = incomplete ? MetricStatus::Incomplete : MetricStatus::Valid;
            const auto no_trade_status = incomplete ? MetricStatus::Incomplete
                                                    : MetricStatus::InsufficientInput;
            const auto no_group_status = incomplete ? MetricStatus::Incomplete
                                                    : MetricStatus::NotApplicable;
            auto profit_factor_status = no_trade_status;
            if (counts.complete_cycles != 0) {
                profit_factor_status = losing->scaled_units() == 0 ? no_group_status : metric_status;
            }
            auto profit_factor_value = std::optional<double>{};
            if (counts.complete_cycles != 0 && losing->scaled_units() != 0) {
                profit_factor_value = trade_statistics_detail::profit_factor_ratio(*winning, *losing);
                if (!profit_factor_value) {
                    return Outcome::failure(TradeStatisticsError::ArithmeticOutOfRange);
                }
            }
            const auto duration_count_fits = duration_count <=
                                             static_cast<std::size_t>(
                                                     std::numeric_limits<std::int64_t>::max());
            const auto duration_incomplete = invalid_duration ||
                                             !duration_count_fits ||
                                             duration_count < counts.closed_cycles;
            const auto note_incomplete = [&](auto &metric) {
                if (incomplete) {
                    trade_statistics_detail::add_diagnostic(
                            metric, "incomplete-trade-outcomes-excluded",
                            "Some closed cycles were excluded because realization or currency data is incomplete.");
                }
                if (unallocated_costs != 0) {
                    trade_statistics_detail::add_diagnostic(
                            metric, "unallocated-run-costs",
                            "Some committed costs remain outside completed trade outcomes.");
                }
            };
            auto entry = TradeStatisticsByCurrency{
                    .currency_id = currency,
                    .counts = trade_statistics_detail::metric<TradeMetricCounts>(
                            "trade.counts", trade_statistics_detail::count_unit(), currency,
                            metric_status, std::optional{counts}),
                    .win_rate = trade_statistics_detail::metric<double>(
                            "trade.win_rate", trade_statistics_detail::ratio_unit(), currency,
                            counts.complete_cycles == 0 ? no_trade_status : metric_status,
                            counts.complete_cycles == 0
                                    ? std::nullopt
                                    : std::optional{static_cast<double>(counts.winners) /
                                                    static_cast<double>(counts.complete_cycles)}),
                    .net_profit = trade_statistics_detail::metric<Money>(
                            "trade.net_profit", trade_statistics_detail::money_unit(currency), currency,
                            counts.complete_cycles == 0 ? no_trade_status : metric_status,
                            counts.complete_cycles == 0 ? std::nullopt : total),
                    .gross_profit = trade_statistics_detail::metric<Money>(
                            "trade.gross_profit", trade_statistics_detail::money_unit(currency), currency,
                            counts.complete_cycles == 0 ? no_trade_status : metric_status,
                            counts.complete_cycles == 0 ? std::nullopt : winning),
                    .gross_loss = trade_statistics_detail::metric<Money>(
                            "trade.gross_loss", trade_statistics_detail::money_unit(currency), currency,
                            counts.complete_cycles == 0 ? no_trade_status : metric_status,
                            counts.complete_cycles == 0 ? std::nullopt : losing),
                    .profit_factor = trade_statistics_detail::metric<double>(
                            "trade.profit_factor", trade_statistics_detail::ratio_unit(), currency,
                            profit_factor_status, profit_factor_value),
                    .expectancy = trade_statistics_detail::metric<Money>(
                            "trade.expectancy", trade_statistics_detail::money_unit(currency), currency,
                            counts.complete_cycles == 0 ? no_trade_status : metric_status,
                            counts.complete_cycles == 0
                                    ? std::nullopt
                                    : trade_statistics_detail::average(*total, counts.complete_cycles,
                                                                       average_rounding_)),
                    .average_win = trade_statistics_detail::metric<Money>(
                            "trade.average_win", trade_statistics_detail::money_unit(currency), currency,
                            counts.winners == 0 ? no_group_status : metric_status,
                            counts.winners == 0
                                    ? std::nullopt
                                    : trade_statistics_detail::average(*winning, counts.winners,
                                                                       average_rounding_)),
                    .average_loss = trade_statistics_detail::metric<Money>(
                            "trade.average_loss", trade_statistics_detail::money_unit(currency), currency,
                            counts.losers == 0 ? no_group_status : metric_status,
                            counts.losers == 0
                                    ? std::nullopt
                                    : trade_statistics_detail::average(*losing, counts.losers,
                                                                       average_rounding_)),
                    .streaks = trade_statistics_detail::metric<TradeStreakSummary>(
                            "trade.streaks", {.kind = MetricUnitKind::Custom, .currency = std::nullopt, .label = "completed-trade-streak-counts"},
                            currency, metric_status, std::optional{streaks}),
                    .holding_duration = trade_statistics_detail::metric<TradeHoldingDurationSummary>(
                            "trade.holding_duration", {.kind = MetricUnitKind::Duration, .currency = std::nullopt, .label = "nanoseconds"},
                            currency,
                            duration_incomplete ? MetricStatus::Incomplete : MetricStatus::Valid,
                            duration_count == 0 || invalid_duration || !duration_count_fits
                                    ? std::nullopt
                                    : std::optional{TradeHoldingDurationSummary{
                                              .measured_cycles = duration_count,
                                              .total = duration_total,
                                              .average = std::chrono::nanoseconds{
                                                      duration_total.count() /
                                                      static_cast<std::int64_t>(duration_count)}}})};
            note_incomplete(entry.counts);
            note_incomplete(entry.win_rate);
            note_incomplete(entry.net_profit);
            note_incomplete(entry.gross_profit);
            note_incomplete(entry.gross_loss);
            note_incomplete(entry.profit_factor);
            note_incomplete(entry.expectancy);
            note_incomplete(entry.average_win);
            note_incomplete(entry.average_loss);
            note_incomplete(entry.streaks);
            trade_statistics_detail::add_parameters(entry.win_rate, entry.profit_factor,
                                                    entry.expectancy, average_rounding_);
            entry.gross_profit.parameters = {
                    {.name = "basis", .value = "positive-net-cycle-outcomes-after-costs"}};
            entry.gross_loss.parameters = {
                    {.name = "basis", .value = "negative-net-cycle-outcomes-after-costs"}};
            entry.average_win.parameters = {
                    {.name = "rounding",
                     .value = entry.expectancy.parameters.at(1).value}};
            entry.average_loss.parameters = {
                    {.name = "rounding",
                     .value = entry.expectancy.parameters.at(1).value}};
            if (invalid_duration) {
                trade_statistics_detail::add_diagnostic(
                        entry.holding_duration, "holding-duration-unavailable",
                        "A cycle duration is missing, reversed, or outside the nanosecond range.");
            }
            return Outcome::success(std::move(entry));
        }

        RoundingMode average_rounding_;
    };

} // namespace orvyquant

#endif
