#ifndef ORVYQUANT_DOMAIN_POSITION_ACCOUNTING_TRANSITION_HPP
#define ORVYQUANT_DOMAIN_POSITION_ACCOUNTING_TRANSITION_HPP

#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Kind of committed ledger event that produced a position transition.
    enum class PositionAccountingSourceKind : std::uint8_t {
        Execution, ///< Match the sequence to a committed execution record.
        Lifecycle, ///< Match the sequence to a committed lifecycle record.
    };

    /// One committed, ordered position change captured from the portfolio ledger.
    struct PositionAccountingTransition {
        std::uint64_t accounting_sequence{};        ///< Run-local order among committed trade and lifecycle transactions.
        Position before;                            ///< Position immediately before this ledger transaction.
        Position after;                             ///< Position immediately after this ledger transaction.
        MarketTimestamp effective_at;               ///< Economic time supplied by the source event.
        MarketTimestamp applied_at;                 ///< Time at which the ledger committed the change.
        InstrumentId instrument_id{};               ///< Instrument whose position changed.
        PositionAccountingSourceKind source_kind{}; ///< Source record that owns `accounting_sequence`.

        /// Checks the sequence, source kind, instrument identities, and non-flat transition.
        [[nodiscard]] bool is_consistent() const noexcept {
            return accounting_sequence != 0 && before.instrument_id() == instrument_id &&
                   after.instrument_id() == instrument_id &&
                   (before.side() != after.side() ||
                    before.quantity().scaled_units() != after.quantity().scaled_units()) &&
                   (source_kind == PositionAccountingSourceKind::Execution ||
                    source_kind == PositionAccountingSourceKind::Lifecycle);
        }
    };

    static_assert(sizeof(PositionAccountingTransition) <= 64);
    static_assert(std::is_trivially_copyable_v<PositionAccountingTransition>);

} // namespace orvyquant

#endif
