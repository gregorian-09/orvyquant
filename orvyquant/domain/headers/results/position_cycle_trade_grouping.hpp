#ifndef ORVYQUANT_DOMAIN_POSITION_CYCLE_TRADE_GROUPING_HPP
#define ORVYQUANT_DOMAIN_POSITION_CYCLE_TRADE_GROUPING_HPP

#include "orvyquant/domain/headers/results/trade_outcome.hpp"

#include <cstdint>
#include <cstddef>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Groups committed position transitions into flat-to-flat position cycles.
    class PositionCycleTradeGroupingPolicy {
    public:
        /**
         * @brief Builds completed cycles and remaining open exposure.
         * @param view Immutable captured run and its committed accounting prefix.
         * @param realizations Explicit family-model allocations keyed to ledger sequences.
         * @return Cycles or a structural error; no run or accounting state is mutated.
         *
         * A reversal closes the old direction and opens a new cycle at one
         * accounting sequence. Pre-run exposure remains visible but incomplete
         * because its opening accounting basis is outside the captured facts.
         */
        [[nodiscard]] static Result<TradeOutcomeSeries, TradeGroupingError> group(
                const RunResultView<> &view, const TradeRealizationSeries &realizations) {
            using Outcome = Result<TradeOutcomeSeries, TradeGroupingError>;
            if (!realizations.is_consistent()) {
                return Outcome::failure(TradeGroupingError::InvalidRealizationSeries);
            }
            const auto &facts = view.committed_facts();
            std::map<std::uint64_t, const RunExecutionRecord *> executions;
            std::map<std::uint64_t, const RunLifecycleRecord *> lifecycle;
            std::set<std::uint64_t> source_sequences;
            for (const auto &record : facts.executions) {
                if (record.accounting_sequence == 0 || record.fill.execution_id() == ExecutionId{} ||
                    !source_sequences.insert(record.accounting_sequence).second) {
                    return Outcome::failure(TradeGroupingError::InvalidAccountingSequence);
                }
                executions.emplace(record.accounting_sequence, &record);
            }
            for (const auto &record : facts.lifecycle_events) {
                if (record.accounting_sequence == 0 ||
                    !source_sequences.insert(record.accounting_sequence).second) {
                    return Outcome::failure(TradeGroupingError::InvalidAccountingSequence);
                }
                lifecycle.emplace(record.accounting_sequence, &record);
            }
            if (!ordered(facts.position_transitions)) {
                return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
            }

            auto result = TradeOutcomeSeries{};
            if (view.accounting_capture() != RunAccountingCaptureStatus::Complete) {
                result.diagnostics.push_back({.code = "accounting-capture-incomplete",
                                              .message = "Trade cycles use only the captured accounting prefix."});
            }
            std::map<InstrumentId, TradeCycleOutcome> open;
            std::map<InstrumentId, Position> last_positions;
            auto next_id = std::uint64_t{1};
            auto ids_exhausted = false;
            const auto make_cycle = [&](const InstrumentId instrument, const PositionSide side,
                                        const std::uint64_t sequence, const MarketTimestamp at,
                                        const bool pre_run) -> std::optional<TradeCycleOutcome> {
                if (ids_exhausted || next_id == 0) {
                    return std::nullopt;
                }
                const auto id = next_id;
                if (next_id == std::numeric_limits<std::uint64_t>::max()) {
                    ids_exhausted = true;
                } else {
                    ++next_id;
                }
                return TradeCycleOutcome{.id = id,
                                         .instrument_id = instrument,
                                         .direction = side,
                                         .state = TradeOutcomeState::Open,
                                         .opened_sequence = sequence,
                                         .closed_sequence = std::nullopt,
                                         .opened_at = at,
                                         .closed_at = std::nullopt,
                                         .opened_before_run = pre_run,
                                         .remaining_position = Position{instrument},
                                         .realization_status = TradeRealizationStatus::Unsupported,
                                         .realization_model = {},
                                         .accounting_sequences = {},
                                         .entry_executions = {},
                                         .exit_executions = {},
                                         .execution_participations = {},
                                         .realized_allocations = {},
                                         .diagnostics = {}};
            };
            const auto assign_coverage = [&](TradeCycleOutcome &cycle) {
                if (cycle.opened_before_run) {
                    cycle.diagnostics.push_back({.code = "position-open-before-run",
                                                 .message = "Opening accounting basis predates the captured run."});
                }
                const auto found = std::ranges::lower_bound(
                        realizations.coverage, cycle.instrument_id, {},
                        &TradeRealizationCoverage::instrument_id);
                if (found == realizations.coverage.end() ||
                    found->instrument_id != cycle.instrument_id) {
                    cycle.realization_status = TradeRealizationStatus::Unsupported;
                    cycle.diagnostics.push_back({.code = "realization-provider-missing",
                                                 .message = "No family realization provider covers this instrument."});
                    return;
                }
                cycle.realization_status = found->status;
                cycle.realization_model = found->model;
                cycle.diagnostics.insert(cycle.diagnostics.end(), found->diagnostics.begin(),
                                         found->diagnostics.end());
                if (cycle.opened_before_run && found->status == TradeRealizationStatus::Complete) {
                    cycle.realization_status = TradeRealizationStatus::Incomplete;
                }
            };
            if (view.initial_account()) {
                if (!view.initial_account()->is_consistent()) {
                    return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                }
                for (const auto &entry : view.initial_account()->positions) {
                    last_positions.emplace(entry.instrument_id, entry.position);
                    if (entry.position.side() == PositionSide::Flat) {
                        continue;
                    }
                    auto cycle = make_cycle(entry.instrument_id, entry.position.side(), 0,
                                            view.metadata().simulation_start, true);
                    if (!cycle) {
                        return Outcome::failure(TradeGroupingError::CycleIdentityExhausted);
                    }
                    cycle->remaining_position = entry.position;
                    assign_coverage(*cycle);
                    open.emplace(entry.instrument_id, std::move(*cycle));
                }
            }

            auto allocation_index = std::size_t{};
            for (const auto &transition : facts.position_transitions) {
                if (!transition.is_consistent() ||
                    !source_matches(transition, executions, lifecycle)) {
                    return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                }
                const auto prior = last_positions.find(transition.instrument_id);
                if (prior != last_positions.end() && !same_position(prior->second, transition.before)) {
                    return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                }
                if (transition.before.side() != PositionSide::Flat &&
                    !open.contains(transition.instrument_id)) {
                    auto cycle = make_cycle(transition.instrument_id, transition.before.side(), 0,
                                            view.metadata().simulation_start, true);
                    if (!cycle) {
                        return Outcome::failure(TradeGroupingError::CycleIdentityExhausted);
                    }
                    cycle->remaining_position = transition.before;
                    assign_coverage(*cycle);
                    open.emplace(transition.instrument_id, std::move(*cycle));
                }

                auto allocation_end = allocation_index;
                while (allocation_end < realizations.allocations.size()) {
                    const auto &allocation = realizations.allocations.at(allocation_end);
                    if (allocation.accounting_sequence != transition.accounting_sequence ||
                        allocation.instrument_id != transition.instrument_id) {
                        break;
                    }
                    if (transition.before.side() == PositionSide::Flat ||
                        allocation.source_kind != transition.source_kind ||
                        allocation.position_side != transition.before.side()) {
                        return Outcome::failure(TradeGroupingError::OrphanRealizedAllocation);
                    }
                    ++allocation_end;
                }
                if (allocation_end < realizations.allocations.size()) {
                    const auto &next = realizations.allocations.at(allocation_end);
                    if (next.accounting_sequence < transition.accounting_sequence ||
                        (next.accounting_sequence == transition.accounting_sequence &&
                         next.instrument_id < transition.instrument_id)) {
                        return Outcome::failure(TradeGroupingError::OrphanRealizedAllocation);
                    }
                }
                if (!allocations_match_transition(transition, realizations, allocation_index, allocation_end)) {
                    return Outcome::failure(TradeGroupingError::InvalidRealizationSeries);
                }

                if (transition.before.side() == PositionSide::Flat) {
                    auto cycle = make_cycle(transition.instrument_id, transition.after.side(),
                                            transition.accounting_sequence, transition.effective_at, false);
                    if (!cycle) {
                        return Outcome::failure(TradeGroupingError::CycleIdentityExhausted);
                    }
                    cycle->remaining_position = transition.after;
                    cycle->accounting_sequences.push_back(transition.accounting_sequence);
                    assign_coverage(*cycle);
                    add_execution(*cycle, transition, executions, true);
                    open.emplace(transition.instrument_id, std::move(*cycle));
                } else {
                    auto current = open.find(transition.instrument_id);
                    if (current == open.end() ||
                        !same_position(current->second.remaining_position, transition.before)) {
                        return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                    }
                    auto &cycle = current->second;
                    cycle.accounting_sequences.push_back(transition.accounting_sequence);
                    for (auto index = allocation_index; index < allocation_end; ++index) {
                        cycle.realized_allocations.push_back(realizations.allocations.at(index));
                    }
                    const bool addition = transition.after.side() == transition.before.side() &&
                                          transition.after.quantity().scaled_units() >
                                                  transition.before.quantity().scaled_units();
                    add_execution(cycle, transition, executions, addition);
                    cycle.remaining_position = transition.after;
                    if (transition.after.side() == PositionSide::Flat ||
                        transition.after.side() != transition.before.side()) {
                        cycle.state = TradeOutcomeState::Closed;
                        cycle.closed_sequence = transition.accounting_sequence;
                        cycle.closed_at = transition.effective_at;
                        cycle.remaining_position = Position{transition.instrument_id};
                        result.closed_cycles.push_back(std::move(cycle));
                        open.erase(current);
                        if (transition.after.side() != PositionSide::Flat) {
                            auto reversed = make_cycle(
                                    transition.instrument_id, transition.after.side(),
                                    transition.accounting_sequence, transition.effective_at, false);
                            if (!reversed) {
                                return Outcome::failure(TradeGroupingError::CycleIdentityExhausted);
                            }
                            reversed->remaining_position = transition.after;
                            reversed->accounting_sequences.push_back(transition.accounting_sequence);
                            assign_coverage(*reversed);
                            add_execution(*reversed, transition, executions, true);
                            open.emplace(transition.instrument_id, std::move(*reversed));
                        }
                    }
                }
                if (transition.after.side() == PositionSide::Flat) {
                    last_positions.erase(transition.instrument_id);
                } else {
                    last_positions.insert_or_assign(transition.instrument_id, transition.after);
                }
                allocation_index = allocation_end;
            }
            if (allocation_index != realizations.allocations.size()) {
                return Outcome::failure(TradeGroupingError::OrphanRealizedAllocation);
            }
            if (view.final_account()) {
                if (!view.final_account()->is_consistent()) {
                    return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                }
                for (const auto &entry : view.final_account()->positions) {
                    const auto current = open.find(entry.instrument_id);
                    if (entry.position.side() == PositionSide::Flat) {
                        if (current != open.end()) {
                            return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                        }
                    } else if (current == open.end() ||
                               !same_position(current->second.remaining_position, entry.position)) {
                        return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                    }
                }
                for (const auto &[instrument, cycle] : open) {
                    const auto final_position = std::ranges::lower_bound(
                            view.final_account()->positions, instrument, {}, &RunPositionBalance::instrument_id);
                    if (final_position == view.final_account()->positions.end() ||
                        final_position->instrument_id != instrument ||
                        !same_position(cycle.remaining_position, final_position->position)) {
                        return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
                    }
                }
            }
            for (auto &[instrument, cycle] : open) {
                static_cast<void>(instrument);
                result.open_cycles.push_back(std::move(cycle));
            }
            std::ranges::sort(result.closed_cycles, {}, &TradeCycleOutcome::id);
            std::ranges::sort(result.open_cycles, {}, &TradeCycleOutcome::id);
            if (!result.is_consistent()) {
                return Outcome::failure(TradeGroupingError::InvalidPositionTransition);
            }
            return Outcome::success(std::move(result));
        }

    private:
        static bool ordered(const std::vector<RunPositionTransition> &transitions) noexcept {
            for (std::size_t index = 0; index < transitions.size(); ++index) {
                if (!transitions.at(index).is_consistent()) {
                    return false;
                }
                if (index == 0) {
                    continue;
                }
                const auto &previous = transitions.at(index - 1);
                const auto &current = transitions.at(index);
                if (current.accounting_sequence < previous.accounting_sequence ||
                    (current.accounting_sequence == previous.accounting_sequence &&
                     current.instrument_id <= previous.instrument_id)) {
                    return false;
                }
            }
            return true;
        }

        static bool same_position(const Position &left, const Position &right) noexcept {
            return left.instrument_id() == right.instrument_id() && left.side() == right.side() &&
                   left.quantity().scaled_units() == right.quantity().scaled_units();
        }

        static bool allocations_match_transition(const RunPositionTransition &transition,
                                                 const TradeRealizationSeries &realizations,
                                                 const std::size_t first, const std::size_t last) noexcept {
            auto closed_units = std::uint64_t{};
            if (transition.before.side() != PositionSide::Flat) {
                const auto before_units = transition.before.quantity().scaled_units();
                if (transition.after.side() == PositionSide::Flat ||
                    transition.after.side() != transition.before.side()) {
                    closed_units = before_units;
                } else if (transition.after.quantity().scaled_units() < before_units) {
                    closed_units = before_units - transition.after.quantity().scaled_units();
                }
            }

            auto allocated_units = std::uint64_t{};
            for (auto index = first; index < last; ++index) {
                const auto &allocation = realizations.allocations.at(index);
                if ((transition.quantity_decimal_places &&
                     allocation.quantity_decimal_places != *transition.quantity_decimal_places) ||
                    allocation.quantity.scaled_units() >
                            std::numeric_limits<std::uint64_t>::max() - allocated_units) {
                    return false;
                }
                allocated_units += allocation.quantity.scaled_units();
            }

            const auto coverage = std::ranges::lower_bound(
                    realizations.coverage, transition.instrument_id, {}, &TradeRealizationCoverage::instrument_id);
            const auto has_complete_coverage = coverage != realizations.coverage.end() &&
                                               coverage->instrument_id == transition.instrument_id &&
                                               coverage->status == TradeRealizationStatus::Complete;
            return allocated_units <= closed_units && (!has_complete_coverage || allocated_units == closed_units);
        }

        static bool source_matches(
                const RunPositionTransition &transition,
                const std::map<std::uint64_t, const RunExecutionRecord *> &executions,
                const std::map<std::uint64_t, const RunLifecycleRecord *> &lifecycle) noexcept {
            if (transition.source_kind == PositionAccountingSourceKind::Execution) {
                const auto source = executions.find(transition.accounting_sequence);
                return source != executions.end() &&
                       source->second->fill.instrument_id() == transition.instrument_id &&
                       source->second->fill.executed_at() == transition.effective_at &&
                       (!transition.quantity_decimal_places ||
                        !source->second->quantity_decimal_places ||
                        *transition.quantity_decimal_places == *source->second->quantity_decimal_places) &&
                       source->second->cash_posting.posting_time == transition.applied_at;
            }
            const auto source = lifecycle.find(transition.accounting_sequence);
            return source != lifecycle.end() &&
                   source->second->event.envelope.effective_at == transition.effective_at &&
                   source->second->applied_at == transition.applied_at &&
                   std::ranges::find(source->second->event.envelope.affected_instruments,
                                     transition.instrument_id) !=
                           source->second->event.envelope.affected_instruments.end();
        }

        static void add_execution(
                TradeCycleOutcome &cycle, const RunPositionTransition &transition,
                const std::map<std::uint64_t, const RunExecutionRecord *> &executions,
                const bool entry) {
            if (transition.source_kind != PositionAccountingSourceKind::Execution) {
                return;
            }
            const auto source = executions.find(transition.accounting_sequence);
            if (source == executions.end()) {
                return;
            }
            auto &target = entry ? cycle.entry_executions : cycle.exit_executions;
            const auto &fill = source->second->fill;
            auto units = std::uint64_t{};
            if (entry) {
                if (transition.before.side() == PositionSide::Flat ||
                    transition.after.side() != transition.before.side()) {
                    units = transition.after.quantity().scaled_units();
                } else if (transition.after.quantity().scaled_units() >=
                           transition.before.quantity().scaled_units()) {
                    units = transition.after.quantity().scaled_units() -
                            transition.before.quantity().scaled_units();
                }
            } else if (transition.after.side() == transition.before.side()) {
                if (transition.before.quantity().scaled_units() >=
                    transition.after.quantity().scaled_units()) {
                    units = transition.before.quantity().scaled_units() -
                            transition.after.quantity().scaled_units();
                }
            } else {
                units = transition.before.quantity().scaled_units();
            }
            const auto quantity = Quantity::from_scaled_units(units);
            if (!quantity || units == 0) {
                return;
            }
            target.push_back(fill.execution_id());
            const auto quantity_scale = transition.quantity_decimal_places
                                                ? transition.quantity_decimal_places
                                                : source->second->quantity_decimal_places;
            if (!quantity_scale) {
                cycle.realization_status = TradeRealizationStatus::Incomplete;
                cycle.diagnostics.push_back({.code = "execution-quantity-scale-missing",
                                             .message = "A cycle execution has no captured quantity scale."});
                return;
            }
            cycle.execution_participations.push_back(TradeExecutionParticipation{
                    .accounting_sequence = transition.accounting_sequence,
                    .execution_id = fill.execution_id(),
                    .role = entry ? TradeExecutionRole::Entry : TradeExecutionRole::Exit,
                    .quantity = *quantity,
                    .quantity_decimal_places = *quantity_scale});
        }
    };

} // namespace orvyquant

#endif
