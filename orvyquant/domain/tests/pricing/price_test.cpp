#include "orvyquant/domain/headers/pricing/price.hpp"

#include <limits>

namespace {

    using orvyquant::Price;
    using orvyquant::PriceScale;

    template <typename T>
    concept AcceptsPrice = requires(T input) { Price::from_scaled_units(input); };

    template <typename T>
    concept AcceptsScale = requires(T input) { PriceScale::from_decimal_places(input); };

    static_assert(PriceScale::from_decimal_places(0)->decimal_places() == 0);
    static_assert(PriceScale::from_decimal_places(2)->decimal_places() == 2);
    static_assert(PriceScale::from_decimal_places(18)->decimal_places() == 18);
    static_assert(!PriceScale::from_decimal_places(-1));
    static_assert(!PriceScale::from_decimal_places(19));
    static_assert(!PriceScale::from_decimal_places(256));
    static_assert(!PriceScale::from_decimal_places(std::uint64_t{1} << 32));
    static_assert(!PriceScale::from_decimal_places(std::numeric_limits<std::int64_t>::min()));
    static_assert(!AcceptsScale<double> && !AcceptsScale<bool>);

    constexpr auto min_units = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_units = std::numeric_limits<std::int64_t>::max();
    constexpr auto max_unsigned_units = static_cast<std::uint64_t>(max_units);

    static_assert(Price{}.scaled_units() == 0);
    static_assert(Price::from_scaled_units(-10205)->scaled_units() == -10205);
    static_assert(Price::from_scaled_units(min_units)->scaled_units() == min_units);
    static_assert(Price::from_scaled_units(max_unsigned_units)->scaled_units() == max_units);
    static_assert(!Price::from_scaled_units(max_unsigned_units + 1));
    static_assert(!Price::from_scaled_units(std::numeric_limits<std::uint64_t>::max()));
    static_assert(!AcceptsPrice<double> && !AcceptsPrice<bool>);

}  // namespace

int main() {}
