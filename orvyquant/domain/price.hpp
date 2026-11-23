#ifndef ORVYQUANT_DOMAIN_PRICE_HPP
#define ORVYQUANT_DOMAIN_PRICE_HPP

#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Number of decimal places used by an instrument's quoted prices.
    class PriceScale {
    public:
        static constexpr int max_decimal_places = 18;

        /**
         * @brief Creates a scale whose power-of-ten factor fits in `std::int64_t`.
         * @tparam Integer Integer input type, excluding `bool`.
         * @param decimal_places Number of places after the decimal point.
         * @return The scale, or `std::nullopt` outside the inclusive range 0 to 18.
         */
        template <typename Integer,
                  std::enable_if_t<std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>, int> = 0>
        [[nodiscard]] static constexpr std::optional<PriceScale> from_decimal_places(
            Integer decimal_places) noexcept {
            if constexpr (std::is_signed_v<Integer>) {
                if (decimal_places < 0) {
                    return std::nullopt;
                }
            }
            if (decimal_places > static_cast<Integer>(max_decimal_places)) {
                return std::nullopt;
            }
            return PriceScale{static_cast<std::uint8_t>(decimal_places)};
        }

        /// Returns the number of decimal places.
        [[nodiscard]] constexpr int decimal_places() const noexcept {
            return decimal_places_;
        }

    private:
        explicit constexpr PriceScale(const std::uint8_t decimal_places) noexcept
            : decimal_places_{decimal_places} {}

        std::uint8_t decimal_places_;
    };

    /**
     * @brief Exact signed price in units of the instrument's decimal scale.
     *
     * For example, `10205` represents `102.05` at scale 2.
     * Interpret the value using the scale from the instrument definition.
     */
    class Price {
    public:
        /// Constructs a zero price.
        constexpr Price() noexcept = default;

        /**
         * @brief Converts integer price units after checking their range.
         * @tparam Integer Integer input type, excluding `bool`.
         * @param units Signed or unsigned count of the instrument's smallest decimal unit.
         * @return The price, or `std::nullopt` if `units` is outside the signed 64-bit range.
         */
        template <typename Integer,
                  std::enable_if_t<std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>, int> = 0>
        [[nodiscard]] static constexpr std::optional<Price> from_scaled_units(Integer units) noexcept {
            using Limits = std::numeric_limits<std::int64_t>;
            if constexpr (std::numeric_limits<Integer>::digits > Limits::digits) {
                if constexpr (std::is_signed_v<Integer>) {
                    if (units < static_cast<Integer>(Limits::min())) {
                        return std::nullopt;
                    }
                }
                if (units > static_cast<Integer>(Limits::max())) {
                    return std::nullopt;
                }
            }
            return Price{static_cast<std::int64_t>(units)};
        }

        /// Returns the signed count of the instrument's smallest decimal unit.
        [[nodiscard]] constexpr std::int64_t scaled_units() const noexcept {
            return scaled_units_;
        }

    private:
        explicit constexpr Price(const std::int64_t units) noexcept : scaled_units_{units} {}

        std::int64_t scaled_units_{};
    };

    static_assert(sizeof(PriceScale) == 1);
    static_assert(std::is_trivially_copyable_v<PriceScale>);
    static_assert(sizeof(Price) == 8);
    static_assert(std::is_trivially_copyable_v<Price>);

}  // namespace orvyquant

#endif
