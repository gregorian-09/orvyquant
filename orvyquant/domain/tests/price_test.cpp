#include "orvyquant/domain/price.hpp"

#include <limits>
#include <type_traits>
#include <utility>

namespace {

    using orvyquant::Price;
    using orvyquant::PriceScale;

    template <typename T, typename = void>
    constexpr bool accepts_price = false;

    template <typename T>
    constexpr bool accepts_price<T, std::void_t<decltype(Price::from_scaled_units(std::declval<T>()))>> = true;

    template <typename T, typename = void>
    constexpr bool accepts_scale = false;

    template <typename T>
    constexpr bool accepts_scale<T, std::void_t<decltype(PriceScale::from_decimal_places(std::declval<T>()))>> = true;

    static_assert(PriceScale::from_decimal_places(0)->decimal_places() == 0);
    static_assert(PriceScale::from_decimal_places(2)->decimal_places() == 2);
    static_assert(PriceScale::from_decimal_places(18)->decimal_places() == 18);
    static_assert(!PriceScale::from_decimal_places(-1));
    static_assert(!PriceScale::from_decimal_places(19));
    static_assert(!PriceScale::from_decimal_places(256));
    static_assert(!PriceScale::from_decimal_places(std::uint64_t{1} << 32));
    static_assert(!PriceScale::from_decimal_places(std::numeric_limits<std::int64_t>::min()));
    static_assert(!accepts_scale<double> && !accepts_scale<bool>);

    constexpr auto min_units = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_units = std::numeric_limits<std::int64_t>::max();
    constexpr auto max_unsigned_units = static_cast<std::uint64_t>(max_units);

    static_assert(Price{}.scaled_units() == 0);
    static_assert(Price::from_scaled_units(-10205)->scaled_units() == -10205);
    static_assert(Price::from_scaled_units(min_units)->scaled_units() == min_units);
    static_assert(Price::from_scaled_units(max_unsigned_units)->scaled_units() == max_units);
    static_assert(!Price::from_scaled_units(max_unsigned_units + 1));
    static_assert(!Price::from_scaled_units(std::numeric_limits<std::uint64_t>::max()));
    static_assert(!accepts_price<double> && !accepts_price<bool>);

}  // namespace

int main() {}
