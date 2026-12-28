#ifndef ORVYQUANT_DOMAIN_TRADE_OUTCOME_HPP
#define ORVYQUANT_DOMAIN_TRADE_OUTCOME_HPP

#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/results/metric_result.hpp"
#include "orvyquant/domain/headers/results/run_result_facts.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <vector>

namespace orvyquant {

    /// Availability of the configured family model's realized-P&L allocations.
    enum class TradeRealizationStatus : std::uint8_t {
        Complete,    ///< The model covered every realized position change in scope.
        Incomplete,  ///< Some required allocation data or accounting basis is unavailable.
        Unsupported, ///< No model is configured for this instrument family.
        Failed,      ///< The selected model could not calculate its allocations.
    };

    /// One model-produced realized-P&L allocation for a committed position reduction.
    struct TradeRealizedAllocation {
        std::uint64_t accounting_sequence{};             ///< Sequence of the committed close or lifecycle outcome.
        InstrumentId instrument_id{};                    ///< Instrument whose position portion was realized.
        PositionAccountingSourceKind source_kind{};      ///< Execution or lifecycle source for the allocation.
        PositionSide position_side{};                    ///< Direction held before this portion was closed.
        Quantity quantity;                               ///< Matched units, interpreted at the explicit quantity scale.
        std::uint8_t quantity_decimal_places{};          ///< Decimal places for `quantity`.
        Money gross_realized;                            ///< Signed gross realized amount in its source currency.
        std::optional<ExecutionId> opening_execution_id; ///< Execution that opened the matched basis lot, when present.
        std::optional<ExecutionId> closing_execution_id; ///< Closing execution, absent for lifecycle realizations.

        /// Rejects missing identity, invalid direction or scale, and partial execution references.
        [[nodiscard]] bool is_consistent() const noexcept {
            const auto units = quantity.scaled_units();
            return accounting_sequence != 0 && units != 0 &&
                   quantity_decimal_places <= max_quantity_decimal_places &&
                   (source_kind == PositionAccountingSourceKind::Execution ||
                    source_kind == PositionAccountingSourceKind::Lifecycle) &&
                   (position_side == PositionSide::Long || position_side == PositionSide::Short) &&
                   opening_execution_id.has_value() == closing_execution_id.has_value();
        }
    };

    /// Coverage declaration for one instrument's realization model.
    struct TradeRealizationCoverage {
        InstrumentId instrument_id{};                                       ///< Instrument covered by this declaration.
        MetricIdentity model{};                                             ///< Stable model identity and allocation-definition version.
        TradeRealizationStatus status{TradeRealizationStatus::Unsupported}; ///< Coverage state.
        std::vector<MetricDiagnostic> diagnostics;                          ///< Reasons that coverage is incomplete or failed.

        /// Checks model identity and status without requiring a successful model result.
        [[nodiscard]] bool is_consistent() const noexcept {
            return !model.name.empty() && !model.version.empty() &&
                   (status == TradeRealizationStatus::Complete ||
                    status == TradeRealizationStatus::Incomplete ||
                    status == TradeRealizationStatus::Unsupported ||
                    status == TradeRealizationStatus::Failed);
        }
    };

    /// Owned allocations and coverage declarations produced from one run's committed facts.
    struct TradeRealizationSeries {
        std::vector<TradeRealizedAllocation> allocations; ///< Sorted by accounting sequence and instrument.
        std::vector<TradeRealizationCoverage> coverage;   ///< Sorted by instrument with at most one row per instrument.

        /// Checks allocation order and coverage identity before grouping.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (!std::ranges::all_of(allocations, &TradeRealizedAllocation::is_consistent) ||
                !std::ranges::all_of(coverage, &TradeRealizationCoverage::is_consistent) ||
                !std::ranges::is_sorted(coverage, {}, &TradeRealizationCoverage::instrument_id)) {
                return false;
            }
            for (std::size_t index = 1; index < coverage.size(); ++index) {
                if (coverage.at(index - 1).instrument_id == coverage.at(index).instrument_id) {
                    return false;
                }
            }
            const auto allocation_less = [](const TradeRealizedAllocation &left,
                                            const TradeRealizedAllocation &right) {
                if (left.accounting_sequence != right.accounting_sequence) {
                    return left.accounting_sequence < right.accounting_sequence;
                }
                return left.instrument_id < right.instrument_id;
            };
            return std::ranges::is_sorted(allocations, allocation_less);
        }
    };

    /// Whether a position-cycle outcome closed during the captured run or remains open.
    enum class TradeOutcomeState : std::uint8_t {
        Closed, ///< The position cycle returned to flat within the captured run.
        Open,   ///< The position cycle remains open at the captured run boundary.
    };

    /// Whether an execution opened or reduced exposure in one trade cycle.
    enum class TradeExecutionRole : std::uint8_t { Entry,
                                                   Exit };

    /// Exact part of one fill that belongs to one cycle's entry or exit.
    struct TradeExecutionParticipation {
        std::uint64_t accounting_sequence{};                ///< Ledger order of the source fill.
        ExecutionId execution_id{};                         ///< Source fill identity.
        TradeExecutionRole role{TradeExecutionRole::Entry}; ///< Entry or exit portion for this cycle.
        Quantity quantity;                                  ///< Portion size in the explicit quantity scale.
        std::uint8_t quantity_decimal_places{};             ///< Decimal places used by `quantity`.

        /// Checks that the referenced portion has a valid identity and positive size.
        [[nodiscard]] bool is_consistent() const noexcept {
            return accounting_sequence != 0 && execution_id != ExecutionId{} &&
                   quantity.scaled_units() != 0 && quantity_decimal_places <= max_quantity_decimal_places &&
                   (role == TradeExecutionRole::Entry || role == TradeExecutionRole::Exit);
        }
    };

    /// One completed or still-open position cycle with source references intact.
    struct TradeCycleOutcome {
        std::uint64_t id{};                                                             ///< Deterministic run-local cycle identity.
        InstrumentId instrument_id{};                                                   ///< Instrument held by this cycle.
        PositionSide direction{};                                                       ///< Long or short direction of the cycle.
        TradeOutcomeState state{TradeOutcomeState::Open};                               ///< Closed trades and open exposure stay separate.
        std::uint64_t opened_sequence{};                                                ///< Zero when the exposure predates captured run history.
        std::optional<std::uint64_t> closed_sequence;                                   ///< Sequence that returned the position to flat.
        MarketTimestamp opened_at;                                                      ///< Effective time of the first captured opening state.
        std::optional<MarketTimestamp> closed_at;                                       ///< Effective time at which the cycle returned to flat.
        bool opened_before_run{false};                                                  ///< True when initial account exposure lacks in-run opening facts.
        Position remaining_position;                                                    ///< Current position for open outcomes; flat for closed outcomes.
        TradeRealizationStatus realization_status{TradeRealizationStatus::Unsupported}; ///< Model coverage for this instrument.
        MetricIdentity realization_model{};                                             ///< Source model identity retained for interpretation.
        std::vector<std::uint64_t> accounting_sequences;                                ///< Ordered transition sequences belonging to the cycle.
        std::vector<ExecutionId> entry_executions;                                      ///< Executions that added exposure to this cycle.
        std::vector<ExecutionId> exit_executions;                                       ///< Executions that reduced or closed this cycle.
        std::vector<TradeExecutionParticipation> execution_participations;              ///< Quantity attribution per cycle and execution.
        std::vector<TradeRealizedAllocation> realized_allocations;                      ///< Gross P&L allocations assigned to this cycle.
        std::vector<MetricDiagnostic> diagnostics;                                      ///< Cycle-local incompleteness reasons.

        /// Returns whether the cycle's identity and closed/open boundary agree.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (id == 0 || (direction != PositionSide::Long && direction != PositionSide::Short) ||
                (accounting_sequences.empty() && !opened_before_run) ||
                (opened_before_run && opened_sequence != 0) ||
                (!opened_before_run && opened_sequence == 0) ||
                remaining_position.instrument_id() != instrument_id ||
                (state != TradeOutcomeState::Closed && state != TradeOutcomeState::Open) ||
                (realization_status != TradeRealizationStatus::Complete &&
                 realization_status != TradeRealizationStatus::Incomplete &&
                 realization_status != TradeRealizationStatus::Unsupported &&
                 realization_status != TradeRealizationStatus::Failed) ||
                (realization_status == TradeRealizationStatus::Complete &&
                 (realization_model.name.empty() || realization_model.version.empty())) ||
                !std::ranges::all_of(execution_participations,
                                     &TradeExecutionParticipation::is_consistent) ||
                !std::ranges::all_of(realized_allocations, &TradeRealizedAllocation::is_consistent)) {
                return false;
            }
            if (state == TradeOutcomeState::Closed) {
                return closed_sequence.has_value() && closed_at.has_value() &&
                       *closed_sequence >= opened_sequence &&
                       remaining_position.side() == PositionSide::Flat;
            }
            return !closed_sequence.has_value() && !closed_at.has_value() &&
                   remaining_position.side() == direction &&
                   remaining_position.quantity().scaled_units() != 0;
        }
    };

    /// Completed trade cycles and open exposures from one run.
    struct TradeOutcomeSeries {
        std::vector<TradeCycleOutcome> closed_cycles; ///< Outcomes eligible for completed-trade statistics.
        std::vector<TradeCycleOutcome> open_cycles;   ///< Open exposures excluded from win/loss counts.
        std::vector<MetricDiagnostic> diagnostics;    ///< Series-level accounting or model coverage issues.

        /// Checks state, identity uniqueness, and run-local cycle-ID ordering.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (!std::ranges::all_of(closed_cycles, [](const TradeCycleOutcome &cycle) {
                    return cycle.state == TradeOutcomeState::Closed && cycle.is_consistent();
                }) ||
                !std::ranges::all_of(open_cycles, [](const TradeCycleOutcome &cycle) {
                    return cycle.state == TradeOutcomeState::Open && cycle.is_consistent();
                }) ||
                !std::ranges::is_sorted(closed_cycles, {}, &TradeCycleOutcome::id) || !std::ranges::is_sorted(open_cycles, {}, &TradeCycleOutcome::id) || std::ranges::adjacent_find(closed_cycles, {}, &TradeCycleOutcome::id) != closed_cycles.end() || std::ranges::adjacent_find(open_cycles, {}, &TradeCycleOutcome::id) != open_cycles.end()) {
                return false;
            }
            auto closed = closed_cycles.begin();
            auto open = open_cycles.begin();
            while (closed != closed_cycles.end() && open != open_cycles.end()) {
                if (closed->id == open->id) {
                    return false;
                }
                if (closed->id < open->id) {
                    ++closed;
                } else {
                    ++open;
                }
            }
            return true;
        }
    };

    /// Errors caused by structurally inconsistent run or realization facts.
    enum class TradeGroupingError : std::uint8_t {
        InvalidRealizationSeries,  ///< Allocations or coverage are malformed or unordered.
        InvalidAccountingSequence, ///< Source facts have zero, duplicate, or mismatched sequences.
        InvalidPositionTransition, ///< A transition is malformed or breaks the instrument's position chain.
        OrphanRealizedAllocation,  ///< An allocation does not match a closing transition.
        CycleIdentityExhausted,    ///< The run-local cycle ID counter cannot advance.
    };

    /// Failures produced while calculating family-specific realized allocations.
    enum class TradeRealizationError : std::uint8_t {
        InvalidRunFacts,       ///< The source executions or transitions are inconsistent.
        InvalidTerms,          ///< Required point-in-time instrument terms or output scale are unavailable.
        ArithmeticOutOfRange,  ///< Checked realized-P&L arithmetic cannot represent an allocation.
        UnsupportedInstrument, ///< The selected realization model does not handle this family.
    };

} // namespace orvyquant

#endif
