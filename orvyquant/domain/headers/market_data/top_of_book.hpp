#ifndef ORVYQUANT_DOMAIN_TOP_OF_BOOK_HPP
#define ORVYQUANT_DOMAIN_TOP_OF_BOOK_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// How the observed bid and ask prices relate to each other.
    enum class SpreadState : std::uint8_t {
        Incomplete, ///< At least one price is missing.
        Positive,   ///< The bid is below the ask.
        Locked,     ///< The bid equals the ask.
        Crossed,    ///< The bid is above the ask.
    };

    /// An observed bid or ask and its displayed size, when supplied by the feed.
    struct QuoteSide {
        Price price{};                           ///< Price in the instrument's scale.
        std::optional<Quantity> displayed_size; ///< Empty if size is unknown. Zero is a known size.
    };

    /**
     * @brief Observed best prices for one instrument.
     *
     * Record partial and crossed quotes so the configured quote-quality
     * policy can decide how to use them. Event timing and instrument identity
     * are supplied by the caller.
     */
    struct TopOfBook {
        std::optional<QuoteSide> bid; ///< Absent if the observation has no bid.
        std::optional<QuoteSide> ask; ///< Absent if the observation has no ask.

        /**
         * @brief Classifies the spread using only the observed prices.
         * @pre Both prices use the same instrument scale.
         * @return Incomplete, positive, locked, or crossed.
         */
        [[nodiscard]] constexpr SpreadState spread_state() const noexcept {
            if (!bid || !ask) {
                return SpreadState::Incomplete;
            }

            const auto bid_units = bid->price.scaled_units();
            const auto ask_units = ask->price.scaled_units();
            if (bid_units < ask_units) {
                return SpreadState::Positive;
            }
            return bid_units == ask_units ? SpreadState::Locked : SpreadState::Crossed;
        }
    };

    static_assert(sizeof(QuoteSide) <= 24);
    static_assert(std::is_trivially_copyable_v<QuoteSide>);
    static_assert(sizeof(TopOfBook) <= 64);
    static_assert(std::is_trivially_copyable_v<TopOfBook>);

}  // namespace orvyquant

#endif
