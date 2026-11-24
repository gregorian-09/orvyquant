#ifndef ORVYQUANT_DOMAIN_CASH_POSTING_HPP
#define ORVYQUANT_DOMAIN_CASH_POSTING_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"

#include <cstdint>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Identifies an external cash transfer within a simulation run.
    enum class CashTransferId : std::uint64_t {};

    /// Origin of a cash movement, supplied by the caller.
    using CashPostingSource = std::variant<CashTransferId, ExecutionId>;

    /**
     * @brief A signed cash movement attributable to a transfer or execution.
     *
     * Positive amounts credit cash, negative amounts debit cash, and zero
     * leaves cash unchanged. The posting time is the effective ledger time.
     * Accounting determines the signed cash amount and posting time from the
     * originating event. A source ID can appear on multiple postings.
     */
    struct CashPosting {
        Money amount;                  ///< Signed change in its currency and decimal scale.
        CashPostingSource source;      ///< Transfer or execution to which the movement is attributed.
        MarketTimestamp posting_time;  ///< Effective ledger time in Unix-epoch nanoseconds.
    };

    static_assert(sizeof(CashPosting) <= 40);
    static_assert(std::is_trivially_copyable_v<CashPosting>);

}  // namespace orvyquant

#endif
