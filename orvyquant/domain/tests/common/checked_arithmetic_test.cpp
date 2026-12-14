#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"

#include <cstdint>
#include <limits>

namespace {

    using orvyquant::RoundingMode;
    using orvyquant::checked_amount_for_quantity;
    using orvyquant::checked_amount_for_ratio;
    using orvyquant::detail::checked_unsigned_product_divide;

    /**
     * @brief Verifies full-width products without requiring an overflowing intermediate.
     * @details The quotient may equal `UINT64_MAX`; the next larger result must be rejected.
     */
    bool full_width_product_division_checks_the_quotient() {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        constexpr auto exact = checked_unsigned_product_divide(maximum, maximum, maximum);
        constexpr auto overflow = checked_unsigned_product_divide(maximum, maximum, maximum - 1);
        constexpr auto zero_divisor = checked_unsigned_product_divide(maximum, 1, 0);
        return exact && exact->quotient == maximum && exact->remainder == 0 &&
               !overflow && !zero_divisor;
    }

    /**
     * @brief Verifies directed and tie-breaking monetary rounding for both signs.
     * @details `HalfUp` rounds an exact half away from zero; `HalfEven` selects the even result.
     */
    bool ratio_rounding_is_explicit_and_symmetric() {
        return checked_amount_for_ratio(5, 1, 2, false, RoundingMode::TowardZero) == 2 &&
               checked_amount_for_ratio(5, 1, 2, false, RoundingMode::AwayFromZero) == 3 &&
               checked_amount_for_ratio(5, 1, 2, false, RoundingMode::HalfUp) == 3 &&
               checked_amount_for_ratio(5, 1, 2, false, RoundingMode::HalfEven) == 2 &&
               checked_amount_for_ratio(7, 1, 2, false, RoundingMode::HalfEven) == 4 &&
               checked_amount_for_ratio(5, 1, 2, true, RoundingMode::HalfUp) == -3 &&
               checked_amount_for_ratio(-5, 1, 2, false, RoundingMode::HalfUp) == -3 &&
               checked_amount_for_ratio(-5, 1, 2, true, RoundingMode::HalfEven) == 2;
    }

    /**
     * @brief Protects signed-limit and quantity-scale boundaries used by lifecycle calculations.
     * @details Negating `INT64_MIN`, narrowing scale 19, or rounding beyond `INT64_MAX` must fail safely.
     */
    bool quantity_arithmetic_handles_extreme_scales_and_signed_limits() {
        constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
        constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
        constexpr auto scale_eighteen = checked_amount_for_quantity(
            2'000'000'000'000'000'000LL, 1, 18, false, RoundingMode::TowardZero);
        constexpr auto invalid_scale = checked_amount_for_quantity(
            1, 1, 19, false, RoundingMode::TowardZero);
        constexpr auto positive_minimum = checked_amount_for_ratio(
            minimum, 1, 1, true, RoundingMode::TowardZero);
        constexpr auto negative_minimum = checked_amount_for_ratio(
            minimum, 1, 1, false, RoundingMode::TowardZero);
        constexpr auto rounded_overflow = checked_amount_for_ratio(
            maximum, 3, 2, false, RoundingMode::AwayFromZero);
        return scale_eighteen && *scale_eighteen == 2 && !invalid_scale &&
               !positive_minimum && negative_minimum && *negative_minimum == minimum &&
               !rounded_overflow;
    }

}  // namespace

int main() {
    return full_width_product_division_checks_the_quotient() &&
                   ratio_rounding_is_explicit_and_symmetric() &&
                   quantity_arithmetic_handles_extreme_scales_and_signed_limits()
        ? 0 : 1;
}
