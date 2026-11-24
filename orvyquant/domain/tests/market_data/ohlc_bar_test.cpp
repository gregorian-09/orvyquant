#include "orvyquant/domain/headers/market_data/ohlc_bar.hpp"

#include <cstdint>
#include <limits>

namespace {

    using orvyquant::OhlcBar;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr Price price(const std::int64_t units) {
        return Price::from_scaled_units(units).value();
    }

    constexpr OhlcBar bar{
        .open = price(10200),
        .high = price(10210),
        .low = price(10195),
        .close = price(10205),
        .volume = Quantity::from_scaled_units(600).value(),
    };
    static_assert(bar.has_consistent_prices());
    static_assert(bar.volume && bar.volume->scaled_units() == 600);

    constexpr OhlcBar at_bounds{
        .open = bar.low,
        .high = bar.high,
        .low = bar.low,
        .close = bar.high,
        .volume = Quantity{},
    };
    static_assert(at_bounds.has_consistent_prices());
    static_assert(at_bounds.volume && at_bounds.volume->scaled_units() == 0);

    constexpr OhlcBar flat{
        .open = price(-100),
        .high = price(-100),
        .low = price(-100),
        .close = price(-100),
        .volume = {},
    };
    static_assert(flat.has_consistent_prices() && !flat.volume);

    constexpr bool rejects_inconsistent_ranges() {
        auto invalid = bar;
        invalid.open = price(10194);
        if (invalid.has_consistent_prices()) {
            return false;
        }
        invalid = bar;
        invalid.close = price(10211);
        if (invalid.has_consistent_prices()) {
            return false;
        }
        invalid = bar;
        invalid.low = bar.high;
        invalid.high = bar.low;
        return !invalid.has_consistent_prices();
    }
    static_assert(rejects_inconsistent_ranges());

    constexpr auto lowest = price(std::numeric_limits<std::int64_t>::min());
    constexpr auto highest = price(std::numeric_limits<std::int64_t>::max());
    constexpr OhlcBar extreme{
        .open = lowest,
        .high = highest,
        .low = lowest,
        .close = highest,
        .volume = {},
    };
    static_assert(extreme.has_consistent_prices());

}  // namespace

int main() {}
