#include "orvyquant/domain/headers/accounting/cash_balance.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace {

    using orvyquant::CashBalance;
    using orvyquant::CashBalanceError;
    using orvyquant::CurrencyId;
    using orvyquant::FeeCategoryId;
    using orvyquant::FeePosting;
    using orvyquant::Money;
    using orvyquant::OrderId;
    using orvyquant::Result;

    using Limits = std::numeric_limits<std::int64_t>;
    constexpr CurrencyId eur{7};
    constexpr CurrencyId gbp{8};

    template <typename Outcome>
    constexpr auto must_value(Outcome &&outcome) {
        if (!outcome.has_value()) {
            throw "test fixture expected a valid value";
        }
        return std::forward<Outcome>(outcome).value();
    }

    constexpr Money euros(const std::int64_t cents) {
        return must_value(Money::from_scaled_units(eur, cents, 2));
    }

    constexpr FeePosting fee(const Money amount) noexcept {
        return {
                .amount = amount,
                .posting_time = {},
                .attribution = OrderId{42},
                .category_id = FeeCategoryId{1},
        };
    }

    constexpr bool has_amount(const CashBalance &balance, const Money expected) noexcept {
        const auto actual = balance.amount();
        return actual.scaled_units() == expected.scaled_units() &&
               actual.currency_id() == expected.currency_id() &&
               actual.decimal_places() == expected.decimal_places();
    }

    constexpr bool rejected(const Result<void, CashBalanceError> &result,
                            const CashBalanceError error) {
        return !result && result.error() == error;
    }

    constexpr bool eur_balance_applies_trade_fee_and_rebate() {
        CashBalance balance{euros(100'000)};
        return balance.apply_cash(euros(-20'000)) &&
               balance.amount().scaled_units() == 80'000 &&
               balance.apply_fee(fee(euros(125))) &&
               balance.amount().scaled_units() == 79'875 &&
               balance.apply_fee(fee(euros(-20))) &&
               balance.amount().scaled_units() == 79'895 &&
               balance.apply_fee(fee(euros(0))) &&
               balance.amount().scaled_units() == 79'895 &&
               balance.amount().currency_id() == eur &&
               balance.amount().decimal_places() == 2;
    }

    constexpr bool can_hold_currency_with_a_different_scale() {
        constexpr CurrencyId jpy{9};
        constexpr auto opening = must_value(Money::from_scaled_units(jpy, 10'000, 0));
        constexpr auto charge = must_value(Money::from_scaled_units(jpy, 125, 0));
        CashBalance balance{opening};
        return balance.apply_fee(fee(charge)) && balance.amount().scaled_units() == 9'875 &&
               balance.amount().currency_id() == jpy && balance.amount().decimal_places() == 0;
    }

    constexpr bool rejects_incompatible_units_without_mutation() {
        constexpr auto pounds = must_value(Money::from_scaled_units(gbp, 100, 2));
        constexpr auto mills = must_value(Money::from_scaled_units(eur, 100, 3));
        constexpr auto opening = euros(10'000);
        CashBalance balance{opening};
        return rejected(balance.apply_cash(pounds), CashBalanceError::CurrencyMismatch) &&
               has_amount(balance, opening) &&
               rejected(balance.apply_fee(fee(pounds)), CashBalanceError::CurrencyMismatch) &&
               has_amount(balance, opening) &&
               rejected(balance.apply_cash(mills), CashBalanceError::ScaleMismatch) &&
               has_amount(balance, opening) &&
               rejected(balance.apply_fee(fee(mills)), CashBalanceError::ScaleMismatch) &&
               has_amount(balance, opening);
    }

    constexpr bool rejects_arithmetic_out_of_range() {
        CashBalance high{euros(Limits::max() - 1)};
        CashBalance low{euros(Limits::min() + 1)};
        if (!high.apply_cash(euros(1)) || !low.apply_fee(fee(euros(1)))) {
            return false;
        }

        constexpr auto maximum = euros(Limits::max());
        constexpr auto minimum = euros(Limits::min());
        return rejected(high.apply_cash(euros(1)), CashBalanceError::AmountOutOfRange) &&
               has_amount(high, maximum) &&
               rejected(low.apply_cash(euros(-1)), CashBalanceError::AmountOutOfRange) &&
               has_amount(low, minimum) &&
               rejected(high.apply_fee(fee(euros(-1))), CashBalanceError::AmountOutOfRange) &&
               has_amount(high, maximum) &&
               rejected(low.apply_fee(fee(euros(1))), CashBalanceError::AmountOutOfRange) &&
               has_amount(low, minimum);
    }

    constexpr bool handles_minimum_signed_rebate() {
        constexpr auto rebate = fee(euros(Limits::min()));
        constexpr auto zero_amount = euros(0);
        CashBalance negative{euros(-1)};
        CashBalance zero{zero_amount};
        return negative.apply_fee(rebate) &&
               has_amount(negative, euros(Limits::max())) &&
               rejected(zero.apply_fee(rebate), CashBalanceError::AmountOutOfRange) &&
               has_amount(zero, zero_amount);
    }

    constexpr bool cash_balance_can_go_negative() {
        CashBalance balance{euros(0)};
        return balance.apply_fee(fee(euros(1))) && balance.amount().scaled_units() == -1 &&
               balance.apply_cash(euros(2)) && balance.amount().scaled_units() == 1;
    }

    static_assert(eur_balance_applies_trade_fee_and_rebate());
    static_assert(can_hold_currency_with_a_different_scale());
    static_assert(rejects_incompatible_units_without_mutation());
    static_assert(rejects_arithmetic_out_of_range());
    static_assert(handles_minimum_signed_rebate());
    static_assert(cash_balance_can_go_negative());
    static_assert(!std::is_default_constructible_v<CashBalance>);

} // namespace

int main() {}
