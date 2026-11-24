#ifndef ORVYQUANT_DOMAIN_DECIMAL_PRICE_HPP
#define ORVYQUANT_DOMAIN_DECIMAL_PRICE_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/result.hpp"

#include <cstdint>
#include <string_view>

namespace orvyquant {

    /// Why a decimal price could not be represented at the supplied scale.
    enum class DecimalPriceError : std::uint8_t {
        InvalidSyntax,   ///< The text does not match the decimal grammar.
        ExcessPrecision, ///< Rounding would be required at the given scale.
        OutOfRange,      ///< The scaled integer exceeds the signed 64-bit range.
    };

    /**
     * @brief Converts plain decimal text to an exact fixed-point price.
     * @param text An optional leading sign, one or more digits, and an
     *             optional decimal point followed by one or more digits.
     * @param scale The target instrument's decimal scale.
     * @return The exact price, or an error. Syntax is checked first, then
     *         precision, then the scaled integer range.
     *
     * Missing fractional digits are padded with zeroes. Extra fractional
     * digits must all be zero. Whitespace, exponent notation, and grouping
     * separators are invalid. The function does not round or allocate.
     */
    [[nodiscard]] Result<Price, DecimalPriceError> parse_decimal_price(
        std::string_view text, PriceScale scale) noexcept;

}  // namespace orvyquant

#endif
