#include "orvyquant/domain/headers/market_data/bar_event.hpp"

#include <chrono>
#include <type_traits>

namespace {

    using orvyquant::BarEvent;
    using orvyquant::BarInterval;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OhlcBar;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{42};
    constexpr MarketTimestamp start{0ns};
    constexpr MarketTimestamp end{1min};
    constexpr auto interval = BarInterval::from_bounds(start, end).value();
    constexpr OhlcBar bar{
        .open = Price::from_scaled_units(10200).value(),
        .high = Price::from_scaled_units(10210).value(),
        .low = Price::from_scaled_units(10195).value(),
        .close = Price::from_scaled_units(10205).value(),
        .volume = Quantity::from_scaled_units(600).value(),
    };

    static_assert(!BarEvent::from_observation(instrument, interval, start, bar));
    static_assert(!BarEvent::from_observation(instrument, interval, end - 1ns, bar));

    constexpr auto on_close = BarEvent::from_observation(instrument, interval, end, bar);
    static_assert(on_close && on_close->available_at() == end);
    static_assert(on_close->interval().start() == start && on_close->interval().end() == end);
    static_assert(on_close->instrument_id() == instrument);
    static_assert(on_close->bar().close.scaled_units() == 10205);
    static_assert(on_close->bar().volume && on_close->bar().volume->scaled_units() == 600);

    constexpr auto delayed = BarEvent::from_observation(instrument, interval, end + 2ms, bar);
    static_assert(delayed && delayed->available_at() == end + 2ms);
    static_assert(!std::is_default_constructible_v<BarEvent>);
    static_assert(noexcept(BarEvent::from_observation(instrument, interval, end, bar)));

    constexpr bool owns_and_preserves_the_observation() {
        auto input = bar;
        input.close = Price::from_scaled_units(10212).value();
        const auto event = BarEvent::from_observation(instrument, interval, end, input);
        input = bar;
        return event && event->bar().close.scaled_units() == 10212 &&
               !event->bar().has_consistent_prices();
    }

    static_assert(owns_and_preserves_the_observation());

}  // namespace

int main() {}
