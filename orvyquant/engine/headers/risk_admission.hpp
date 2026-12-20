#ifndef ORVYQUANT_ENGINE_HEADERS_RISK_ADMISSION_HPP
#define ORVYQUANT_ENGINE_HEADERS_RISK_ADMISSION_HPP

#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

#include <functional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    namespace detail {
        class ExecutionReplayState;
    }

    /**
     * @brief Borrowed, read-only view of authoritative admission-time state.
     *
     * The view is valid only during one hard-risk evaluation. Iteration does
     * not copy portfolio records. A configured replay maintains a live-order
     * index, so visiting orders does not scan terminal order history.
     */
    class ExecutionRiskSnapshot {
    public:
        /// Returns the simulated instant represented by this view.
        [[nodiscard]] MarketTimestamp as_of() const noexcept { return as_of_; }

        /// Returns the committed cash balance for a currency, if accounting is enabled.
        [[nodiscard]] std::optional<Money> cash(const CurrencyId currency_id) const noexcept {
            return ledger_ != nullptr ? ledger_->cash(currency_id) : std::nullopt;
        }

        /// Returns the committed position for an instrument, if accounting is enabled.
        [[nodiscard]] std::optional<Position> position(const InstrumentId instrument_id) const noexcept {
            return ledger_ != nullptr ? ledger_->position(instrument_id) : std::nullopt;
        }

        /// Returns the current order state for an accepted order ID.
        [[nodiscard]] std::optional<WorkingOrder> order(const OrderId order_id) const noexcept {
            return orders_ != nullptr ? orders_->find(order_id) : std::nullopt;
        }

        /**
         * @brief Visits live orders, including pending-cancel and contingent orders.
         * @tparam Visitor Non-throwing callback receiving submission ID and order.
         * @param visitor Read-only callback invoked in acceptance order.
         */
        template <typename Visitor>
            requires std::is_nothrow_invocable_v<Visitor &, const OrderSubmissionId &, const WorkingOrder &>
        [[nodiscard]] bool visit_live_orders(Visitor &&visitor) const noexcept {
            if (orders_ == nullptr) {
                return false;
            }
            orders_->visit_live_orders(std::forward<Visitor>(visitor));
            return true;
        }

        /**
         * @brief Visits committed positions in instrument-ID order.
         * @tparam Visitor Non-throwing callback receiving instrument and position.
         * @param visitor Read-only callback invoked once per open position.
         * @return False when accounting is unavailable or the owner-thread check fails.
         */
        template <typename Visitor>
            requires std::is_nothrow_invocable_v<Visitor &, const InstrumentId &, const Position &>
        [[nodiscard]] bool visit_positions(Visitor &&visitor) const noexcept {
            return ledger_ != nullptr && ledger_->visit_positions(std::forward<Visitor>(visitor));
        }

        /**
         * @brief Visits committed currency balances in currency-ID order.
         * @tparam Visitor Non-throwing callback receiving currency and amount.
         * @param visitor Read-only callback invoked once per opened currency.
         * @return False when accounting is unavailable or the owner-thread check fails.
         */
        template <typename Visitor>
            requires std::is_nothrow_invocable_v<Visitor &, const CurrencyId &, Money>
        [[nodiscard]] bool visit_cash_balances(Visitor &&visitor) const noexcept {
            return ledger_ != nullptr && ledger_->visit_cash_balances(std::forward<Visitor>(visitor));
        }

    private:
        friend class detail::ExecutionReplayState;

        ExecutionRiskSnapshot(const MarketTimestamp as_of, const PortfolioLedger *ledger,
                              const OrderSubmissions *orders) noexcept
            : as_of_{as_of}, ledger_{ledger}, orders_{orders} {}

        MarketTimestamp as_of_;
        const PortfolioLedger *ledger_{};
        const OrderSubmissions *orders_{};
    };

    /**
     * @brief Accepted order receipt paired with its hard-risk outcome.
     *
     * A reduced decision describes the effective quantity submitted to the
     * order registry. An allowed decision preserves the caller's validated
     * quantity. A rejected decision is returned as `RiskSubmissionError` and
     * never appears in this receipt.
     */
    struct RiskSubmissionReceipt : OrderSubmissionReceipt {
        RiskGateDecision decision; ///< Hard-risk decision for the accepted request.
    };

    /**
     * @brief Failure of a risk-aware order submission.
     *
     * `OrderSubmissionError` reports ordinary admission failures.
     * `HardRiskGateError` reports malformed constraints or evaluation failure.
     * A `RiskGateDecision` alternative is a hard-risk rejection and retains its
     * diagnostics. Risk failures do not record a submission or consume an ID.
     */
    using RiskSubmissionError =
            std::variant<OrderSubmissionError, HardRiskGateError, RiskGateDecision>;

    using RiskSubmissionResult = Result<RiskSubmissionReceipt, RiskSubmissionError>;

} // namespace orvyquant

#endif
