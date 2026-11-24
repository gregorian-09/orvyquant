#include "orvyquant/domain/headers/common/quantity.hpp"

#include <cstdint>
#include <limits>

namespace {

    using orvyquant::Quantity;

    template <typename T>
    concept AcceptsQuantity = requires(T input) { Quantity::from_scaled_units(input); };

    static_assert(AcceptsQuantity<std::uint64_t> && AcceptsQuantity<int>);
    static_assert(!AcceptsQuantity<bool> && !AcceptsQuantity<double>);
    static_assert(Quantity{}.scaled_units() == 0);
    static_assert(Quantity::from_scaled_units(0)->scaled_units() == 0);
    static_assert(!Quantity::from_scaled_units(-1));
    static_assert(!Quantity::from_scaled_units(std::numeric_limits<std::int64_t>::min()));

    constexpr auto limit = std::numeric_limits<std::uint64_t>::max();
    constexpr auto max_quantity = Quantity::from_scaled_units(limit).value();
    constexpr auto almost_max = Quantity::from_scaled_units(limit - 1).value();
    constexpr auto one = Quantity::from_scaled_units(1).value();

    static_assert(max_quantity.scaled_units() == limit);
    static_assert(almost_max.checked_add(one)->scaled_units() == limit);
    static_assert(max_quantity.checked_add(Quantity{})->scaled_units() == limit);
    static_assert(!max_quantity.checked_add(one));
    static_assert(max_quantity.checked_subtract(max_quantity)->scaled_units() == 0);
    static_assert(max_quantity.checked_subtract(one)->scaled_units() == limit - 1);
    static_assert(!Quantity{}.checked_subtract(one));

}  // namespace

int main() {
    const auto order_size = Quantity::from_scaled_units(80).value();
    const auto first_fill = Quantity::from_scaled_units(30).value();
    const auto second_fill = Quantity::from_scaled_units(50).value();
    const auto total_filled = first_fill.checked_add(second_fill);
    if (!total_filled) {
        return 1;
    }
    const auto remaining = order_size.checked_subtract(*total_filled);
    return remaining && remaining->scaled_units() == 0 ? 0 : 1;
}
