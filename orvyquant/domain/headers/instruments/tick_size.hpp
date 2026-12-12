#ifndef ORVYQUANT_DOMAIN_TICK_SIZE_HPP
#define ORVYQUANT_DOMAIN_TICK_SIZE_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /// A positive, fixed price increment on a grid anchored at zero.
    class TickSize {
    public:
        /**
         * @brief Creates a fixed tick size in the instrument's price scale.
         * @param increment The proposed increment in scaled price units.
         * @return The tick size, or `std::nullopt` for a nonpositive increment.
         */
        [[nodiscard]] static constexpr std::optional<TickSize> from_increment(
            const Price increment) noexcept {
            if (increment.scaled_units() <= 0) {
                return std::nullopt;
            }
            return TickSize{increment};
        }

        /**
         * @brief Tests whether a price is an exact multiple of the increment.
         * @pre The price and increment use the same instrument scale.
         * @param price The signed price to check.
         * @return Whether `price` lies on the zero-anchored grid.
         */
        [[nodiscard]] constexpr bool is_on_tick(const Price price) const noexcept {
            return price.scaled_units() % increment_.scaled_units() == 0;
        }

        /// Returns the positive increment in the instrument's scaled price units.
        [[nodiscard]] constexpr Price increment() const noexcept { return increment_; }

        friend constexpr bool operator==(TickSize, TickSize) noexcept = default;

    private:
        explicit constexpr TickSize(const Price increment) noexcept : increment_{increment} {}

        Price increment_;
    };

    static_assert(sizeof(TickSize) == sizeof(Price));
    static_assert(std::is_trivially_copyable_v<TickSize>);

}  // namespace orvyquant

#endif
