#include "orvyquant/domain/headers/orders/trailing_stop_offset.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace {

    using namespace orvyquant;

    constexpr auto price(const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    }

    /// @brief Checks absolute offsets derive side-correct sell and buy thresholds.
    bool absolute_offsets_follow_favorable_extremes() {
        const auto offset = TrailingStopOffset::absolute(price(5));
        return offset &&
               offset->trigger_level(price(100), OrderSide::Sell) == price(95) &&
               offset->trigger_level(price(100), OrderSide::Buy) == price(105);
    }

    /// @brief Checks rational percentage thresholds use exact integer crossing
    /// boundaries.
    bool percentage_offsets_round_away_from_the_watermark() {
        const auto offset = TrailingStopOffset::percentage(1, 100);
        return offset &&
               offset->trigger_level(price(10'005), OrderSide::Sell) ==
                       price(9'904) &&
               offset->trigger_level(price(10'005), OrderSide::Buy) ==
                       price(10'106) &&
               offset->trigger_level(price(-10'005), OrderSide::Sell) ==
                       price(-10'106) &&
               offset->trigger_level(price(-10'005), OrderSide::Buy) == price(-9'904);
    }

    /// @brief Rejects invalid offsets, sides, zero percentage references, and
    /// threshold overflow.
    bool invalid_and_unrepresentable_offsets_fail_cleanly() {
        const auto one = TrailingStopOffset::absolute(price(1));
        const auto percentage = TrailingStopOffset::percentage(1, 100);
        return !TrailingStopOffset::absolute(price(0)) &&
               !TrailingStopOffset::absolute(price(-1)) &&
               !TrailingStopOffset::percentage(0, 1) &&
               !TrailingStopOffset::percentage(1, 0) && one &&
               !one->trigger_level(
                       price(0),
                       static_cast<OrderSide>(255)) && // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange):
                                                       // deliberately invalid enum value
                                                       // tests runtime validation.
               percentage &&
               !percentage->trigger_level(price(0), OrderSide::Buy) && one &&
               !one->trigger_level(price(std::numeric_limits<std::int64_t>::min()),
                                   OrderSide::Sell) &&
               one &&
               !one->trigger_level(price(std::numeric_limits<std::int64_t>::max()),
                                   OrderSide::Buy);
    }

} // namespace

int main() {
    return absolute_offsets_follow_favorable_extremes() &&
                           percentage_offsets_round_away_from_the_watermark() &&
                           invalid_and_unrepresentable_offsets_fail_cleanly()
                   ? 0
                   : 1;
}
