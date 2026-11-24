#include "orvyquant/domain/headers/market_data/top_of_book.hpp"

#include <cstdint>
#include <limits>

namespace {

    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::QuoteSide;
    using orvyquant::SpreadState;
    using orvyquant::TopOfBook;

    constexpr auto lower = Price::from_scaled_units(10200).value();
    constexpr auto higher = Price::from_scaled_units(10205).value();
    constexpr auto known_size = Quantity::from_scaled_units(100).value();
    constexpr QuoteSide bid{.price = lower, .displayed_size = known_size};
    constexpr QuoteSide ask{.price = higher, .displayed_size = {}};
    constexpr TopOfBook quote{.bid = bid, .ask = ask};

    static_assert(quote.spread_state() == SpreadState::Positive);
    static_assert(quote.bid->displayed_size->scaled_units() == 100);
    static_assert(!quote.ask->displayed_size);
    static_assert(TopOfBook{.bid = ask, .ask = bid}.spread_state() == SpreadState::Crossed);
    static_assert(TopOfBook{.bid = bid, .ask = bid}.spread_state() == SpreadState::Locked);
    static_assert(TopOfBook{.bid = bid, .ask = {}}.spread_state() == SpreadState::Incomplete);
    static_assert(TopOfBook{.bid = {}, .ask = ask}.spread_state() == SpreadState::Incomplete);
    static_assert(TopOfBook{}.spread_state() == SpreadState::Incomplete);

    constexpr auto min_price =
        Price::from_scaled_units(std::numeric_limits<std::int64_t>::min()).value();
    constexpr auto max_price =
        Price::from_scaled_units(std::numeric_limits<std::int64_t>::max()).value();
    constexpr QuoteSide minimum{.price = min_price, .displayed_size = Quantity{}};
    constexpr QuoteSide maximum{.price = max_price, .displayed_size = {}};
    static_assert(TopOfBook{.bid = minimum, .ask = maximum}.spread_state() == SpreadState::Positive);
    static_assert(TopOfBook{.bid = maximum, .ask = minimum}.spread_state() == SpreadState::Crossed);
    static_assert(minimum.displayed_size && minimum.displayed_size->scaled_units() == 0);

}  // namespace

int main() {}
