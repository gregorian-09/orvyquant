#include "orvyquant/domain/headers/instruments/tick_size.hpp"

#include <cstdint>
#include <limits>

namespace {

    using orvyquant::Price;
    using orvyquant::TickSize;

    constexpr auto tick = TickSize::from_increment(Price::from_scaled_units(5).value());
    static_assert(tick && tick->is_on_tick(Price::from_scaled_units(10205).value()));
    static_assert(!tick->is_on_tick(Price::from_scaled_units(10203).value()));
    static_assert(tick->is_on_tick(Price::from_scaled_units(-10205).value()));
    static_assert(!tick->is_on_tick(Price::from_scaled_units(-10203).value()));
    static_assert(tick->is_on_tick(Price{}));
    static_assert(!TickSize::from_increment(Price{}));
    static_assert(!TickSize::from_increment(Price::from_scaled_units(-1).value()));

    constexpr auto min_price =
        Price::from_scaled_units(std::numeric_limits<std::int64_t>::min()).value();
    constexpr auto unit_tick =
        TickSize::from_increment(Price::from_scaled_units(1).value()).value();
    static_assert(unit_tick.is_on_tick(min_price));
    static_assert(!tick->is_on_tick(min_price));

}  // namespace

int main() {}
