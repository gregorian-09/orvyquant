#ifndef ORVYQUANT_DOMAIN_TRADE_NET_OUTCOME_HPP
#define ORVYQUANT_DOMAIN_TRADE_NET_OUTCOME_HPP

#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/results/trade_cost_allocation.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Gross realization, signed costs, and net result for one cycle in one source currency.
    struct TradeCurrencyOutcome {
        CurrencyId currency_id{}; ///< Currency shared by each amount.
        Money gross_realized;     ///< Gross realized P&L; zero when no realized amount was supplied.
        Money signed_costs;       ///< Positive charges and negative rebates attributed by policy.
        Money net_realized;       ///< Gross realized P&L minus signed costs.

        /// Checks currency and scale agreement and the exact gross-minus-cost identity.
        [[nodiscard]] bool is_consistent() const noexcept {
            const auto difference = gross_realized.checked_subtract(signed_costs);
            return gross_realized.currency_id() == currency_id &&
                   signed_costs.currency_id() == currency_id &&
                   net_realized.currency_id() == currency_id && difference &&
                   *difference == net_realized;
        }
    };

    /// One cycle's source-currency components, with realization completeness preserved.
    struct TradeNetCycleOutcome {
        std::uint64_t cycle_id{};                              ///< Run-local position-cycle identity.
        InstrumentId instrument_id{};                          ///< Instrument held by the cycle.
        TradeOutcomeState state{TradeOutcomeState::Open};      ///< Completed cycle or open exposure.
        std::optional<std::uint64_t> closed_sequence;          ///< Present only when the cycle closed in the run.
        std::optional<MarketTimestamp> opened_at;              ///< Missing for exposure whose opening predates capture.
        std::optional<MarketTimestamp> closed_at;              ///< Effective time of full closure.
        bool realization_complete{false};                      ///< Whether the family model covered this cycle's realized P&L.
        MetricIdentity realization_model{};                    ///< Family model identity for this cycle's gross allocations.
        std::vector<TradeCurrencyOutcome> currency_components; ///< Sorted source-currency outcomes.
        std::vector<MetricDiagnostic> diagnostics;             ///< Cycle-local realization or currency diagnostics.

        /// Checks state-specific closure fields and sorted, unique currency components.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (cycle_id == 0 ||
                (state != TradeOutcomeState::Closed && state != TradeOutcomeState::Open) ||
                (realization_complete &&
                 (realization_model.name.empty() || realization_model.version.empty())) ||
                !std::ranges::is_sorted(currency_components, {}, &TradeCurrencyOutcome::currency_id) ||
                !std::ranges::all_of(currency_components, &TradeCurrencyOutcome::is_consistent)) {
                return false;
            }
            for (std::size_t index = 1; index < currency_components.size(); ++index) {
                if (currency_components.at(index - 1).currency_id ==
                    currency_components.at(index).currency_id) {
                    return false;
                }
            }
            if (state == TradeOutcomeState::Closed) {
                return closed_sequence.has_value() && closed_at.has_value();
            }
            return !closed_sequence.has_value() && !closed_at.has_value();
        }
    };

    /// Per-cycle source-currency accounting derived without implicit FX conversion.
    struct TradeNetOutcomeSeries {
        MetricIdentity cost_policy{};                        ///< Selected cost-attribution policy.
        std::vector<TradeNetCycleOutcome> closed_cycles;     ///< Source-currency outcomes for completed cycles.
        std::vector<TradeNetCycleOutcome> open_cycles;       ///< Costs and known realization on open exposure.
        std::vector<UnallocatedTradeCost> unallocated_costs; ///< Costs that did not map to a cycle.
        std::vector<MetricDiagnostic> diagnostics;           ///< Series-level source or coverage issues.

        /// Checks policy identity, cycle state, unique IDs, and ordered currency components.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (cost_policy.name.empty() || cost_policy.version.empty() ||
                !std::ranges::all_of(closed_cycles, [](const TradeNetCycleOutcome &cycle) {
                    return cycle.state == TradeOutcomeState::Closed && cycle.is_consistent();
                }) ||
                !std::ranges::all_of(open_cycles, [](const TradeNetCycleOutcome &cycle) {
                    return cycle.state == TradeOutcomeState::Open && cycle.is_consistent();
                }) ||
                !std::ranges::is_sorted(closed_cycles, {}, &TradeNetCycleOutcome::cycle_id) || !std::ranges::is_sorted(open_cycles, {}, &TradeNetCycleOutcome::cycle_id) || std::ranges::adjacent_find(closed_cycles, {}, &TradeNetCycleOutcome::cycle_id) != closed_cycles.end() || std::ranges::adjacent_find(open_cycles, {}, &TradeNetCycleOutcome::cycle_id) != open_cycles.end() || !std::ranges::all_of(unallocated_costs, &UnallocatedTradeCost::is_consistent)) {
                return false;
            }
            auto closed = closed_cycles.begin();
            auto open = open_cycles.begin();
            while (closed != closed_cycles.end() && open != open_cycles.end()) {
                if (closed->cycle_id == open->cycle_id) {
                    return false;
                }
                if (closed->cycle_id < open->cycle_id) {
                    ++closed;
                } else {
                    ++open;
                }
            }
            return true;
        }
    };

    /// Failures while composing source-currency trade economics.
    enum class TradeNetOutcomeError : std::uint8_t {
        InvalidInputs,        ///< Grouping or cost allocation output violates its contract.
        OrphanCost,           ///< A cycle allocation does not identify an open or closed cycle.
        ArithmeticOutOfRange, ///< Rescaling, addition, or net subtraction overflows.
    };

    namespace trade_net_detail {

        struct CurrencyAccumulator {
            std::optional<Money> gross;
            std::optional<Money> costs;
        };

        [[nodiscard]] inline std::optional<Money> rescale(const Money amount,
                                                          const std::uint8_t scale) noexcept {
            if (scale < amount.decimal_places() || scale > Money::max_decimal_places) {
                return std::nullopt;
            }
            const auto delta = static_cast<std::uint8_t>(scale - amount.decimal_places());
            auto factor = std::uint64_t{1};
            for (std::uint8_t place = 0; place < delta; ++place) {
                factor *= 10;
            }
            const auto units = checked_amount_for_ratio(amount.scaled_units(), factor, 1, false,
                                                        RoundingMode::TowardZero);
            return units ? Money::from_scaled_units(amount.currency_id(), *units, scale)
                         : std::nullopt;
        }

        [[nodiscard]] inline bool add_amount(std::optional<Money> &total, const Money amount) noexcept {
            if (!total) {
                total = amount;
                return true;
            }
            if (total->currency_id() != amount.currency_id()) {
                return false;
            }
            const auto common_scale = static_cast<std::uint8_t>(
                    std::max(total->decimal_places(), amount.decimal_places()));
            const auto left = rescale(*total, common_scale);
            const auto right = rescale(amount, common_scale);
            const auto sum = left && right ? left->checked_add(*right) : std::nullopt;
            if (!sum) {
                return false;
            }
            total = *sum;
            return true;
        }

        [[nodiscard]] inline bool add(
                std::map<std::uint64_t, std::map<CurrencyId, CurrencyAccumulator>> &amounts,
                const std::uint64_t cycle_id, const CurrencyId currency,
                const Money amount, const bool is_cost) {
            const auto cycle = amounts.try_emplace(cycle_id).first;
            const auto currency_entry = cycle->second.try_emplace(currency).first;
            auto &destination = is_cost ? currency_entry->second.costs : currency_entry->second.gross;
            return add_amount(destination, amount);
        }

        [[nodiscard]] inline Result<TradeNetCycleOutcome, TradeNetOutcomeError> make_cycle(
                const TradeCycleOutcome &cycle,
                const std::map<std::uint64_t, std::map<CurrencyId, CurrencyAccumulator>> &amounts) {
            using Outcome = Result<TradeNetCycleOutcome, TradeNetOutcomeError>;
            auto result = TradeNetCycleOutcome{.cycle_id = cycle.id,
                                               .instrument_id = cycle.instrument_id,
                                               .state = cycle.state,
                                               .closed_sequence = cycle.closed_sequence,
                                               .opened_at = cycle.opened_before_run
                                                                    ? std::nullopt
                                                                    : std::optional{cycle.opened_at},
                                               .closed_at = cycle.closed_at,
                                               .realization_complete =
                                                       cycle.realization_status == TradeRealizationStatus::Complete,
                                               .realization_model = cycle.realization_model,
                                               .currency_components = {},
                                               .diagnostics = cycle.diagnostics};
            const auto found = amounts.find(cycle.id);
            if (found == amounts.end()) {
                if (result.state == TradeOutcomeState::Closed && result.realization_complete) {
                    result.diagnostics.push_back({.code = "realization-has-no-currency-amount",
                                                  .message = "The complete realization provider supplied no monetary amount."});
                    result.realization_complete = false;
                }
                return Outcome::success(std::move(result));
            }
            for (const auto &[currency, totals] : found->second) {
                const auto scale = static_cast<std::uint8_t>(std::max(
                        totals.gross ? totals.gross->decimal_places() : 0,
                        totals.costs ? totals.costs->decimal_places() : 0));
                const auto zero = Money::from_scaled_units(currency, std::int64_t{0}, scale);
                const auto gross = totals.gross ? rescale(*totals.gross, scale) : zero;
                const auto costs = totals.costs ? rescale(*totals.costs, scale) : zero;
                const auto net = gross && costs ? gross->checked_subtract(*costs) : std::nullopt;
                if (!gross || !costs || !net) {
                    return Outcome::failure(TradeNetOutcomeError::ArithmeticOutOfRange);
                }
                result.currency_components.push_back({.currency_id = currency,
                                                      .gross_realized = *gross,
                                                      .signed_costs = *costs,
                                                      .net_realized = *net});
            }
            if (!result.is_consistent()) {
                return Outcome::failure(TradeNetOutcomeError::InvalidInputs);
            }
            return Outcome::success(std::move(result));
        }

    } // namespace trade_net_detail

    /**
     * @brief Composes exact per-cycle source-currency amounts from policy output.
     * @param outcomes Completed and open position-cycle outcomes with gross allocations.
     * @param costs Fee allocations, attribution identity, and unallocated costs.
     * @return Per-cycle gross, signed cost, and net amounts by source currency.
     * @throws std::bad_alloc If owned cycle or currency records require storage.
     *
     * No FX conversion is attempted. A cycle may retain multiple currency
     * components for a later policy that has point-in-time conversion evidence.
     */
    [[nodiscard]] inline Result<TradeNetOutcomeSeries, TradeNetOutcomeError> make_trade_net_outcomes(
            const TradeOutcomeSeries &outcomes, const TradeCostAllocationSeries &costs) {
        using Outcome = Result<TradeNetOutcomeSeries, TradeNetOutcomeError>;
        if (!outcomes.is_consistent() || !costs.is_consistent()) {
            return Outcome::failure(TradeNetOutcomeError::InvalidInputs);
        }
        auto cycle_ids = std::set<std::uint64_t>{};
        auto amounts = std::map<std::uint64_t, std::map<CurrencyId, trade_net_detail::CurrencyAccumulator>>{};
        for (const auto &cycle : outcomes.closed_cycles) {
            cycle_ids.insert(cycle.id);
            for (const auto &allocation : cycle.realized_allocations) {
                if (!trade_net_detail::add(amounts, cycle.id, allocation.gross_realized.currency_id(),
                                           allocation.gross_realized, false)) {
                    return Outcome::failure(TradeNetOutcomeError::ArithmeticOutOfRange);
                }
            }
        }
        for (const auto &cycle : outcomes.open_cycles) {
            cycle_ids.insert(cycle.id);
            for (const auto &allocation : cycle.realized_allocations) {
                if (!trade_net_detail::add(amounts, cycle.id, allocation.gross_realized.currency_id(),
                                           allocation.gross_realized, false)) {
                    return Outcome::failure(TradeNetOutcomeError::ArithmeticOutOfRange);
                }
            }
        }
        for (const auto &allocation : costs.allocations) {
            if (!cycle_ids.contains(allocation.cycle_id) ||
                !trade_net_detail::add(amounts, allocation.cycle_id,
                                       allocation.allocated_amount.currency_id(),
                                       allocation.allocated_amount, true)) {
                return Outcome::failure(cycle_ids.contains(allocation.cycle_id)
                                                ? TradeNetOutcomeError::ArithmeticOutOfRange
                                                : TradeNetOutcomeError::OrphanCost);
            }
        }

        auto result = TradeNetOutcomeSeries{.cost_policy = costs.policy,
                                            .closed_cycles = {},
                                            .open_cycles = {},
                                            .unallocated_costs = costs.unallocated,
                                            .diagnostics = outcomes.diagnostics};
        for (const auto &cycle : outcomes.closed_cycles) {
            const auto net = trade_net_detail::make_cycle(cycle, amounts);
            if (!net) {
                return Outcome::failure(net.error());
            }
            result.closed_cycles.push_back(std::move(net).value());
        }
        for (const auto &cycle : outcomes.open_cycles) {
            const auto net = trade_net_detail::make_cycle(cycle, amounts);
            if (!net) {
                return Outcome::failure(net.error());
            }
            result.open_cycles.push_back(std::move(net).value());
        }
        if (!result.is_consistent()) {
            return Outcome::failure(TradeNetOutcomeError::InvalidInputs);
        }
        return Outcome::success(std::move(result));
    }

} // namespace orvyquant

#endif
