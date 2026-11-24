#include "orvyquant/domain/headers/accounting/cash_balance.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <type_traits>
#include <variant>

namespace {

    using orvyquant::CashBalance;
    using orvyquant::CashBalanceError;
    using orvyquant::CashPosting;
    using orvyquant::CashTransferId;
    using orvyquant::CurrencyId;
    using orvyquant::ExecutionId;
    using orvyquant::MarketTimestamp;
    using orvyquant::Money;

    constexpr CurrencyId eur{7};
    constexpr auto zero = Money::from_scaled_units(eur, 0, 2).value();
    constexpr CashTransferId transfer{42};
    constexpr ExecutionId execution{42};
    constexpr MarketTimestamp deposit_time{std::chrono::seconds{10}};
    constexpr MarketTimestamp settlement_time{std::chrono::seconds{20}};

    constexpr CashPosting deposit{
        .amount = Money::from_scaled_units(eur, 100'000, 2).value(),
        .source = transfer,
        .posting_time = deposit_time,
    };
    constexpr CashPosting settlement{
        .amount = Money::from_scaled_units(eur, -20'000, 2).value(),
        .source = execution,
        .posting_time = settlement_time,
    };

    static_assert(std::get<CashTransferId>(deposit.source) == transfer);
    static_assert(std::get<ExecutionId>(settlement.source) == execution);
    static_assert(deposit.posting_time == deposit_time && settlement.posting_time == settlement_time);
    static_assert(!std::is_default_constructible_v<CashPosting>);

    constexpr bool applies_a_transfer_and_trade_settlement(const std::int64_t unit) {
        CashBalance balance{zero};
        auto credit = deposit;
        credit.amount = Money::from_scaled_units(eur, 100'000 * unit, 2).value();
        return balance.apply_posting(credit) && balance.amount().scaled_units() == 100'000 &&
               balance.apply_posting(settlement) && balance.amount().scaled_units() == 80'000 &&
               balance.amount().currency_id() == eur && balance.amount().decimal_places() == 2;
    }

    constexpr bool rejects_posting_without_mutation(const Money opening, const Money movement,
                                                    const CashBalanceError error) {
        const CashPosting posting{
            .amount = movement,
            .source = transfer,
            .posting_time = deposit_time,
        };
        CashBalance balance{opening};
        const auto result = balance.apply_posting(posting);
        const auto unchanged = balance.amount();
        return !result && result.error() == error &&
               unchanged.scaled_units() == opening.scaled_units() &&
               unchanged.currency_id() == opening.currency_id() &&
               unchanged.decimal_places() == opening.decimal_places();
    }

    static_assert(applies_a_transfer_and_trade_settlement(1));

}  // namespace

int main() {
    // Keep the posting inputs dependent on a runtime read in optimized builds.
    const volatile std::uint32_t runtime_unit = 1;
    const std::uint32_t unit = runtime_unit;
    if (!applies_a_transfer_and_trade_settlement(unit)) {
        std::fputs("Cash transfer or settlement produced an unexpected balance\n", stderr);
        return 1;
    }

    const auto gbp = CurrencyId{static_cast<std::uint32_t>(eur) + unit};
    const auto foreign = Money::from_scaled_units(gbp, unit, 2).value();
    const auto finer_scale = Money::from_scaled_units(eur, unit, 2 + unit).value();
    if (!rejects_posting_without_mutation(deposit.amount, foreign, CashBalanceError::CurrencyMismatch) ||
        !rejects_posting_without_mutation(deposit.amount, finer_scale, CashBalanceError::ScaleMismatch)) {
        std::fputs("Posting with incompatible units did not preserve the balance\n", stderr);
        return 1;
    }

    using Limits = std::numeric_limits<std::int64_t>;
    constexpr auto maximum = Money::from_scaled_units(eur, Limits::max(), 2).value();
    constexpr auto minimum = Money::from_scaled_units(eur, Limits::min(), 2).value();
    const auto credit = Money::from_scaled_units(eur, unit, 2).value();
    const auto debit = Money::from_scaled_units(eur, -static_cast<std::int64_t>(unit), 2).value();
    if (!rejects_posting_without_mutation(maximum, credit, CashBalanceError::AmountOutOfRange) ||
        !rejects_posting_without_mutation(minimum, debit, CashBalanceError::AmountOutOfRange)) {
        std::fputs("Posting beyond a signed limit did not preserve the balance\n", stderr);
        return 1;
    }
}
