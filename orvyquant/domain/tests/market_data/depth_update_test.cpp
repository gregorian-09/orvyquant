#include "orvyquant/domain/headers/market_data/depth_update.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::BookSide;
    using orvyquant::DepthUpdate;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr auto price = Price::from_scaled_units(10205).value();
    constexpr auto sixty = Quantity::from_scaled_units(60).value();
    constexpr DepthUpdate ask{BookSide::Ask, price, sixty};

    static_assert(ask.side() == BookSide::Ask);
    static_assert(ask.price().scaled_units() == 10205);
    static_assert(ask.displayed_size().scaled_units() == 60);
    static_assert(!ask.removes_level());
    static_assert(!std::is_default_constructible_v<DepthUpdate>);
    static_assert(std::is_nothrow_constructible_v<DepthUpdate, BookSide, Price, Quantity>);

    constexpr DepthUpdate remove_bid{BookSide::Bid, price, Quantity{}};
    static_assert(remove_bid.side() == BookSide::Bid);
    static_assert(remove_bid.price().scaled_units() == 10205);
    static_assert(remove_bid.removes_level());
    static_assert(DepthUpdate{BookSide::Ask, price, Quantity{}}.removes_level());

    constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_size = std::numeric_limits<std::uint64_t>::max();
    constexpr DepthUpdate extreme{
        BookSide::Bid,
        Price::from_scaled_units(min_price).value(),
        Quantity::from_scaled_units(max_size).value(),
    };
    static_assert(extreme.price().scaled_units() == min_price);
    static_assert(extreme.displayed_size().scaled_units() == max_size);
    static_assert(!extreme.removes_level());

}  // namespace

int main() {}
