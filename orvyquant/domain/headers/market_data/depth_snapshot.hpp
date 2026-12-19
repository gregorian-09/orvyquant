#ifndef ORVYQUANT_DOMAIN_DEPTH_SNAPSHOT_HPP
#define ORVYQUANT_DOMAIN_DEPTH_SNAPSHOT_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/market_data/top_of_book.hpp"

#include <optional>
#include <span>
#include <type_traits>

namespace orvyquant {

    /// One observed price level and its aggregate displayed size.
    struct DepthLevel {
        Price price;             ///< Level price in the instrument's scale.
        Quantity displayed_size; ///< Observed size in the instrument's quantity units.
    };

    /**
     * @brief Read-only view of the Level 2 snapshot for one instrument and book.
     *
     * The caller owns the levels and must keep their storage alive and valid
     * while the snapshot is used. Each side is supplied best price first,
     * with bids in descending price order and asks in ascending order.
     * An empty side represents no observed levels on that side.
     */
    struct DepthSnapshotView {
        std::span<const DepthLevel> bids; ///< Observed bid levels.
        std::span<const DepthLevel> asks; ///< Observed ask levels.

        /**
         * @brief Projects the first level on each side to a Level 1 observation.
         * @pre Levels use the instrument's price and quantity scales.
         * @return An owning quote with known sizes for the observed sides.
         */
        [[nodiscard]] constexpr TopOfBook top_of_book() const noexcept {
            return {
                    .bid = best_side(bids),
                    .ask = best_side(asks),
            };
        }

    private:
        [[nodiscard]] static constexpr std::optional<QuoteSide> best_side(
                const std::span<const DepthLevel> levels) noexcept {
            if (levels.empty()) {
                return std::nullopt;
            }
            const auto &level = levels.front();
            return QuoteSide{.price = level.price, .displayed_size = level.displayed_size};
        }
    };

    static_assert(sizeof(DepthLevel) <= 16);
    static_assert(std::is_trivially_copyable_v<DepthLevel>);
    static_assert(sizeof(DepthSnapshotView) <= 32);
    static_assert(std::is_trivially_copyable_v<DepthSnapshotView>);

} // namespace orvyquant

#endif
