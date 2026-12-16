#ifndef ORVYQUANT_DOMAIN_TRAILING_STOP_OFFSET_HPP
#define ORVYQUANT_DOMAIN_TRAILING_STOP_OFFSET_HPP

#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Representation used for a synthetic trailing-stop distance.
    enum class TrailingOffsetKind : std::uint8_t { None,
                                                   AbsolutePriceUnits,
                                                   Percentage };

    /**
     * @brief Exact absolute-price or rational percentage trailing offset.
     *
     * Absolute offsets use the instrument's scaled price units. Percentages
     * use the exact positive fraction `numerator / denominator`; no floating
     * point conversion or tick snapping is performed.
     */
    class TrailingStopOffset {
    public:
        constexpr TrailingStopOffset() noexcept = default;

        /// Creates a positive absolute offset in the instrument's price scale.
        [[nodiscard]] static constexpr std::optional<TrailingStopOffset> absolute(
                const Price distance) noexcept {
            if (distance.scaled_units() <= 0) {
                return std::nullopt;
            }
            return TrailingStopOffset{static_cast<std::uint64_t>(distance.scaled_units()), 1,
                                      TrailingOffsetKind::AbsolutePriceUnits};
        }

        /// Creates a positive percentage offset as an exact fraction.
        [[nodiscard]] static constexpr std::optional<TrailingStopOffset> percentage(
                const std::uint64_t numerator, const std::uint32_t denominator) noexcept {
            if (numerator == 0 || denominator == 0) {
                return std::nullopt;
            }
            return TrailingStopOffset{numerator, denominator, TrailingOffsetKind::Percentage};
        }

        [[nodiscard]] constexpr TrailingOffsetKind kind() const noexcept { return kind_; }
        [[nodiscard]] constexpr std::uint64_t numerator() const noexcept { return numerator_; }
        [[nodiscard]] constexpr std::uint32_t denominator() const noexcept { return denominator_; }

        /**
         * @brief Derives the integer comparison boundary for a trailing stop.
         * @param reference Favorable watermark already observed in replay.
         * @param side Order side; sells trail below highs and buys above lows.
         * @return The exact discrete-price comparison boundary, or empty on invalid
         *         configuration or checked arithmetic overflow.
         *
         * The percentage distance is rounded away from the watermark so the
         * returned integer boundary is equivalent to comparing an integer
         * observation against the exact rational threshold.
         */
        [[nodiscard]] constexpr std::optional<Price> trigger_level(
                const Price reference, const OrderSide side) const noexcept {
            if (side != OrderSide::Buy && side != OrderSide::Sell) {
                return std::nullopt;
            }
            std::optional<std::int64_t> distance;
            if (kind_ == TrailingOffsetKind::AbsolutePriceUnits) {
                if (numerator_ > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    return std::nullopt;
                }
                distance = static_cast<std::int64_t>(numerator_);
            } else if (kind_ == TrailingOffsetKind::Percentage) {
                if (reference.scaled_units() == 0) {
                    return std::nullopt;
                }
                const auto signed_distance = checked_amount_for_ratio(
                        reference.scaled_units(), numerator_, denominator_, false, RoundingMode::AwayFromZero);
                if (!signed_distance || *signed_distance == std::numeric_limits<std::int64_t>::min()) {
                    return std::nullopt;
                }
                distance = *signed_distance < 0 ? -*signed_distance : *signed_distance;
            } else {
                return std::nullopt;
            }
            if (!distance || *distance <= 0) {
                return std::nullopt;
            }

            const auto reference_units = reference.scaled_units();
            const auto delta = *distance;
            if (side == OrderSide::Sell) {
                if (reference_units < std::numeric_limits<std::int64_t>::min() + delta) {
                    return std::nullopt;
                }
                return Price::from_scaled_units(reference_units - delta);
            }
            if (reference_units > std::numeric_limits<std::int64_t>::max() - delta) {
                return std::nullopt;
            }
            return Price::from_scaled_units(reference_units + delta);
        }

        friend constexpr bool operator==(const TrailingStopOffset &, const TrailingStopOffset &) noexcept = default;

    private:
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): numerator and denominator form the exact percentage ratio.
        constexpr TrailingStopOffset(const std::uint64_t numerator, const std::uint32_t denominator,
                                     const TrailingOffsetKind kind) noexcept
            : numerator_{numerator}, denominator_{denominator}, kind_{kind} {}

        std::uint64_t numerator_{};
        std::uint32_t denominator_{};
        TrailingOffsetKind kind_{TrailingOffsetKind::None};
    };

    static_assert(sizeof(TrailingStopOffset) <= 16);
    static_assert(std::is_trivially_copyable_v<TrailingStopOffset>);

} // namespace orvyquant

#endif
