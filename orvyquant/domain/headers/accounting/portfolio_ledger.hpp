#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_LEDGER_HPP

#include "orvyquant/domain/headers/accounting/cash_balance.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/lifecycle_posting.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/accounting/position_accounting_transition.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"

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
    enum class TradePostingStatus : std::uint8_t { Applied,
                                                   AlreadyApplied };
    /// Result of recording the postings for one order lifecycle fee event.
    enum class OrderLifecycleFeePostingStatus : std::uint8_t { Applied,
                                                               AlreadyApplied };

    /// Result of recording one external deposit or withdrawal posting.
    enum class CashTransferPostingStatus : std::uint8_t { Applied };

    /// Fees prepared for one lifecycle event within a larger atomic transition.
    struct OrderLifecycleFeePostingBatch {
        OrderLifecycleFeeEventId id;  ///< Stable identity for this lifecycle event.
        MarketTimestamp effective_at; ///< Simulated time when the transition takes effect.
        std::vector<FeePosting> fees; ///< Proposals attributed to this event.
    };

    /// Errors in linking a trade to its cash movement or portfolio.
    enum class LedgerError : std::uint8_t {
        WrongThread,                       ///< The caller is outside the ledger's owner thread.
        MutationInProgress,                ///< Another mutation is active on this ledger.
        ConflictingExecution,              ///< The execution ID already has different trade details.
        CashSourceMismatch,                ///< The cash movement does not identify the supplied fill.
        CashBeforeExecution,               ///< The cash movement predates its execution.
        CashPostingTimeMismatch,           ///< Atomic execution accounting requires cash at execution time.
        FeeOrderMismatch,                  ///< A fee posting identifies a different order than the fill.
        FeePostingTimeMismatch,            ///< The fee is not posted at its declared effective time.
        CashBalanceMissing,                ///< The ledger has no balance in the posting currency.
        InvalidCashTransferIdentity,       ///< An external cash posting lacks a nonzero transfer identity.
        ConflictingLifecycleRevision,      ///< A lifecycle identity was reused with different event or postings.
        ConflictingOrderLifecycleFeeEvent, ///< A fee event identity was reused with different postings.
        FeeAttributionMismatch,            ///< A fee posting does not identify its lifecycle event's order or submission.
        AccountingSequenceExhausted,       ///< No further committed position-accounting event can be sequenced.
        PositionHistoryCapacityExceeded,   ///< The ledger cannot retain another position transition.
    };

    /// Reports the failing ledger, cash, or position check.
    using TradePostingError = std::variant<LedgerError, CashBalanceError, PositionError>;
    using LifecycleTransactionError = std::variant<LifecyclePostingError, CashBalanceError, PositionError>;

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
        PortfolioLedger(const PortfolioLedger &) = delete;
        PortfolioLedger &operator=(const PortfolioLedger &) = delete;
        PortfolioLedger(PortfolioLedger &&) = delete;
        PortfolioLedger &operator=(PortfolioLedger &&) = delete;
        ~PortfolioLedger() = default;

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
         * @brief Visits committed positions without copying or allocating.
         * @tparam Visitor Callable receiving instrument ID and immutable position.
         * @param visitor Read-only callback invoked in instrument-ID order.
         * @return False when called outside the ledger owner thread.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const InstrumentId &, const Position &>
        [[nodiscard]] bool visit_positions(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[instrument_id, position] : positions_) {
                std::invoke(visitor, instrument_id, position);
            }
            return true;
        }

        /**
         * @brief Visits position transitions in committed ledger order.
         * @tparam Visitor Callable receiving one immutable transition.
         * @param visitor Read-only callback invoked in monotonically increasing sequence order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const PositionAccountingTransition &>
        [[nodiscard]] bool visit_position_transitions(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &transition : position_transitions_) {
                std::invoke(visitor, transition);
            }
            return true;
        }

        /**
         * @brief Visits committed currency balances without copying or allocating.
         * @tparam Visitor Callable receiving currency ID and immutable money value.
         * @param visitor Read-only callback invoked in currency-ID order.
         * @return False when called outside the ledger owner thread.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const CurrencyId &, Money>
        [[nodiscard]] bool visit_cash_balances(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[currency_id, balance] : cash_) {
                std::invoke(visitor, currency_id, balance.amount());
            }
            return true;
        }

        /**
         * @brief Visits committed trades and their execution-time cash and fees.
         * @tparam Visitor Callable receiving the original fill/cash/fee values, optionally with the ledger sequence.
         * @param visitor Read-only callback invoked in execution-ID order.
         * @return False when called outside the ledger owner thread.
         *
         * The visitor must not mutate this ledger. The fee span is borrowed and
         * valid only for the duration of the callback.
         */
        template <typename Visitor>
            requires(std::invocable<Visitor &, const Fill &, const CashPosting &,
                                    std::span<const FeePosting>, std::uint64_t> ||
                     std::invocable<Visitor &, const Fill &, const CashPosting &,
                                    std::span<const FeePosting>>)
        [[nodiscard]] bool visit_posted_trades(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[execution_id, trade] : trades_) {
                static_cast<void>(execution_id);
                if constexpr (std::invocable<Visitor &, const Fill &, const CashPosting &,
                                             std::span<const FeePosting>, std::uint64_t>) {
                    std::invoke(visitor, trade.fill, trade.posting,
                                std::span<const FeePosting>{trade.fees}, trade.accounting_sequence);
                } else {
                    std::invoke(visitor, trade.fill, trade.posting,
                                std::span<const FeePosting>{trade.fees});
                }
            }
            return true;
        }

        /**
         * @brief Visits committed lifecycle revisions and their posting plans.
         * @tparam Visitor Callable receiving the source event, applied time, and plan, optionally with its sequence.
         * @param visitor Read-only callback invoked in lifecycle-key order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires(std::invocable<Visitor &, const InstrumentLifecycleEvent &,
                                    const MarketTimestamp &, const LifecyclePostingPlan &,
                                    std::uint64_t> ||
                     std::invocable<Visitor &, const InstrumentLifecycleEvent &,
                                    const MarketTimestamp &, const LifecyclePostingPlan &>)
        [[nodiscard]] bool visit_lifecycle_history(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[key, record] : lifecycle_history_) {
                static_cast<void>(key);
                if constexpr (std::invocable<Visitor &, const InstrumentLifecycleEvent &,
                                             const MarketTimestamp &, const LifecyclePostingPlan &,
                                             std::uint64_t>) {
                    std::invoke(visitor, record.event, record.applied_at, record.plan,
                                record.accounting_sequence);
                } else {
                    std::invoke(visitor, record.event, record.applied_at, record.plan);
                }
            }
            return true;
        }

        /**
         * @brief Visits committed fees for accepted and rejected order lifecycle events.
         * @tparam Visitor Callable receiving identity, effective time, and borrowed fees.
         * @param visitor Read-only callback invoked in event-ID order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const OrderLifecycleFeeEventId &,
                                    const MarketTimestamp &, std::span<const FeePosting>>
        [[nodiscard]] bool visit_order_lifecycle_fee_history(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[id, record] : order_lifecycle_fee_history_) {
                std::invoke(visitor, id, record.effective_at,
                            std::span<const FeePosting>{record.fees});
            }
            return true;
        }

        /**
         * @brief Visits committed external deposits and withdrawals.
         * @tparam Visitor Callable receiving the immutable cash posting.
         * @param visitor Read-only callback invoked in transfer-ID order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const CashPosting &>
        [[nodiscard]] bool visit_cash_transfers(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &posting : cash_transfers_) {
                std::invoke(visitor, posting);
            }
            return true;
        }

        /**
         * @brief Visits unsettled lifecycle receivables retained by the ledger.
         * @tparam Visitor Callable receiving lifecycle identity and balance.
         * @param visitor Read-only callback invoked in lifecycle-key order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const LifecycleEventKey &,
                                    const LifecycleReceivableBalance &>
        [[nodiscard]] bool visit_open_receivables(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[id, balance] : receivables_) {
                std::invoke(visitor, id, balance);
            }
            return true;
        }

        /**
         * @brief Visits unsettled delivery and currency obligations.
         * @tparam Visitor Callable receiving lifecycle identity and remaining legs.
         * @param visitor Read-only callback invoked in lifecycle-key order.
         * @return False when called outside the ledger owner thread.
         * @note The visitor must not mutate this ledger.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const LifecycleEventKey &,
                                    const LifecycleDueObligation &>
        [[nodiscard]] bool visit_open_obligations(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (owner_ != std::this_thread::get_id()) {
                return false;
            }
            for (const auto &[id, balance] : obligations_) {
                std::invoke(visitor, id, balance);
            }
            return true;
        }

        /**
         * @brief Atomically applies an identified external deposit or withdrawal.
         * @param posting Cash movement whose source is a nonzero CashTransferId.
         * @return Applied or a typed validation error.
         * @throws std::bad_alloc If transfer history cannot be allocated.
         *
         * This updates ordinary pooled cash and retains each posting. One
         * transfer identity may have multiple postings, including different
         * currency legs; the caller supplies each posting exactly once.
         */
        [[nodiscard]] Result<CashTransferPostingStatus, TradePostingError>
        apply_cash_transfer(const CashPosting &posting);

        /// Borrows a committed fill by execution ID, or returns empty outside the owner thread.
        [[nodiscard]] const Fill *execution_fill(ExecutionId id) const & noexcept;
        [[nodiscard]] const Fill *execution_fill(ExecutionId) const && = delete;

        /// Returns a copy of an unsettled receivable or payable, if one remains open.
        [[nodiscard]] std::optional<LifecycleReceivableBalance> receivable(
                const LifecycleEventKey &id) const;

        /// Returns a copy of an unsettled delivery or currency obligation, if still open.
        [[nodiscard]] std::optional<LifecycleDueObligation> obligation(
                const LifecycleEventKey &id) const;

        /// Borrows an applied lifecycle event for exact audit or correction preparation.
        [[nodiscard]] const InstrumentLifecycleEvent *lifecycle_event(
                const LifecycleEventKey &id) const & noexcept;
        [[nodiscard]] const InstrumentLifecycleEvent *lifecycle_event(LifecycleEventKey) const && = delete;

        /// Borrows the immutable posting plan committed for a lifecycle revision.
        [[nodiscard]] const LifecyclePostingPlan *lifecycle_plan(
                const LifecycleEventKey &id) const & noexcept;
        [[nodiscard]] const LifecyclePostingPlan *lifecycle_plan(LifecycleEventKey) const && = delete;

        /**
         * @brief Atomically applies a prepared instrument lifecycle event.
         * @param event Source-revision record that identifies the transaction.
         * @param plan Side-effect-free position, cash, receivable, and obligation intents.
         * @param applied_at Replay time at which the event became actionable.
         * @return `Applied`, `AlreadyApplied` for an exact retry, or a typed validation error.
         * @throws std::bad_alloc If staging or audit storage cannot be allocated.
         *
         * The ledger validates and stages every posting before changing state.
         * A failure leaves cash, positions, due balances, and event history unchanged.
         */
        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_event(const InstrumentLifecycleEvent &event,
                              const LifecyclePostingPlan &plan);

        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_event(const InstrumentLifecycleEvent &event,
                              const LifecyclePostingPlan &plan,
                              MarketTimestamp applied_at);

        /**
         * @brief Commits prepared model state inside the lifecycle transaction.
         * @param event Source revision to apply.
         * @param plan Side-effect-free ledger postings.
         * @param applied_at Replay time at which the event became actionable.
         * @param finalize No-throw callback that commits the model's staged state.
         * @return `Applied`, `AlreadyApplied`, or the unchanged-state failure.
         *
         * `finalize` runs under the ledger mutation guard only after a newly
         * applied event commits. Exact retries do not commit a second proposal.
         */
        template <typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &>
        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_event(const InstrumentLifecycleEvent &event,
                              const LifecyclePostingPlan &plan, const MarketTimestamp applied_at,
                              const Finalize &finalize) {
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_lifecycle_transaction(event, plan, applied_at, nullptr, [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

        /**
         * @brief Applies lifecycle postings after validating affected asset quantity scales.
         * @param event Lifecycle source revision being applied.
         * @param plan Prepared atomic position, cash, receivable, and obligation changes.
         * @param applied_at Replay time at which the event is actionable.
         * @param terms Catalog used to validate asset legs against their destination instruments.
         * @return Applied, AlreadyApplied, or an unchanged-state validation error.
         */
        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_event(const InstrumentLifecycleEvent &event,
                              const LifecyclePostingPlan &plan, MarketTimestamp applied_at,
                              const InstrumentTermsCatalog &terms) {
            return apply_lifecycle_transaction(event, plan, applied_at, &terms);
        }

        /**
         * @brief Applies a lifecycle transaction with point-in-time asset quantity validation.
         * @param event Lifecycle source revision being applied.
         * @param plan Prepared atomic posting plan.
         * @param applied_at Replay time at which the event is actionable.
         * @param terms Catalog used to validate every asset leg's quantity scale.
         * @param finalize No-throw callback committed with the ledger mutation.
         * @return Applied, AlreadyApplied, or a validation error with no state change.
         *
         * Asset obligations must use the quantity decimal scale of the affected
         * instrument's terms visible at this event's effective time.
         */
        template <typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &>
        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_event(const InstrumentLifecycleEvent &event,
                              const LifecyclePostingPlan &plan, const MarketTimestamp applied_at,
                              const InstrumentTermsCatalog &terms, const Finalize &finalize) {
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_lifecycle_transaction(event, plan, applied_at, &terms, [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

        /**
         * @brief Posts one fee or rebate against its currency balance.
         * @param fee Fee whose effective time is the current replay time.
         * @pre The caller posts the fee once, at `fee.posting_time`.
         * @return Success or the first owner, reentrancy, currency, scale, or range error.
         *
         * The cash balance is unchanged if validation fails. Replay applies
         * delayed fees before delivering their `FeePosting` event to strategy code.
         */
        [[nodiscard]] Result<void, TradePostingError> apply_fee(const FeePosting &fee) noexcept;

        /**
         * @brief Atomically posts fees for one order lifecycle event and finalizes its transition.
         * @param id Stable event identity used to make retries idempotent.
         * @param effective_at Market timestamp when the lifecycle event and its fees occurred.
         * @param applied_at Ledger timestamp when the fee postings are recorded.
         * @param fees Charges or rebates attributed to the accepted order or rejected submission.
         * @param finalize No-throw callback that commits order and fee-model state.
         * @return `Applied`, `AlreadyApplied` for identical event data, or the first validation failure.
         * @throws std::bad_alloc If staging or audit history cannot be allocated.
         *
         * @details All cash changes, event history, and `finalize` commit under one
         * ledger mutation guard. A rejected transaction leaves cash and history
         * unchanged. An exact retry does not invoke `finalize` a second time.
         */
        template <std::ranges::input_range FeeRange, typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &> &&
                     std::same_as<std::ranges::range_value_t<FeeRange>, FeePosting>
        [[nodiscard]] Result<OrderLifecycleFeePostingStatus, TradePostingError>
        apply_order_lifecycle_fees(const OrderLifecycleFeeEventId id, const MarketTimestamp effective_at,
                                   const MarketTimestamp applied_at,
                                   FeeRange &&fees,
                                   const Finalize &finalize) {
            std::vector<FeePosting> retained;
            if constexpr (std::same_as<std::remove_cvref_t<FeeRange>, std::vector<FeePosting>> &&
                          !std::is_lvalue_reference_v<FeeRange>) {
                retained = std::forward<FeeRange>(fees);
            } else {
                if constexpr (std::ranges::sized_range<FeeRange>) {
                    retained.reserve(std::ranges::size(fees));
                }
                for (const auto &fee : fees) {
                    retained.push_back(fee);
                }
            }
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_order_lifecycle_fee_transaction(id, effective_at, applied_at, std::move(retained), [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

        [[nodiscard]] Result<OrderLifecycleFeePostingStatus, TradePostingError>
        apply_order_lifecycle_fees(OrderLifecycleFeeEventId id, MarketTimestamp effective_at,
                                   MarketTimestamp applied_at,
                                   std::span<const FeePosting> fees);

        /**
         * @brief Atomically posts multiple lifecycle-fee events with one state transition.
         * @param events Stable event identities and their associated proposals.
         * @param applied_at Current simulated time for due postings.
         * @param finalize No-throw callback committing all related model and order state.
         * @return Applied, AlreadyApplied for an exact full-batch retry, or the first validation error.
         * @throws std::bad_alloc If event history or cash staging cannot be allocated.
         *
         * Either every event, due cash posting, and the finalizer commits, or none do.
         * A partially repeated batch is rejected to prevent split lifecycle transactions.
         */
        template <typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &>
        [[nodiscard]] Result<OrderLifecycleFeePostingStatus, TradePostingError>
        apply_order_lifecycle_fee_batches(std::vector<OrderLifecycleFeePostingBatch> events,
                                          const MarketTimestamp applied_at,
                                          const Finalize &finalize) {
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_order_lifecycle_fee_batch_transaction(std::move(events), applied_at, [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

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
                const Fill &fill, const CashPosting &posting);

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
                const Fill &fill, const CashPosting &posting, std::span<const FeePosting> fees);

        /**
         * @brief Atomically applies a fill, its fees, and lifecycle fees caused by that fill.
         * @param fill Accepted execution to record.
         * @param posting Signed trade cash linked to this execution.
         * @param fees Fees due at this execution and attributed to the filled order.
         * @param lifecycle_fees Fee batches for orders closed by this fill.
         * @param finalize Commits staged orders and fee-model state under the ledger guard.
         * @return Applied, AlreadyApplied for an identical full transaction, or the first failure.
         * @throws std::bad_alloc If cash staging or transaction history cannot be allocated.
         *
         * Trade cash, position, execution fees, lifecycle fees, order snapshots,
         * and model proposals share one commit boundary.
         */
        template <typename Finalize>
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &>
        [[nodiscard]] Result<TradePostingStatus, TradePostingError>
        apply_trade_with_lifecycle_fees(
                const Fill &fill, const CashPosting &posting, std::vector<FeePosting> fees,
                std::vector<OrderLifecycleFeePostingBatch> lifecycle_fees, const Finalize &finalize) {
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_trade_transaction(fill, posting, std::move(fees), std::move(lifecycle_fees), true, [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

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
            requires std::is_nothrow_invocable_v<const std::remove_cvref_t<Finalize> &> && std::same_as<std::ranges::range_value_t<FeeRange>, FeePosting>
        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade_with_fees(
                const Fill &fill, const CashPosting &posting, FeeRange &&fees,
                const Finalize &finalize) {
            std::vector<FeePosting> retained;
            if constexpr (std::same_as<std::remove_cvref_t<FeeRange>, std::vector<FeePosting>> &&
                          !std::is_lvalue_reference_v<FeeRange>) {
                retained = std::forward<FeeRange>(fees);
            } else {
                if constexpr (std::ranges::sized_range<FeeRange>) {
                    retained.reserve(std::ranges::size(fees));
                }
                for (const auto &fee : fees) {
                    retained.push_back(fee);
                }
            }
            using Callback = std::remove_cvref_t<Finalize>;
            return apply_trade_transaction(fill, posting, std::move(retained), {}, true, [](const void *context) noexcept { std::invoke(*static_cast<const Callback *>(context)); }, std::addressof(finalize));
        }

    private:
        struct PostedTrade {
            Fill fill;
            CashPosting posting;
            std::vector<FeePosting> fees;
            std::vector<OrderLifecycleFeeEventId> lifecycle_fee_ids;
            std::uint64_t accounting_sequence;
        };

        struct PostedLifecycleEvent {
            InstrumentLifecycleEvent event;
            MarketTimestamp applied_at;
            LifecyclePostingPlan plan;
            std::uint64_t accounting_sequence;
        };

        struct PostedOrderLifecycleFees {
            MarketTimestamp effective_at;
            std::vector<FeePosting> fees;
        };

        [[nodiscard]] Result<TradePostingStatus, TradePostingError> apply_trade_transaction(
                const Fill &fill, const CashPosting &posting, std::vector<FeePosting> fees,
                std::vector<OrderLifecycleFeePostingBatch> lifecycle_fees, bool require_execution_time,
                void (*finalize)(const void *) noexcept = nullptr, const void *finalize_context = nullptr);

        [[nodiscard]] Result<LifecyclePostingStatus, LifecycleTransactionError>
        apply_lifecycle_transaction(const InstrumentLifecycleEvent &event,
                                    const LifecyclePostingPlan &plan, MarketTimestamp applied_at,
                                    const InstrumentTermsCatalog *terms,
                                    void (*finalize)(const void *) noexcept = nullptr,
                                    const void *finalize_context = nullptr);

        [[nodiscard]] Result<OrderLifecycleFeePostingStatus, TradePostingError>
        apply_order_lifecycle_fee_transaction(OrderLifecycleFeeEventId id,
                                              MarketTimestamp effective_at, MarketTimestamp applied_at,
                                              std::vector<FeePosting> fees, void (*finalize)(const void *) noexcept = nullptr,
                                              const void *finalize_context = nullptr);

        [[nodiscard]] Result<OrderLifecycleFeePostingStatus, TradePostingError>
        apply_order_lifecycle_fee_batch_transaction(
                std::vector<OrderLifecycleFeePostingBatch> events, MarketTimestamp applied_at,
                void (*finalize)(const void *) noexcept = nullptr, const void *finalize_context = nullptr);

        const std::thread::id owner_{std::this_thread::get_id()};
        std::map<CurrencyId, CashBalance> cash_;
        std::vector<CashPosting> cash_transfers_;
        std::map<InstrumentId, Position> positions_;
        std::map<ExecutionId, PostedTrade> trades_;
        std::map<LifecycleEventKey, LifecycleReceivableBalance> receivables_;
        std::map<LifecycleEventKey, LifecycleDueObligation> obligations_;
        std::map<LifecycleEventKey, PostedLifecycleEvent> lifecycle_history_;
        std::map<OrderLifecycleFeeEventId, PostedOrderLifecycleFees> order_lifecycle_fee_history_;
        std::map<ExecutionId, LifecycleEventKey> fx_spot_execution_history_;
        std::vector<PositionAccountingTransition> position_transitions_;
        std::uint64_t accounting_sequence_{};
        bool mutation_active_{false};
    };

} // namespace orvyquant

#endif
