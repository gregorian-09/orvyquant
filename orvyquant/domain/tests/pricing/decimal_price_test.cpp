#include "orvyquant/domain/headers/pricing/decimal_price.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>

namespace {

    using orvyquant::DecimalPriceError;
    using orvyquant::PriceScale;
    using orvyquant::parse_decimal_price;

    struct ValidCase {
        std::string_view text;
        std::int64_t units;
        int scale;
    };

    struct InvalidCase {
        std::string_view text;
        int scale;
        DecimalPriceError error;
    };

    constexpr auto min_units = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_units = std::numeric_limits<std::int64_t>::max();

    constexpr ValidCase valid_cases[]{
        {"243.85", 24'385, 2},
        {"1.0350", 103'500, 5},
        {"102", 10'200, 2},
        {"102.0500", 10'205, 2},
        {"-102.05", -10'205, 2},
        {"+102.05", 10'205, 2},
        {"000102.05", 10'205, 2},
        {"-0.000", 0, 2},
        {"30.0", 30, 0},
        {"0.000000000000000001", 1, 18},
        {"-0.000000000000000001", -1, 18},
        {"9223372036854775807", max_units, 0},
        {"-9223372036854775808", min_units, 0},
        {"92233720368547758.07", max_units, 2},
        {"-92233720368547758.08", min_units, 2},
        {"9.223372036854775807", max_units, 18},
        {"-9.223372036854775808", min_units, 18},
    };

    constexpr InvalidCase invalid_cases[]{
        {"", 2, DecimalPriceError::InvalidSyntax},
        {"-", 2, DecimalPriceError::InvalidSyntax},
        {"+", 2, DecimalPriceError::InvalidSyntax},
        {".25", 2, DecimalPriceError::InvalidSyntax},
        {"25.", 2, DecimalPriceError::InvalidSyntax},
        {"1.2.3", 2, DecimalPriceError::InvalidSyntax},
        {"+-1", 2, DecimalPriceError::InvalidSyntax},
        {" 1.2", 2, DecimalPriceError::InvalidSyntax},
        {"1.2 ", 2, DecimalPriceError::InvalidSyntax},
        {"1e3", 2, DecimalPriceError::InvalidSyntax},
        {"1,000", 2, DecimalPriceError::InvalidSyntax},
        {"nan", 2, DecimalPriceError::InvalidSyntax},
        {std::string_view{"12\0.3", 5}, 2, DecimalPriceError::InvalidSyntax},
        {"1.001", 2, DecimalPriceError::ExcessPrecision},
        {"-0.01", 0, DecimalPriceError::ExcessPrecision},
        {"0.0000000000000000001", 18, DecimalPriceError::ExcessPrecision},
        {"9223372036854775808", 0, DecimalPriceError::OutOfRange},
        {"-9223372036854775809", 0, DecimalPriceError::OutOfRange},
        {"92233720368547758.08", 2, DecimalPriceError::OutOfRange},
        {"-92233720368547758.09", 2, DecimalPriceError::OutOfRange},
        {"92233720368547759", 2, DecimalPriceError::OutOfRange},
        {"9.223372036854775808", 18, DecimalPriceError::OutOfRange},
        {"-9.223372036854775809", 18, DecimalPriceError::OutOfRange},
        {"9223372036854775808.001", 2, DecimalPriceError::ExcessPrecision},
        {"9223372036854775808.001x", 2, DecimalPriceError::InvalidSyntax},
    };

    bool valid_inputs_produce_exact_units() {
        for (std::size_t index = 0; index < std::size(valid_cases); ++index) {
            const auto& test = valid_cases[index];
            const auto parsed = parse_decimal_price(test.text, PriceScale::from_decimal_places(test.scale).value());
            if (!parsed || parsed.value().scaled_units() != test.units) {
                std::fprintf(stderr, "Valid decimal case %zu failed at scale %d\n", index, test.scale);
                return false;
            }
        }
        return true;
    }

    bool invalid_inputs_report_the_expected_error() {
        for (std::size_t index = 0; index < std::size(invalid_cases); ++index) {
            const auto& test = invalid_cases[index];
            const auto parsed = parse_decimal_price(test.text, PriceScale::from_decimal_places(test.scale).value());
            if (parsed || parsed.error() != test.error) {
                std::fprintf(stderr, "Invalid decimal case %zu failed at scale %d\n", index, test.scale);
                return false;
            }
        }
        return true;
    }

    bool long_inputs_preserve_exactness() {
        constexpr auto scale = PriceScale::from_decimal_places(2).value();
        const std::string long_exact = std::string(1024, '0') + "1.05" + std::string(1024, '0');
        const auto exact = parse_decimal_price(long_exact, scale);
        const auto oversized = parse_decimal_price(std::string(1024, '9'), scale);
        if (!exact || exact.value().scaled_units() != 105 ||
            oversized || oversized.error() != DecimalPriceError::OutOfRange) {
            std::fputs("Long decimal input did not preserve exactness\n", stderr);
            return false;
        }
        return true;
    }

}  // namespace

int main() {
    return valid_inputs_produce_exact_units() &&
                   invalid_inputs_report_the_expected_error() &&
                   long_inputs_preserve_exactness()
               ? 0
               : 1;
}
