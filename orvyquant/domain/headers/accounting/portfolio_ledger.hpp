#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP

#include "orvyquant/domain/headers/accounting/cash_balance.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <thread>
#include <variant>

namespace orvyquant {

    /// Outcome of recording a trade in the ledger.
    enum class TradePostingStatus : std::uint8_t { Applied, AlreadyApplied };

    /// Errors in linking a trade to its cash movement or portfolio.
    enum class LedgerError : std::uint8_t {
        WrongThread,           ///< The caller is outside the ledger's owner thread.
        MutationInProgress,    ///< Another mutation is active on this ledger.
        ConflictingExecution,  ///< The execution ID already has different trade details.
        CashSourceMismatch,    ///< The cash movement does not identify the supplied fill.
        CashBeforeExecution,   ///< The cash movement predates its execution.
        CashBalanceMissing,    ///< The ledger has no balance in the posting currency.
    };

    /// Reports the failing ledger, cash, or position check.
    using TradePostingError = std::variant<LedgerError, CashBalanceError, PositionError>;

    /**
     * @brief Owns cash by currency, net holdings by instrument, and posted trades for a portfolio.
     *
     * Construct and destroy the ledger on the same owner thread. Only that
     * thread can read or mutate the ledger state. Posted execution IDs are
     * retained for the lifetime of the ledger.
     */
    class PortfolioLedger {
    public:
        PortfolioLedger() = default;
        PortfolioLedger(const PortfolioLedger&) = delete;
        PortfolioLedger& operator=(const PortfolioLedger&) = delete;

        /**
         * @brief Opens a cash balance with the supplied currency and decimal scale.
         * @param opening Initial amount in the caller's run currency mapping.
         * @return True if inserted. Returns false for a duplicate currency,
         *         an active mutation, or a call outside the owner thread.
         * @throws std::bad_alloc If storage cannot be allocated.
         */
        [[nodiscard]] bool open_cash_balance(Money opening);

        /// Returns the amount, or `std::nullopt` for an unopened currency or a non-owner caller.
        [[nodiscard]] std::optional<Money> cash(CurrencyId currency_id) const noexcept;

        /// Returns a tracked position snapshot to the owner, or `std::nullopt` otherwise.
        [[nodiscard]] std::optional<Position> position(InstrumentId instrument_id) const noexcept;

        /**
         * @brief Records one fill and its cash movement as a single transaction.
         * @param fill The accepted execution to record in the instrument's quantity units.
         * @param posting The signed cash movement attributed to the fill's execution ID.
         * @pre The caller computes the cash movement and applies both effects at the posting time.
         * @return `Applied` on success, `AlreadyApplied` for an exact retry, or the failed check.
         * @throws std::bad_alloc If storage cannot be allocated.
         *
         * A rejected or throwing transaction leaves cash, positions, and
         * execution history unchanged. Non-owner calls return `LedgerError::WrongThread`.
         * Reentrant mutations return `LedgerError::MutationInProgress`.
         * Each execution has one cash movement in this operation.
         */
        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade(
            const Fill& fill, const CashPosting& posting);

    private:
        struct PostedTrade {
            Fill fill;
            CashPosting posting;
        };

        const std::thread::id owner_{std::this_thread::get_id()};
        std::map<CurrencyId, CashBalance> cash_;
        std::map<InstrumentId, Position> positions_;
        std::map<ExecutionId, PostedTrade> trades_;
        bool mutation_active_{false};
    };

}  // namespace orvyquant

#endif
