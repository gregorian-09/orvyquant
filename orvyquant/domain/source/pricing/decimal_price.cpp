#include "orvyquant/domain/headers/pricing/decimal_price.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace orvyquant {
    namespace {

        struct DecimalParts {
            std::string_view whole;
            std::string_view fraction;
            bool negative;
        };

        bool digits_only(const std::string_view text) noexcept {
            return std::ranges::all_of(text, [](const char digit) {
                return digit >= '0' && digit <= '9';
            });
        }

        std::optional<DecimalParts> split_decimal(std::string_view text) noexcept {
            if (text.empty()) {
                return std::nullopt;
            }

            const bool negative = text.front() == '-';
            if (negative || text.front() == '+') {
                text.remove_prefix(1);
            }

            const auto point = text.find('.');
            const auto whole = text.substr(0, point);
            if (whole.empty() || !digits_only(whole)) {
                return std::nullopt;
            }
            if (point == std::string_view::npos) {
                return DecimalParts{.whole = whole, .fraction = {}, .negative = negative};
            }

            const auto fraction = text.substr(point + 1);
            if (fraction.empty() || !digits_only(fraction)) {
                return std::nullopt;
            }
            return DecimalParts{.whole = whole, .fraction = fraction, .negative = negative};
        }

        /// Appends validated digits while keeping the magnitude within its signed limit.
        bool append_digits(std::uint64_t &magnitude, const std::uint64_t limit,
                           const std::string_view digits) noexcept {
            for (const char digit : digits) {
                const auto unit = static_cast<std::uint64_t>(digit - '0');
                if (magnitude > (limit - unit) / 10) {
                    return false;
                }
                magnitude = (magnitude * 10) + unit;
            }
            return true;
        }

    } // namespace

    Result<Price, DecimalPriceError> parse_decimal_price(
            const std::string_view text, const PriceScale scale) noexcept {
        using ParseResult = Result<Price, DecimalPriceError>;
        using Limits = std::numeric_limits<std::int64_t>;

        const auto parts = split_decimal(text);
        if (!parts) {
            return ParseResult::failure(DecimalPriceError::InvalidSyntax);
        }

        const auto places = static_cast<std::size_t>(scale.decimal_places());
        if (parts->fraction.find_first_not_of('0', places) != std::string_view::npos) {
            return ParseResult::failure(DecimalPriceError::ExcessPrecision);
        }

        const auto fraction = parts->fraction.substr(0, places);
        constexpr std::string_view zeroes = "000000000000000000";
        static_assert(zeroes.size() >= static_cast<std::size_t>(PriceScale::max_decimal_places));
        const auto padding = zeroes.substr(0, places - fraction.size());

        constexpr auto positive_limit = static_cast<std::uint64_t>(Limits::max());
        constexpr auto negative_limit = static_cast<std::uint64_t>(-(Limits::min() + 1)) + 1;
        const auto limit = parts->negative ? negative_limit : positive_limit;

        std::uint64_t magnitude = 0;
        if (!append_digits(magnitude, limit, parts->whole) ||
            !append_digits(magnitude, limit, fraction) ||
            !append_digits(magnitude, limit, padding)) {
            return ParseResult::failure(DecimalPriceError::OutOfRange);
        }

        // Keep the signed conversion in range even for the magnitude of INT64_MIN.
        const std::int64_t units = parts->negative && magnitude != 0
                                           ? -static_cast<std::int64_t>(magnitude - 1) - 1
                                           : static_cast<std::int64_t>(magnitude);
        const auto price = Price::from_scaled_units(units);
        if (!price) {
            return ParseResult::failure(DecimalPriceError::OutOfRange);
        }
        return ParseResult::success(*price);
    }

} // namespace orvyquant
