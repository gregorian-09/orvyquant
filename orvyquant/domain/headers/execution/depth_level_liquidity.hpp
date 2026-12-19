#ifndef ORVYQUANT_DOMAIN_DEPTH_LEVEL_LIQUIDITY_HPP
#define ORVYQUANT_DOMAIN_DEPTH_LEVEL_LIQUIDITY_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/execution/depth_replenishment.hpp"

#include <functional>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /**
     * @brief Simulated liquidity for one side and price in one historical book.
     *
     * The caller associates each value with its book key, side, and price.
     * Route updates only when their depth frame is visible in replay. Keep
     * historical levels in `DepthBook` and construct fresh liquidity values
     * when a replacement snapshot arrives. Apply a proposed consumption value
     * to its source state only after the corresponding fill commits.
     */
    class DepthLevelLiquidity {
    public:
        /**
         * @brief Starts a fresh level with zero simulated consumption.
         * @param displayed Historical displayed size in the book's quantity units.
         */
        explicit constexpr DepthLevelLiquidity(const Quantity displayed) noexcept
            : displayed_{displayed} {}

        /// Returns the last observed absolute size in the book's units.
        [[nodiscard]] constexpr Quantity displayed() const noexcept {
            return displayed_;
        }

        /// Returns retained simulated consumption in the book's units.
        [[nodiscard]] constexpr Quantity consumed() const noexcept {
            return consumed_;
        }

        /// Returns displayed size minus retained consumption, floored at zero.
        [[nodiscard]] constexpr Quantity available() const noexcept {
            return displayed_.checked_subtract(consumed_).value_or(Quantity{});
        }

        /**
         * @brief Proposes a new level state for consumption by one fill.
         * @param quantity Fill quantity in the book's units. Zero is a no-op.
         * @return The new value, or `std::nullopt` if the fill exceeds available
         * liquidity.
         */
        [[nodiscard]] constexpr std::optional<DepthLevelLiquidity>
        after_consumption(const Quantity quantity) const noexcept {
            if (!available().checked_subtract(quantity)) {
                return std::nullopt;
            }
            const auto total = consumed_.checked_add(quantity);
            if (!total) {
                return std::nullopt;
            }
            return DepthLevelLiquidity{displayed_, *total};
        }

        /**
         * @brief Computes the level state after a visible absolute size update.
         * @tparam Policy Callable deciding how much previous consumption to retain.
         * @param displayed New absolute displayed size in the book's units.
         * @param policy Selected replenishment policy for a level that remains
         * present.
         * @return The new value, or `std::nullopt` if the policy returns more
         *         consumed units than the input. Policy exceptions propagate.
         * A zero size removes the level. A positive size at an absent level starts
         * fresh liquidity. Both transitions clear consumption and skip the policy.
         */
        template <DepthReplenishmentPolicy Policy>
        [[nodiscard]] constexpr std::optional<DepthLevelLiquidity>
        after_update(const Quantity displayed, const Policy &policy) const
                noexcept(std::is_nothrow_invocable_v<const Policy &,
                                                     const DepthReplenishmentInput &>) {
            if (displayed_.scaled_units() == 0 || displayed.scaled_units() == 0) {
                return DepthLevelLiquidity{displayed};
            }
            const DepthReplenishmentInput input{.previous_displayed = displayed_,
                                                .consumed = consumed_,
                                                .updated_displayed = displayed};
            const auto retained = std::invoke(policy, input);
            if (retained.scaled_units() > input.consumed.scaled_units()) {
                return std::nullopt;
            }
            return DepthLevelLiquidity{displayed, retained};
        }

    private:
        // These same-typed operands encode the level's displayed and consumed sizes.
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
        constexpr DepthLevelLiquidity(const Quantity displayed,
                                      const Quantity consumed) noexcept
            : displayed_{displayed}, consumed_{consumed} {}

        Quantity displayed_;
        Quantity consumed_;
    };

    static_assert(sizeof(DepthLevelLiquidity) <= 16);
    static_assert(std::is_trivially_copyable_v<DepthLevelLiquidity>);

} // namespace orvyquant

#endif
