#include "orvyquant/domain/headers/accounting/money.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace {

    using orvyquant::CurrencyId;
    using orvyquant::Money;

    template <typename Currency, typename Units, typename Scale>
    concept AcceptsMoney = requires(Currency currency, Units units, Scale scale) {
        Money::from_scaled_units(currency, units, scale);
    };

    static_assert(AcceptsMoney<CurrencyId, int, unsigned int>);
    static_assert(!AcceptsMoney<CurrencyId, bool, int>);
    static_assert(!AcceptsMoney<CurrencyId, double, int>);
    static_assert(!AcceptsMoney<CurrencyId, int, bool>);
    static_assert(!AcceptsMoney<CurrencyId, int, double>);
    static_assert(!AcceptsMoney<std::uint32_t, int, int>);

    constexpr CurrencyId usd{1};
    constexpr CurrencyId eur{2};
    using Limits = std::numeric_limits<std::int64_t>;

    template <typename Outcome>
    constexpr auto must_value(Outcome &&outcome) {
        if (!outcome.has_value()) {
            throw "test fixture expected a valid value";
        }
        return std::forward<Outcome>(outcome).value();
    }

    constexpr Money usd_cents(const std::int64_t units) {
        return must_value(Money::from_scaled_units(usd, units, 2));
    }

    constexpr auto charge = usd_cents(125);
    constexpr auto rebate = usd_cents(-25);
    static_assert(charge.currency_id() == usd && charge.decimal_places() == 2);
    static_assert(charge.scaled_units() == 125 && rebate.scaled_units() == -25);
    static_assert(Money::from_scaled_units(usd, 1U, 0U)->decimal_places() == 0);
    static_assert(Money::from_scaled_units(usd, 1U, 18U)->decimal_places() == 18);
    static_assert(!Money::from_scaled_units(usd, 1, -1));
    static_assert(!Money::from_scaled_units(usd, 1, 19));
    static_assert(!Money::from_scaled_units(usd, 1, 256));
    static_assert(!Money::from_scaled_units(usd, std::numeric_limits<std::uint64_t>::max(), 2));
    static_assert(Money::from_scaled_units(usd, static_cast<std::uint64_t>(Limits::max()), 2));
    static_assert(!std::is_default_constructible_v<Money>);

    constexpr auto sum = charge.checked_add(rebate);
    constexpr auto difference = charge.checked_subtract(rebate);
    static_assert(sum && sum->scaled_units() == 100);
    static_assert(sum->currency_id() == usd && sum->decimal_places() == 2);
    static_assert(difference && difference->scaled_units() == 150);
    static_assert(difference->currency_id() == usd && difference->decimal_places() == 2);

    constexpr auto other_currency = must_value(Money::from_scaled_units(eur, 125, 2));
    constexpr auto other_scale = must_value(Money::from_scaled_units(usd, 1250, 3));
    static_assert(!charge.checked_add(other_currency));
    static_assert(!charge.checked_add(other_scale));
    static_assert(!charge.checked_subtract(other_currency));
    static_assert(!charge.checked_subtract(other_scale));

    constexpr auto maximum = usd_cents(Limits::max());
    constexpr auto minimum = usd_cents(Limits::min());
    constexpr auto one = usd_cents(1);
    constexpr auto negative_one = usd_cents(-1);
    static_assert(!maximum.checked_add(one));
    static_assert(!minimum.checked_add(negative_one));
    static_assert(!maximum.checked_subtract(negative_one));
    static_assert(!minimum.checked_subtract(one));
    static_assert(!usd_cents(0).checked_subtract(minimum));
    static_assert(negative_one.checked_subtract(minimum)->scaled_units() == Limits::max());
    static_assert(minimum.checked_subtract(minimum)->scaled_units() == 0);
    static_assert(minimum.checked_add(maximum)->scaled_units() == -1);
    static_assert(usd_cents(Limits::max() - 1).checked_add(one)->scaled_units() == Limits::max());
    static_assert(usd_cents(Limits::min() + 1).checked_subtract(one)->scaled_units() == Limits::min());

} // namespace

int main() {}
