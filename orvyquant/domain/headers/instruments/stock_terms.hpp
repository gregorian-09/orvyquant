#ifndef ORVYQUANT_DOMAIN_STOCK_TERMS_HPP
#define ORVYQUANT_DOMAIN_STOCK_TERMS_HPP

#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/numeric_constraints.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /**
     * @brief Declares the normalized price and share units of a stock trading line.
     *
     * The pricing currency is the currency of one share's price, interpreted
     * using the instrument's price scale. Adapters normalize quote
     * denominations to the stated currency unit and quantities to shares before
     * input. Supply separate terms for trading lines with different currencies
     * or share scales. The share scale describes quantity representation.
     * Market rules determine admissible order increments, and settlement is
     * modeled separately.
     */
    class StockTerms {
    public:
        static constexpr int max_share_decimal_places = 18;

        /**
         * @brief Creates terms from a pricing currency and decimal share scale.
         * @tparam Integer Integer input type, excluding `bool`.
         * @param pricing_currency_id Currency ID from the run's caller-supplied mapping.
         * @param share_decimal_places Decimal places in a share quantity, from 0 through 18.
         * @return The stock terms, or `std::nullopt` if the scale is out of range.
         */
        template <detail::NonBooleanInteger Integer>
        [[nodiscard]] static constexpr std::optional<StockTerms> from_share_decimal_places(
                const CurrencyId pricing_currency_id, const Integer share_decimal_places) noexcept {
            if constexpr (std::is_signed_v<Integer>) {
                if (share_decimal_places < 0) {
                    return std::nullopt;
                }
            }
            if (share_decimal_places > static_cast<Integer>(max_share_decimal_places)) {
                return std::nullopt;
            }
            return StockTerms{pricing_currency_id, static_cast<std::uint8_t>(share_decimal_places)};
        }

        /// Returns the currency of the normalized price per share.
        [[nodiscard]] constexpr CurrencyId pricing_currency_id() const noexcept {
            return pricing_currency_id_;
        }

        /// Returns the number of decimal places in stock quantities.
        [[nodiscard]] constexpr int share_decimal_places() const noexcept {
            return share_decimal_places_;
        }

        /// Returns the exact number of scaled quantity units in one share.
        [[nodiscard]] constexpr std::uint64_t units_per_share() const noexcept {
            std::uint64_t units = 1;
            for (int place = 0; std::cmp_less(place, share_decimal_places_); ++place) {
                units *= 10;
            }
            return units;
        }

        friend constexpr bool operator==(StockTerms, StockTerms) noexcept = default;

    private:
        constexpr StockTerms(const CurrencyId pricing_currency_id,
                             const std::uint8_t share_decimal_places) noexcept
            : pricing_currency_id_{pricing_currency_id},
              share_decimal_places_{share_decimal_places} {}

        CurrencyId pricing_currency_id_;
        std::uint8_t share_decimal_places_;
    };

    static_assert(sizeof(StockTerms) <= 8);
    static_assert(std::is_trivially_copyable_v<StockTerms>);

} // namespace orvyquant

#endif
