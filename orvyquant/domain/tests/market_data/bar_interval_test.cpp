#include "orvyquant/domain/headers/market_data/bar_interval.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <chrono>
#include <type_traits>

namespace {

    using orvyquant::BarInterval;
    using orvyquant::MarketEvent;
    using orvyquant::MarketTimestamp;
    using namespace std::chrono_literals;

    constexpr MarketTimestamp start{0ns};
    constexpr MarketTimestamp end{1min};
    constexpr auto bar = BarInterval::from_bounds(start, end).value();

    static_assert(std::is_same_v<decltype(MarketEvent::timestamp), MarketTimestamp>);
    static_assert(bar.start() == start && bar.end() == end);
    static_assert(bar.contains(start));
    static_assert(bar.contains(end - 1ns));
    static_assert(!bar.contains(start - 1ns));
    static_assert(!bar.contains(end));
    static_assert(!bar.contains(end + 1ns));
    static_assert(!bar.is_complete_at(end - 1ns));
    static_assert(bar.is_complete_at(end));
    static_assert(bar.is_complete_at(end + 1ns));
    static_assert(!BarInterval::from_bounds(start, start));
    static_assert(!BarInterval::from_bounds(end, start));

    constexpr auto adjacent = BarInterval::from_bounds(end, end + 1min).value();
    static_assert(adjacent.contains(end) && !bar.contains(end));
    static_assert(!adjacent.is_complete_at(end));

    constexpr auto extreme = BarInterval::from_bounds(MarketTimestamp::min(), MarketTimestamp::max());
    static_assert(extreme && extreme->contains(MarketTimestamp::min()));
    static_assert(!extreme->contains(MarketTimestamp::max()));
    static_assert(extreme->is_complete_at(MarketTimestamp::max()));

}  // namespace

int main() {}
