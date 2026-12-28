#ifndef ORVYQUANT_DOMAIN_TRADE_COST_ALLOCATION_HPP
#define ORVYQUANT_DOMAIN_TRADE_COST_ALLOCATION_HPP

#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/results/trade_outcome.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Source class for a cost retained in committed run facts.
    enum class TradeCostSourceKind : std::uint8_t { ExecutionFee,
                                                    OrderLifecycleFee };

    /// Which cycle side receives any indivisible fee-unit remainder.
    enum class TradeCostRemainderDestination : std::uint8_t { ClosingCycle,
                                                              OpeningCycle };

    /// One exact currency amount assigned to a trade cycle with source provenance.
    struct TradeCostAllocation {
        std::uint64_t cycle_id{};                                           ///< Cycle receiving this portion.
        TradeCostSourceKind source_kind{TradeCostSourceKind::ExecutionFee}; ///< Originating posting context.
        FeePosting source_posting;                                          ///< Original full posting for audit.
        Money allocated_amount;                                             ///< Portion assigned by the selected policy.
        std::optional<ExecutionId> execution_id;                            ///< Set for execution-time fee allocations.
        Quantity attributed_quantity;                                       ///< Quantity used as the allocation weight.
        std::uint8_t quantity_decimal_places{};                             ///< Decimal scale of the attributed quantity.

        /// Checks cycle, source-kind, currency, and quantity invariants.
        [[nodiscard]] bool is_consistent() const noexcept {
            return cycle_id != 0 && allocated_amount.currency_id() == source_posting.amount.currency_id() &&
                   allocated_amount.decimal_places() == source_posting.amount.decimal_places() &&
                   attributed_quantity.scaled_units() != 0 &&
                   quantity_decimal_places <= max_quantity_decimal_places &&
                   ((source_kind == TradeCostSourceKind::ExecutionFee && execution_id.has_value()) ||
                    (source_kind == TradeCostSourceKind::OrderLifecycleFee && !execution_id.has_value()));
        }
    };

    /// A committed fee that could not be assigned to a trade cycle.
    struct UnallocatedTradeCost {
        TradeCostSourceKind source_kind{TradeCostSourceKind::ExecutionFee}; ///< Originating posting context.
        FeePosting posting;                                                 ///< Full signed fee or rebate.
        std::optional<ExecutionId> execution_id;                            ///< Set for execution-time fees.
        std::string reason;                                                 ///< Stable reason the fee remains unallocated.

        /// Checks that the source class and reason are interpretable.
        [[nodiscard]] bool is_consistent() const noexcept {
            return !reason.empty() &&
                   ((source_kind == TradeCostSourceKind::ExecutionFee && execution_id.has_value()) ||
                    (source_kind == TradeCostSourceKind::OrderLifecycleFee && !execution_id.has_value()));
        }
    };

    /// Owned cycle allocations and explicitly unallocated postings from a cost policy.
    struct TradeCostAllocationSeries {
        MetricIdentity policy{};                       ///< Stable allocation-policy identity and version.
        std::vector<TradeCostAllocation> allocations;  ///< Per-cycle portions in source currency.
        std::vector<UnallocatedTradeCost> unallocated; ///< Fees with no eligible cycle or weight.

        /// Checks policy identity and each recorded source allocation.
        [[nodiscard]] bool is_consistent() const noexcept {
            return !policy.name.empty() && !policy.version.empty() &&
                   std::ranges::all_of(allocations, &TradeCostAllocation::is_consistent) &&
                   std::ranges::all_of(unallocated, &UnallocatedTradeCost::is_consistent);
        }
    };

    /// Structural or arithmetic failures while allocating committed costs.
    enum class TradeCostAllocationError : std::uint8_t {
        InvalidTradeOutcomes,    ///< Grouping output violates its structural contract.
        InvalidRunFacts,         ///< Fill, fee, or participation identity is inconsistent.
        ArithmeticOutOfRange,    ///< Checked quantity or money arithmetic cannot represent the result.
        InvalidAllocationPolicy, ///< Rounding or remainder policy is not a recognized enumerator.
    };

    /// Deterministic execution-quantity allocation with explicit rounding and reversal remainder rules.
    class ExecutionQuantityTradeCostPolicy {
        struct Participant {
            std::uint64_t cycle_id;
            TradeExecutionRole role;
            Quantity quantity;
            std::uint8_t scale;
        };

    public:
        /**
         * @brief Selects how a fee split rounds and who receives its final indivisible unit.
         * @param rounding Rounding used for non-remainder proportional portions.
         * @param remainder_destination Closing or opening cycle that receives the exact remainder.
         */
        constexpr ExecutionQuantityTradeCostPolicy(
                const RoundingMode rounding,
                const TradeCostRemainderDestination remainder_destination) noexcept
            : rounding_{rounding}, remainder_destination_{remainder_destination} {}

        /**
         * @brief Allocates execution fees and order-lifecycle fees to cycle execution quantity.
         * @tparam MetricBundle Compile-time result metric bundle carried by the view.
         * @param view Immutable committed facts and accepted orders.
         * @param outcomes Position cycles and per-execution quantity participation.
         * @return Allocations plus fees that remain unallocated, or a structural/arithmetic error.
         * @throws std::bad_alloc If indexes or allocation results require more storage.
         *
         * Execution fees use the fill's participants. Order-lifecycle fees use
         * all participants associated with the accepted order. Fees on rejected
         * or never-executed orders remain explicit in the unallocated collection.
         */
        template <typename MetricBundle>
        [[nodiscard]] Result<TradeCostAllocationSeries, TradeCostAllocationError> allocate(
                const RunResultView<MetricBundle> &view, const TradeOutcomeSeries &outcomes) const {
            using Outcome = Result<TradeCostAllocationSeries, TradeCostAllocationError>;
            if (!outcomes.is_consistent()) {
                return Outcome::failure(TradeCostAllocationError::InvalidTradeOutcomes);
            }
            if (!valid_rounding(rounding_) ||
                (remainder_destination_ != TradeCostRemainderDestination::ClosingCycle &&
                 remainder_destination_ != TradeCostRemainderDestination::OpeningCycle)) {
                return Outcome::failure(TradeCostAllocationError::InvalidAllocationPolicy);
            }

            auto executions = std::map<ExecutionId, const RunExecutionRecord *>{};
            auto by_execution = std::map<ExecutionId, std::vector<Participant>>{};
            auto by_order = std::map<OrderId, std::vector<Participant>>{};
            for (const auto &record : view.committed_facts().executions) {
                if (record.fill.execution_id() == ExecutionId{} ||
                    !executions.emplace(record.fill.execution_id(), &record).second) {
                    return Outcome::failure(TradeCostAllocationError::InvalidRunFacts);
                }
            }
            for (const auto &cycle : outcomes.closed_cycles) {
                if (!index_cycle(cycle, executions, by_execution, by_order)) {
                    return Outcome::failure(TradeCostAllocationError::InvalidRunFacts);
                }
            }
            for (const auto &cycle : outcomes.open_cycles) {
                if (!index_cycle(cycle, executions, by_execution, by_order)) {
                    return Outcome::failure(TradeCostAllocationError::InvalidRunFacts);
                }
            }

            auto invalid_orders = std::map<OrderId, bool>{};
            for (const auto &[execution_id, record] : executions) {
                const auto found = by_execution.find(execution_id);
                if (found == by_execution.end() || !participants_cover_fill(*record, found->second)) {
                    invalid_orders.insert_or_assign(record->fill.order_id(), true);
                }
            }
            auto result = TradeCostAllocationSeries{.policy = {.name = "execution-quantity", .version = "1"},
                                                    .allocations = {},
                                                    .unallocated = {}};
            const auto no_participants = std::vector<Participant>{};
            for (const auto &[execution_id, record] : executions) {
                const auto found = by_execution.find(execution_id);
                const auto &participants = found == by_execution.end() ? no_participants : found->second;
                for (const auto &posting : record->fees) {
                    if (!posting.order_id() || *posting.order_id() != record->fill.order_id()) {
                        return Outcome::failure(TradeCostAllocationError::InvalidRunFacts);
                    }
                    if (!participants.empty() && !participants_cover_fill(*record, participants)) {
                        result.unallocated.push_back(UnallocatedTradeCost{
                                .source_kind = TradeCostSourceKind::ExecutionFee,
                                .posting = posting,
                                .execution_id = execution_id,
                                .reason = "execution-quantity-attribution-incomplete"});
                        continue;
                    }
                    const auto allocated = allocate_posting(
                            result, TradeCostSourceKind::ExecutionFee, posting, execution_id, participants);
                    if (!allocated) {
                        return Outcome::failure(allocated.error());
                    }
                }
            }
            for (const auto &event : view.committed_facts().lifecycle_fees) {
                for (const auto &posting : event.fees) {
                    const auto order_id = posting.order_id();
                    if (order_id && invalid_orders.contains(*order_id)) {
                        result.unallocated.push_back(UnallocatedTradeCost{
                                .source_kind = TradeCostSourceKind::OrderLifecycleFee,
                                .posting = posting,
                                .execution_id = std::nullopt,
                                .reason = "order-quantity-attribution-incomplete"});
                        continue;
                    }
                    const auto found = order_id ? by_order.find(*order_id) : by_order.end();
                    const auto &participants = found == by_order.end() ? no_participants : found->second;
                    const auto allocated = allocate_posting(
                            result, TradeCostSourceKind::OrderLifecycleFee, posting, std::nullopt, participants);
                    if (!allocated) {
                        return Outcome::failure(allocated.error());
                    }
                }
            }
            if (!result.is_consistent()) {
                return Outcome::failure(TradeCostAllocationError::InvalidTradeOutcomes);
            }
            return Outcome::success(std::move(result));
        }

    private:
        [[nodiscard]] static constexpr bool valid_rounding(const RoundingMode rounding) noexcept {
            return rounding == RoundingMode::TowardZero || rounding == RoundingMode::AwayFromZero ||
                   rounding == RoundingMode::HalfUp || rounding == RoundingMode::HalfEven;
        }

        [[nodiscard]] static bool index_cycle(
                const TradeCycleOutcome &cycle,
                const std::map<ExecutionId, const RunExecutionRecord *> &executions,
                std::map<ExecutionId, std::vector<Participant>> &by_execution,
                std::map<OrderId, std::vector<Participant>> &by_order) {
            for (const auto &participation : cycle.execution_participations) {
                const auto execution = executions.find(participation.execution_id);
                if (execution == executions.end() ||
                    execution->second->accounting_sequence != participation.accounting_sequence ||
                    execution->second->fill.instrument_id() != cycle.instrument_id) {
                    return false;
                }
                const auto participant = Participant{.cycle_id = cycle.id,
                                                     .role = participation.role,
                                                     .quantity = participation.quantity,
                                                     .scale = participation.quantity_decimal_places};
                if (!append_indexed_participant(by_execution, participation.execution_id, participant) ||
                    !append_indexed_participant(by_order, execution->second->fill.order_id(), participant)) {
                    return false;
                }
            }
            return true;
        }

        template <typename Key>
        [[nodiscard]] static bool append_indexed_participant(
                std::map<Key, std::vector<Participant>> &index, const Key key,
                const Participant &participant) {
            const auto found = index.find(key);
            if (found == index.end()) {
                index.emplace(key, std::vector<Participant>{participant});
                return true;
            }
            auto &participants = found->second;
            for (auto &current : participants) {
                if (current.cycle_id != participant.cycle_id || current.role != participant.role) {
                    continue;
                }
                const auto common_scale = std::max(current.scale, participant.scale);
                const auto current_units = rescale_quantity(current.quantity, current.scale, common_scale);
                const auto next_units = rescale_quantity(participant.quantity, participant.scale, common_scale);
                if (!current_units || !next_units ||
                    *next_units > std::numeric_limits<std::uint64_t>::max() - *current_units) {
                    return false;
                }
                const auto sum = Quantity::from_scaled_units(*current_units + *next_units);
                if (!sum) {
                    return false;
                }
                current.quantity = *sum;
                current.scale = common_scale;
                return true;
            }
            participants.push_back(participant);
            return true;
        }

        [[nodiscard]] static bool participants_cover_fill(
                const RunExecutionRecord &execution, const std::vector<Participant> &participants) noexcept {
            if (participants.empty() || !execution.quantity_decimal_places) {
                return false;
            }
            auto common_scale = *execution.quantity_decimal_places;
            for (const auto &participant : participants) {
                common_scale = std::max(common_scale, participant.scale);
            }
            auto total_units = std::uint64_t{};
            for (const auto &participant : participants) {
                const auto units = rescale_quantity(participant.quantity, participant.scale, common_scale);
                if (!units || *units > std::numeric_limits<std::uint64_t>::max() - total_units) {
                    return false;
                }
                total_units += *units;
            }
            const auto fill_units = rescale_quantity(execution.fill.quantity(),
                                                     *execution.quantity_decimal_places, common_scale);
            return fill_units && *fill_units == total_units;
        }

        [[nodiscard]] static std::optional<std::uint64_t> rescale_quantity(
                const Quantity quantity, const std::uint8_t from, const std::uint8_t to) noexcept {
            if (from > to) {
                return std::nullopt;
            }
            auto units = quantity.scaled_units();
            for (auto place = from; place < to; ++place) {
                if (units > std::numeric_limits<std::uint64_t>::max() / 10) {
                    return std::nullopt;
                }
                units *= 10;
            }
            return units;
        }

        [[nodiscard]] Result<void, TradeCostAllocationError> allocate_posting(
                TradeCostAllocationSeries &result, const TradeCostSourceKind source_kind,
                const FeePosting &posting, const std::optional<ExecutionId> execution_id,
                const std::vector<Participant> &participants) const {
            using Outcome = Result<void, TradeCostAllocationError>;
            if (participants.empty()) {
                result.unallocated.push_back(UnallocatedTradeCost{
                        .source_kind = source_kind,
                        .posting = posting,
                        .execution_id = execution_id,
                        .reason = source_kind == TradeCostSourceKind::ExecutionFee
                                          ? "execution-has-no-trade-cycle-participation"
                                          : "order-has-no-executed-trade-cycle-participation"});
                return Outcome::success();
            }

            auto common_scale = std::uint8_t{};
            for (const auto &participant : participants) {
                common_scale = std::max(common_scale, participant.scale);
            }
            auto total_units = std::uint64_t{};
            for (const auto &participant : participants) {
                const auto units = rescale_quantity(participant.quantity, participant.scale, common_scale);
                if (!units || *units > std::numeric_limits<std::uint64_t>::max() - total_units) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                total_units += *units;
            }
            if (total_units == 0) {
                return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
            }

            auto remainder_index = std::size_t{};
            if (participants.size() > 1) {
                auto matches = std::size_t{};
                for (std::size_t index = 0; index < participants.size(); ++index) {
                    const auto role = participants.at(index).role;
                    if ((remainder_destination_ == TradeCostRemainderDestination::ClosingCycle &&
                         role == TradeExecutionRole::Exit) ||
                        (remainder_destination_ == TradeCostRemainderDestination::OpeningCycle &&
                         role == TradeExecutionRole::Entry)) {
                        remainder_index = index;
                        ++matches;
                    }
                }
                if (matches != 1) {
                    result.unallocated.push_back(UnallocatedTradeCost{
                            .source_kind = source_kind,
                            .posting = posting,
                            .execution_id = execution_id,
                            .reason = "remainder-destination-is-ambiguous"});
                    return Outcome::success();
                }
            }

            auto assigned = Money::from_scaled_units(posting.amount.currency_id(), 0,
                                                     posting.amount.decimal_places());
            if (!assigned) {
                return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
            }
            for (std::size_t index = 0; index < participants.size(); ++index) {
                if (index == remainder_index) {
                    continue;
                }
                const auto weighted_units = rescale_quantity(
                        participants.at(index).quantity, participants.at(index).scale, common_scale);
                if (!weighted_units) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                const auto amount_units = checked_amount_for_ratio(
                        posting.amount.scaled_units(), *weighted_units, total_units,
                        false, rounding_);
                if (!amount_units) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                const auto amount = Money::from_scaled_units(posting.amount.currency_id(),
                                                             *amount_units,
                                                             posting.amount.decimal_places());
                if (!amount) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                result.allocations.push_back(make_allocation(
                        participants.at(index), *weighted_units, source_kind,
                        posting, *amount, execution_id, common_scale));
                assigned = assigned->checked_add(*amount);
                if (!assigned) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
            }
            if (participants.size() > 1) {
                const auto remainder = posting.amount.checked_subtract(*assigned);
                if (!remainder) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                const auto remainder_units = rescale_quantity(
                        participants.at(remainder_index).quantity,
                        participants.at(remainder_index).scale, common_scale);
                if (!remainder_units) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                result.allocations.push_back(make_allocation(
                        participants.at(remainder_index), *remainder_units,
                        source_kind, posting, *remainder, execution_id, common_scale));
            } else {
                const auto single_units = rescale_quantity(
                        participants.at(0).quantity, participants.at(0).scale, common_scale);
                if (!single_units) {
                    return Outcome::failure(TradeCostAllocationError::ArithmeticOutOfRange);
                }
                result.allocations.push_back(make_allocation(
                        participants.at(0), *single_units, source_kind, posting,
                        posting.amount, execution_id, common_scale));
            }
            return Outcome::success();
        }

        [[nodiscard]] static TradeCostAllocation make_allocation(
                const Participant &participant, const std::uint64_t weighted_units,
                const TradeCostSourceKind source_kind, const FeePosting &posting, const Money amount,
                const std::optional<ExecutionId> execution_id, const std::uint8_t common_scale) noexcept {
            const auto quantity = Quantity::from_scaled_units(weighted_units);
            return TradeCostAllocation{.cycle_id = participant.cycle_id,
                                       .source_kind = source_kind,
                                       .source_posting = posting,
                                       .allocated_amount = amount,
                                       .execution_id = execution_id,
                                       .attributed_quantity = quantity.value_or(Quantity{}),
                                       .quantity_decimal_places = common_scale};
        }

        RoundingMode rounding_;
        TradeCostRemainderDestination remainder_destination_;
    };

} // namespace orvyquant

#endif
