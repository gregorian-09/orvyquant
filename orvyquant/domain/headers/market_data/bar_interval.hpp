#ifndef ORVYQUANT_DOMAIN_BAR_INTERVAL_HPP
#define ORVYQUANT_DOMAIN_BAR_INTERVAL_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /// A nonempty bar interval with an inclusive start and an exclusive end.
    class BarInterval {
    public:
        /**
         * @brief Creates a bar interval from normalized market timestamps.
         * @param start Inclusive start.
         * @param end Exclusive end.
         * @return The interval, or `std::nullopt` if `end` is at or before `start`.
         */
        [[nodiscard]] static constexpr std::optional<BarInterval> from_bounds(
            const MarketTimestamp start, const MarketTimestamp end) noexcept {
            if (end <= start) {
                return std::nullopt;
            }
            return BarInterval{start, end};
        }

        /// Returns the inclusive start.
        [[nodiscard]] constexpr MarketTimestamp start() const noexcept {
            return start_;
        }

        /// Returns the exclusive end.
        [[nodiscard]] constexpr MarketTimestamp end() const noexcept {
            return end_;
        }

        /// Returns whether the timestamp belongs to this bar's interval.
        [[nodiscard]] constexpr bool contains(const MarketTimestamp timestamp) const noexcept {
            return start_ <= timestamp && timestamp < end_;
        }

        /**
         * @brief Checks whether the interval has ended by the given time.
         * @param timestamp Time to compare with the exclusive end.
         * @return True at or after the end.
         *
         * The adapter supplies the actual availability time separately.
         */
        [[nodiscard]] constexpr bool is_complete_at(const MarketTimestamp timestamp) const noexcept {
            return end_ <= timestamp;
        }

    private:
        constexpr BarInterval(const MarketTimestamp start, const MarketTimestamp end) noexcept
            : start_{start}, end_{end} {}

        MarketTimestamp start_;
        MarketTimestamp end_;
    };

    static_assert(sizeof(BarInterval) <= 16);
    static_assert(std::is_trivially_copyable_v<BarInterval>);

}  // namespace orvyquant

#endif
