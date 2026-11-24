#ifndef ORVYQUANT_DOMAIN_OHLC_BAR_HPP
#define ORVYQUANT_DOMAIN_OHLC_BAR_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /**
     * @brief Observed prices and optional volume for a completed bar.
     *
     * The surrounding event supplies the instrument, bar interval, and when
     * the completed bar becomes visible. All prices use one instrument scale.
     */
    struct OhlcBar {
        Price open{};                   ///< First observed price in the interval.
        Price high{};                   ///< Highest observed price in the interval.
        Price low{};                    ///< Lowest observed price in the interval.
        Price close{};                  ///< Last observed price in the interval.
        std::optional<Quantity> volume; ///< Observed volume in instrument units, if supplied.

        /**
         * @brief Checks that both endpoints fit the observed price range.
         * @return True when both open and close lie within the inclusive low-to-high range.
         */
        [[nodiscard]] constexpr bool has_consistent_prices() const noexcept {
            const auto floor = low.scaled_units();
            const auto ceiling = high.scaled_units();
            const auto first = open.scaled_units();
            const auto last = close.scaled_units();
            return floor <= first && first <= ceiling && floor <= last && last <= ceiling;
        }
    };

    static_assert(sizeof(OhlcBar) <= 48);
    static_assert(std::is_trivially_copyable_v<OhlcBar>);

}  // namespace orvyquant

#endif
