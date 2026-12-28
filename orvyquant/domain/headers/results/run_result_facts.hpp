#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_FACTS_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_FACTS_HPP

#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/lifecycle_posting.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/accounting/position_accounting_transition.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument_lifecycle.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <ranges>
#include <vector>

namespace orvyquant {

    /// One settled cash balance in an authoritative account snapshot.
    struct RunCashBalance {
        CurrencyId currency_id; ///< Currency key from the run's caller-supplied mapping.
        Money amount;           ///< Signed settled balance in its explicit decimal scale.
    };

    /// One net position in an authoritative account snapshot.
    struct RunPositionBalance {
        InstrumentId instrument_id;                          ///< Catalog identity of the position.
        Position position;                                   ///< Direction and quantity in adapter-supplied units.
        std::optional<std::uint8_t> quantity_decimal_places; ///< Scale used by the active instrument terms.
    };

    /// Authoritative settled cash and positions at one simulation boundary.
    struct RunAccountSnapshot {
        MarketTimestamp effective_at;              ///< Simulated boundary represented by the snapshot.
        std::vector<RunCashBalance> cash;          ///< Balances in deterministic currency-ID order.
        std::vector<RunPositionBalance> positions; ///< Positions in deterministic instrument-ID order.

        /// Checks sorted unique identities and each balance's instrument/currency invariants.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (!std::ranges::is_sorted(cash, {}, &RunCashBalance::currency_id) ||
                !std::ranges::is_sorted(positions, {}, &RunPositionBalance::instrument_id)) {
                return false;
            }
            for (std::size_t index = 0; index < cash.size(); ++index) {
                if (cash.at(index).amount.currency_id() != cash.at(index).currency_id ||
                    (index > 0 &&
                     cash.at(index - 1).currency_id == cash.at(index).currency_id)) {
                    return false;
                }
            }
            for (std::size_t index = 0; index < positions.size(); ++index) {
                const auto &entry = positions.at(index);
                const auto side = entry.position.side();
                const auto quantity = entry.position.quantity().scaled_units();
                if (entry.position.instrument_id() != entry.instrument_id ||
                    (entry.quantity_decimal_places &&
                     *entry.quantity_decimal_places > max_quantity_decimal_places) ||
                    (quantity == 0 && side != PositionSide::Flat) ||
                    (quantity != 0 && side != PositionSide::Long &&
                     side != PositionSide::Short) ||
                    (index > 0 && positions.at(index - 1).instrument_id == entry.instrument_id)) {
                    return false;
                }
            }
            return true;
        }
    };

    /// Final accepted-order state retained for run audit and reporting.
    struct RunOrderRecord {
        OrderSubmissionId submission_id{};                   ///< Idempotency identity that created the order.
        WorkingOrder order;                                  ///< Final accepted order state, including terminal status.
        std::optional<PriceScale> price_scale;               ///< Price scale active when the order was accepted.
        std::optional<std::uint8_t> quantity_decimal_places; ///< Quantity scale active when the order was accepted.
    };

    /// One committed execution with its trade cash and execution-time fees.
    struct RunExecutionRecord {
        Fill fill;                                           ///< Accepted execution identity and payload.
        CashPosting cash_posting;                            ///< Signed trade cash committed with the fill.
        std::vector<FeePosting> fees;                        ///< Fees and rebates committed with the fill.
        std::optional<PriceScale> price_scale;               ///< Price scale active at execution time.
        std::optional<std::uint8_t> quantity_decimal_places; ///< Quantity scale active at execution time.
        std::uint64_t accounting_sequence{};                 ///< Ledger order shared with its position transition.
    };

    /// One committed instrument-lifecycle transition and its applied posting plan.
    struct RunLifecycleRecord {
        InstrumentLifecycleEvent event;      ///< Source revision and family-specific terms.
        MarketTimestamp applied_at;          ///< Time at which the ledger committed the plan.
        LifecyclePostingPlan plan;           ///< Position, cash, receivable, and obligation effects.
        std::uint64_t accounting_sequence{}; ///< Ledger order shared with its position transitions.
    };

    /// Position change with source ordering and the captured quantity scale.
    struct RunPositionTransition {
        std::uint64_t accounting_sequence{};                 ///< Matches the owning execution or lifecycle record.
        InstrumentId instrument_id{};                        ///< Instrument whose position changed.
        Position before;                                     ///< Position immediately before the committed transition.
        Position after;                                      ///< Position immediately after the committed transition.
        MarketTimestamp effective_at;                        ///< Economic time supplied by the source event.
        MarketTimestamp applied_at;                          ///< Time at which the ledger committed the change.
        PositionAccountingSourceKind source_kind{};          ///< Execution or lifecycle source kind.
        std::optional<std::uint8_t> quantity_decimal_places; ///< Active quantity scale, when terms were captured.

        /// Checks sequence, position identity, changed state, and any supplied quantity scale.
        [[nodiscard]] bool is_consistent() const noexcept {
            return accounting_sequence != 0 && before.instrument_id() == instrument_id &&
                   after.instrument_id() == instrument_id &&
                   (before.side() != after.side() ||
                    before.quantity().scaled_units() != after.quantity().scaled_units()) &&
                   (!quantity_decimal_places ||
                    *quantity_decimal_places <= max_quantity_decimal_places) &&
                   (source_kind == PositionAccountingSourceKind::Execution ||
                    source_kind == PositionAccountingSourceKind::Lifecycle);
        }
    };

    /// Fees posted for one accepted or rejected order lifecycle event.
    struct RunLifecycleFeeRecord {
        OrderLifecycleFeeEventId id;  ///< Idempotency identity of the lifecycle fee event.
        MarketTimestamp effective_at; ///< Simulated event time used by accounting.
        std::vector<FeePosting> fees; ///< Signed charges and rebates in their source currencies.
    };

    /// Open lifecycle balances left at a completed or aborted run boundary.
    struct RunOutstandingReceivable {
        LifecycleEventKey id;               ///< Lifecycle revision that owns the balance.
        LifecycleReceivableBalance balance; ///< Remaining signed cash due and its payment time.
    };

    /// Open delivery or currency legs left at a completed or aborted run boundary.
    struct RunOutstandingObligation {
        LifecycleEventKey id;           ///< Lifecycle revision that owns the obligation.
        LifecycleDueObligation balance; ///< Remaining legs and their due time.
    };

    /// Append-only facts committed by one run, retained once rather than per sample.
    struct RunCommittedFacts {
        std::vector<RunOrderRecord> orders;                      ///< Accepted orders in ID order.
        std::vector<RunExecutionRecord> executions;              ///< Posted fills in execution-ID order.
        std::vector<RunLifecycleRecord> lifecycle_events;        ///< Applied revisions in key order.
        std::vector<RunLifecycleFeeRecord> lifecycle_fees;       ///< Posted lifecycle fees in event-ID order.
        std::vector<CashPosting> cash_transfers;                 ///< External deposits and withdrawals.
        std::vector<RunOutstandingReceivable> open_receivables;  ///< Unpaid entitlements at the boundary.
        std::vector<RunOutstandingObligation> open_obligations;  ///< Unsettled delivery legs at the boundary.
        std::vector<RunPositionTransition> position_transitions; ///< Position changes in commit order.
    };

} // namespace orvyquant

#endif
