#ifndef ORVYQUANT_DOMAIN_DEPTH_REPLENISHMENT_HPP
#define ORVYQUANT_DOMAIN_DEPTH_REPLENISHMENT_HPP

#include "orvyquant/domain/headers/common/quantity.hpp"

#include <type_traits>

namespace orvyquant {

    /// Absolute quantities for one still-present price level in the book's units.
    struct DepthReplenishmentInput {
        Quantity previous_displayed; ///< Displayed size before this historical update.
        Quantity consumed;           ///< Prior simulation consumption, which can exceed displayed size.
        Quantity updated_displayed;  ///< New positive displayed size from the historical update.
    };

    /// Restores all displayed liquidity when a historical update touches the level.
    struct ResetDepthReplenishment {
        [[nodiscard]] constexpr Quantity operator()(const DepthReplenishmentInput & /*unused*/) const noexcept {
            return {};
        }
    };

    /// Retains all prior consumption across updates to a level that remains present.
    struct CarryForwardDepthReplenishment {
        [[nodiscard]] constexpr Quantity operator()(const DepthReplenishmentInput &input) const noexcept {
            return input.consumed;
        }
    };

    static_assert(sizeof(DepthReplenishmentInput) <= 24);
    static_assert(std::is_trivially_copyable_v<DepthReplenishmentInput>);

} // namespace orvyquant

#endif
