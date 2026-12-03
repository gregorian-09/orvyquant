#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP

#include "orvyquant/domain/headers/accounting/cash_balance.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <cstdint>
#include <concepts>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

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
        CashPostingTimeMismatch, ///< Atomic execution accounting requires cash at execution time.
        FeeOrderMismatch,      ///< A fee posting identifies a different order than the fill.
        FeePostingTimeMismatch, ///< The fee is not posted at its declared effective time.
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
         * @brief Posts one fee or rebate against its currency balance.
         * @param fee Fee whose effective time is the current replay time.
         * @pre The caller posts the fee once, at `fee.posting_time`.
         * @return Success or the first owner, reentrancy, currency, scale, or range error.
         *
         * The cash balance is unchanged if validation fails. Replay applies
         * delayed fees before delivering their `FeePosting` event to strategy code.
         */
        [[nodiscard]] Result<void, TradePostingError> apply_fee(const FeePosting& fee) noexcept;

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

        /**
         * @brief Atomically applies a fill, trade cash, and fees due at execution time.
         * @param fill Accepted execution to record.
         * @param posting Signed trade cash linked to this fill.
         * @param fees Fee postings for this fill; each must name its order and execution time.
         * @return `Applied`, `AlreadyApplied` for an exact retry, or the failed check.
         * @throws std::bad_alloc If transaction history or staging storage cannot be allocated.
         *
         * This operation accepts only fees due at the fill's execution time.
         * The replay engine schedules later fees separately. Trade cash is
         * applied first, then execution-time fees in range order. Rejection or
         * allocation failure leaves all ledger state unchanged.
         */
        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade_with_fees(
            const Fill& fill, const CashPosting& posting, std::span<const FeePosting> fees);

        /**
         * @brief Applies the transaction and runs a no-throw finalizer under the mutation guard.
         * @param fill Accepted execution to record.
         * @param posting Signed trade cash linked to this fill.
         * @param fees Fee postings due at execution time.
         * @param finalize Commits prepared participant state; it must not reenter ledger mutation.
         * @return The transaction result; `finalize` runs for `Applied` and an exact retry.
         *
         * The engine uses this to commit its staged order and fee proposal
         * before same-ledger reentrant mutations become possible.
         */
        template <std::ranges::input_range FeeRange, typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize>&>
                  && std::same_as<std::ranges::range_value_t<FeeRange>, FeePosting>
        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade_with_fees(
            const Fill& fill, const CashPosting& posting, FeeRange&& fees,
            Finalize&& finalize) {
            std::vector<FeePosting> retained;
            if constexpr (std::same_as<std::remove_cvref_t<FeeRange>, std::vector<FeePosting>> &&
                          !std::is_lvalue_reference_v<FeeRange>) {
                retained = std::forward<FeeRange>(fees);
            } else {
                if constexpr (std::ranges::sized_range<FeeRange>) {
                    retained.reserve(std::ranges::size(fees));
                }
                for (const auto& fee : fees) {
                    retained.push_back(fee);
                }
            }
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_trade_transaction(fill, posting, std::move(retained), true,
                [](const void* context) noexcept {
                    std::invoke(*static_cast<const Callback*>(context));
                }, std::addressof(finalize));
        }

    private:
        struct PostedTrade {
            Fill fill;
            CashPosting posting;
            std::vector<FeePosting> fees;
        };

        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade_transaction(
            const Fill& fill, const CashPosting& posting, std::vector<FeePosting> fees,
            bool require_execution_time,
            void (*finalize)(const void*) noexcept = nullptr, const void* finalize_context = nullptr);

        const std::thread::id owner_{std::this_thread::get_id()};
        std::map<CurrencyId, CashBalance> cash_;
        std::map<InstrumentId, Position> positions_;
        std::map<ExecutionId, PostedTrade> trades_;
        bool mutation_active_{false};
    };

}  // namespace orvyquant

#endif
