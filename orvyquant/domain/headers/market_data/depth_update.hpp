#ifndef ORVYQUANT_DOMAIN_DEPTH_UPDATE_HPP
#define ORVYQUANT_DOMAIN_DEPTH_UPDATE_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Side of a displayed order-book level.
    enum class BookSide : std::uint8_t { Bid, Ask };

    /**
     * @brief Sets the displayed size of one Level 2 price level.
     *
     * The size replaces the previously observed size at the given side and
     * price. A zero size removes the level. The surrounding event supplies
     * the instrument, book, and timing.
     */
    class DepthUpdate {
    public:
        /**
         * @brief Creates an update with an absolute displayed size.
         * @param side Side of the book to update.
         * @param price Level price in the instrument's price scale.
         * @param displayed_size New aggregate size in the instrument's quantity units.
         */
        constexpr DepthUpdate(const BookSide side, const Price price,
                              const Quantity displayed_size) noexcept
            : price_{price}, displayed_size_{displayed_size}, side_{side} {}

        /// Returns the price level on the indicated side.
        [[nodiscard]] constexpr Price price() const noexcept {
            return price_;
        }

        /// Returns the replacement size for the level.
        [[nodiscard]] constexpr Quantity displayed_size() const noexcept {
            return displayed_size_;
        }

        /// Returns the side being updated.
        [[nodiscard]] constexpr BookSide side() const noexcept {
            return side_;
        }

        /// Returns whether the level should be removed.
        [[nodiscard]] constexpr bool removes_level() const noexcept {
            return displayed_size_.scaled_units() == 0;
        }

    private:
        Price price_;
        Quantity displayed_size_;
        BookSide side_;
    };

    static_assert(sizeof(BookSide) == 1);
    static_assert(sizeof(DepthUpdate) <= 24);
    static_assert(std::is_trivially_copyable_v<DepthUpdate>);

}  // namespace orvyquant

#endif
