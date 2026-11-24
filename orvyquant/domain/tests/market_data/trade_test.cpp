#include "orvyquant/domain/headers/market_data/trade.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::Trade;

    constexpr Trade price_only{
        .price = Price::from_scaled_units(10205).value(),
        .size = {},
    };
    static_assert(!price_only.size && price_only.price.scaled_units() == 10205);

    constexpr Trade reported_zero{.price = price_only.price, .size = Quantity{}};
    static_assert(reported_zero.size && reported_zero.size->scaled_units() == 0);

    constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_size = std::numeric_limits<std::uint64_t>::max();
    constexpr Trade extreme{
        .price = Price::from_scaled_units(min_price).value(),
        .size = Quantity::from_scaled_units(max_size).value(),
    };
    static_assert(extreme.price.scaled_units() == min_price);
    static_assert(extreme.size && extreme.size->scaled_units() == max_size);
    static_assert(std::is_nothrow_copy_constructible_v<Trade>);

}  // namespace

int main() {}
