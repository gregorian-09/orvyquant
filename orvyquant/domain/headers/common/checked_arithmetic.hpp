#ifndef ORVYQUANT_DOMAIN_CHECKED_ARITHMETIC_HPP
#define ORVYQUANT_DOMAIN_CHECKED_ARITHMETIC_HPP

#include "orvyquant/domain/headers/common/rounding.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace orvyquant {

    namespace detail {

        struct UnsignedQuotientRemainder {
            std::uint64_t quotient;
            std::uint64_t remainder;
        };

        /**
         * @brief Computes `left * right / divisor` without overflowing the product.
         * @return The quotient and remainder, or empty when the quotient exceeds `uint64_t`.
         */
        [[nodiscard]] constexpr std::optional<UnsignedQuotientRemainder>
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): multiplication operands are intentionally symmetric.
        checked_unsigned_product_divide(const std::uint64_t left, const std::uint64_t right,
                                        const std::uint64_t divisor) noexcept {
            if (divisor == 0) {
                return std::nullopt;
            }
            std::uint64_t quotient = 0;
            std::uint64_t remainder = 0;
            const auto whole = left / divisor;
            const auto fraction = left % divisor;
            for (int bit = 63; bit >= 0; --bit) {
                if (quotient > std::numeric_limits<std::uint64_t>::max() / 2) {
                    return std::nullopt;
                }
                quotient *= 2;
                if (remainder >= divisor - remainder) {
                    remainder -= divisor - remainder;
                    if (quotient == std::numeric_limits<std::uint64_t>::max()) {
                        return std::nullopt;
                    }
                    ++quotient;
                } else {
                    remainder *= 2;
                }
                if (((right >> bit) & 1U) != 0) {
                    if (whole > std::numeric_limits<std::uint64_t>::max() - quotient) {
                        return std::nullopt;
                    }
                    quotient += whole;
                    if (remainder >= divisor - fraction) {
                        remainder -= divisor - fraction;
                        if (quotient == std::numeric_limits<std::uint64_t>::max()) {
                            return std::nullopt;
                        }
                        ++quotient;
                    } else {
                        remainder += fraction;
                    }
                }
            }
            return UnsignedQuotientRemainder{.quotient = quotient, .remainder = remainder};
        }

    } // namespace detail

    /**
     * @brief Multiplies a signed count by an unsigned rational quantity and rounds once.
     * @param amount_units Signed amount for one whole unit.
     * @param numerator_units Nonnegative magnitude to multiply by.
     * @param divisor Positive exact denominator for that multiplier.
     * @param negative_quantity Whether the signed multiplier is negative.
     * @param rounding Explicit monetary-rounding policy.
     * @return Signed result in `amount_units` scale, or empty for invalid input or overflow.
     */
    [[nodiscard]] constexpr std::optional<std::int64_t> checked_amount_for_ratio(
            // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): signed amount and unsigned ratio have distinct documented roles.
            const std::int64_t amount_units, const std::uint64_t numerator_units,
            const std::uint64_t divisor, const bool negative_quantity,
            const RoundingMode rounding) noexcept {
        if (divisor == 0 ||
            (rounding != RoundingMode::TowardZero && rounding != RoundingMode::AwayFromZero &&
             rounding != RoundingMode::HalfUp && rounding != RoundingMode::HalfEven)) {
            return std::nullopt;
        }
        const auto amount_magnitude = amount_units < 0
                                              ? static_cast<std::uint64_t>(-(amount_units + 1)) + 1
                                              : static_cast<std::uint64_t>(amount_units);
        auto divided = detail::checked_unsigned_product_divide(
                amount_magnitude, numerator_units, divisor);
        if (!divided) {
            return std::nullopt;
        }

        bool round_up = false;
        if (divided->remainder != 0) {
            switch (rounding) {
            case RoundingMode::TowardZero:
                break;
            case RoundingMode::AwayFromZero:
                round_up = true;
                break;
            case RoundingMode::HalfUp:
                round_up = divided->remainder >= divisor - divided->remainder;
                break;
            case RoundingMode::HalfEven:
                round_up = divided->remainder > divisor - divided->remainder ||
                           (divided->remainder == divisor - divided->remainder &&
                            (divided->quotient & 1U) != 0);
                break;
            default:
                return std::nullopt;
            }
        }
        if (round_up) {
            if (divided->quotient == std::numeric_limits<std::uint64_t>::max()) {
                return std::nullopt;
            }
            ++divided->quotient;
        }

        const bool negative = (amount_units < 0) != negative_quantity;
        constexpr auto positive_limit = static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max());
        constexpr auto negative_limit = positive_limit + 1;
        if ((!negative && divided->quotient > positive_limit) ||
            (negative && divided->quotient > negative_limit)) {
            return std::nullopt;
        }
        if (negative && divided->quotient == negative_limit) {
            return std::numeric_limits<std::int64_t>::min();
        }
        const auto signed_value = static_cast<std::int64_t>(divided->quotient);
        return negative ? -signed_value : signed_value;
    }

    /**
     * @brief Multiplies a signed per-unit amount by a scaled quantity and rounds once.
     * @param amount_units Signed amount for one whole quantity unit.
     * @param quantity_units Nonnegative quantity magnitude.
     * @param quantity_decimal_places Decimal scale of the quantity.
     * @param negative_quantity Whether the signed quantity is negative.
     * @param rounding Explicit monetary-rounding policy.
     * @return Signed result in `amount_units` scale, or empty on invalid scale or overflow.
     */
    [[nodiscard]] constexpr std::optional<std::int64_t> checked_amount_for_quantity(
            // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): signed unit amount precedes unsigned quantity by contract.
            const std::int64_t amount_units, const std::uint64_t quantity_units,
            const std::uint8_t quantity_decimal_places, const bool negative_quantity,
            const RoundingMode rounding) noexcept {
        if (quantity_decimal_places > max_quantity_decimal_places) {
            return std::nullopt;
        }
        std::uint64_t divisor = 1;
        for (std::uint8_t place = 0; place < quantity_decimal_places; ++place) {
            divisor *= 10;
        }
        return checked_amount_for_ratio(amount_units, quantity_units, divisor,
                                        negative_quantity, rounding);
    }

} // namespace orvyquant

#endif
