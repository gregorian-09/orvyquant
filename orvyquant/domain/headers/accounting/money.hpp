#ifndef ORVYQUANT_DOMAIN_MONEY_HPP
#define ORVYQUANT_DOMAIN_MONEY_HPP

#include "orvyquant/domain/headers/common/numeric_constraints.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Identifies a currency under the caller's currency mapping for one simulation run.
    enum class CurrencyId : std::uint32_t {};

    /**
     * @brief Exact signed monetary amount with an explicit currency and decimal scale.
     *
     * The stored count `1234` at scale 2 represents `12.34` units of the
     * specified currency. The caller supplies the currency mapping and scale.
     * Arithmetic requires matching currencies and scales.
     */
    class Money {
    public:
        static constexpr int max_decimal_places = 18;

        /**
         * @brief Creates an amount from an integer count and its decimal scale.
         * @tparam Integer Integer count type, excluding `bool`.
         * @tparam Scale Integer decimal scale type, excluding `bool`.
         * @param currency_id Currency in the run's currency mapping.
         * @param units Signed or unsigned count of units at the supplied scale.
         * @param decimal_places Number of decimal places, from 0 to 18 inclusive.
         * @return The amount, or `std::nullopt` if the count or scale is out of range.
         */
        template <detail::NonBooleanInteger Integer, detail::NonBooleanInteger Scale>
        [[nodiscard]] static constexpr std::optional<Money> from_scaled_units(
            const CurrencyId currency_id, const Integer units, const Scale decimal_places) noexcept {
            if (!detail::fits_signed_64(units)) {
                return std::nullopt;
            }
            if constexpr (std::is_signed_v<Scale>) {
                if (decimal_places < 0) {
                    return std::nullopt;
                }
            }
            if (decimal_places > static_cast<Scale>(max_decimal_places)) {
                return std::nullopt;
            }
            return Money{static_cast<std::int64_t>(units), currency_id,
                         static_cast<std::uint8_t>(decimal_places)};
        }

        /// Returns the signed count at this amount's decimal scale.
        [[nodiscard]] constexpr std::int64_t scaled_units() const noexcept {
            return units_;
        }

        /// Returns the currency ID within the simulation run.
        [[nodiscard]] constexpr CurrencyId currency_id() const noexcept {
            return currency_id_;
        }

        /// Returns the number of decimal places used by the stored count.
        [[nodiscard]] constexpr int decimal_places() const noexcept {
            return decimal_places_;
        }

        /**
         * @brief Adds amounts at the same currency and scale.
         * @param other Amount from the same run's currency mapping.
         * @return The sum, or `std::nullopt` for incompatible units or a result
         *         outside the signed 64-bit range.
         */
        [[nodiscard]] constexpr std::optional<Money> checked_add(const Money other) const noexcept {
            using Limits = std::numeric_limits<std::int64_t>;
            if (!same_units(other) ||
                (other.units_ > 0 && units_ > Limits::max() - other.units_) ||
                (other.units_ < 0 && units_ < Limits::min() - other.units_)) {
                return std::nullopt;
            }
            return Money{units_ + other.units_, currency_id_, decimal_places_};
        }

        /**
         * @brief Subtracts amounts at the same currency and scale.
         * @param other Amount from the same run's currency mapping.
         * @return The difference, or `std::nullopt` for incompatible units or a
         *         result outside the signed 64-bit range.
         */
        [[nodiscard]] constexpr std::optional<Money> checked_subtract(const Money other) const noexcept {
            using Limits = std::numeric_limits<std::int64_t>;
            if (!same_units(other) ||
                (other.units_ > 0 && units_ < Limits::min() + other.units_) ||
                (other.units_ < 0 && units_ > Limits::max() + other.units_)) {
                return std::nullopt;
            }
            return Money{units_ - other.units_, currency_id_, decimal_places_};
        }

    private:
        constexpr Money(const std::int64_t units, const CurrencyId currency_id,
                        const std::uint8_t decimal_places) noexcept
            : units_{units}, currency_id_{currency_id}, decimal_places_{decimal_places} {}

        [[nodiscard]] constexpr bool same_units(const Money other) const noexcept {
            return currency_id_ == other.currency_id_ && decimal_places_ == other.decimal_places_;
        }

        std::int64_t units_;
        CurrencyId currency_id_;
        std::uint8_t decimal_places_;
    };

    static_assert(sizeof(Money) <= 16);
    static_assert(std::is_trivially_copyable_v<Money>);

}  // namespace orvyquant

#endif
