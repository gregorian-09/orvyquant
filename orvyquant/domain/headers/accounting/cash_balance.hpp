#ifndef ORVYQUANT_DOMAIN_CASH_BALANCE_HPP
#define ORVYQUANT_DOMAIN_CASH_BALANCE_HPP

#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/result.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Reasons a cash movement could not be applied.
    enum class CashBalanceError : std::uint8_t {
        CurrencyMismatch,  ///< The movement uses a different currency ID.
        ScaleMismatch,     ///< The movement uses a different decimal scale.
        AmountOutOfRange,  ///< The resulting balance exceeds the signed 64-bit range.
    };

    /**
     * @brief Tracks signed cash in one currency and at one decimal scale.
     *
     * The opening amount defines the units for subsequent movements. An
     * account can hold separate balances in multiple currencies. The caller
     * handles conversion, rounding, posting order, and buying-power rules.
     */
    class CashBalance {
    public:
        /// Opens the balance with the given amount, currency ID, and scale.
        explicit constexpr CashBalance(const Money opening) noexcept
            : balance_{opening} {}

        /// Returns the current signed amount in the opening currency and scale.
        [[nodiscard]] constexpr Money amount() const noexcept {
            return balance_;
        }

        /**
         * @brief Adds a signed cash movement. Positive amounts credit cash.
         * @param delta Amount in the balance's currency and scale.
         * @return Success or an error, with the balance unchanged on failure.
         */
        [[nodiscard]] constexpr Result<void, CashBalanceError> apply_cash(const Money delta) noexcept {
            return update(delta, balance_.checked_add(delta));
        }

        /**
         * @brief Applies the signed amount recorded in a cash posting.
         * @param posting Movement in the balance's currency and scale.
         * @pre The caller applies each posting once at its effective ledger time.
         * @return Success or an error, with the balance unchanged on failure.
         */
        [[nodiscard]] constexpr Result<void, CashBalanceError> apply_posting(
            const CashPosting& posting) noexcept {
            return apply_cash(posting.amount);
        }

        /**
         * @brief Subtracts the signed fee amount. A rebate credits cash.
         * @param fee Posting to apply in the balance's currency and scale.
         * @pre The caller applies the fee once at its effective posting time.
         * @return Success or an error, with the balance unchanged on failure.
         */
        [[nodiscard]] constexpr Result<void, CashBalanceError> apply_fee(const FeePosting& fee) noexcept {
            return update(fee.amount, balance_.checked_subtract(fee.amount));
        }

    private:
        [[nodiscard]] constexpr Result<void, CashBalanceError> update(
            const Money movement, const std::optional<Money>& next) noexcept {
            using Outcome = Result<void, CashBalanceError>;
            if (next) {
                balance_ = *next;
                return Outcome::success();
            }
            if (movement.currency_id() != balance_.currency_id()) {
                return Outcome::failure(CashBalanceError::CurrencyMismatch);
            }
            if (movement.decimal_places() != balance_.decimal_places()) {
                return Outcome::failure(CashBalanceError::ScaleMismatch);
            }
            return Outcome::failure(CashBalanceError::AmountOutOfRange);
        }

        Money balance_;
    };

    static_assert(sizeof(CashBalance) == sizeof(Money));
    static_assert(std::is_trivially_copyable_v<CashBalance>);

}  // namespace orvyquant

#endif
