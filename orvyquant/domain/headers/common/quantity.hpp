#ifndef ORVYQUANT_DOMAIN_QUANTITY_HPP
#define ORVYQUANT_DOMAIN_QUANTITY_HPP

#include "orvyquant/domain/headers/common/numeric_constraints.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace orvyquant {

    inline constexpr std::uint8_t max_quantity_decimal_places = 18;

    /**
     * @brief Nonnegative quantity in scaled units.
     *
     * The instrument or input adapter supplies the meaning of one unit.
     * Check admissible order sizes and lot increments at the order boundary.
     */
    class Quantity {
    public:
        /// Constructs a zero quantity.
        constexpr Quantity() noexcept = default;

        /**
         * @brief Converts integer units after validating their range.
         * @tparam Integer Integer input type, excluding `bool`.
         * @param units Count of the smallest quantity unit.
         * @return The quantity, or `std::nullopt` outside the unsigned 64-bit range.
         */
        template <detail::NonBooleanInteger Integer>
        [[nodiscard]] static constexpr std::optional<Quantity> from_scaled_units(
            const Integer units) noexcept {
            if constexpr (std::is_signed_v<Integer>) {
                if (units < 0) {
                    return std::nullopt;
                }
            }
            if constexpr (std::numeric_limits<Integer>::digits >
                          std::numeric_limits<std::uint64_t>::digits) {
                if (units > static_cast<Integer>(max_units)) {
                    return std::nullopt;
                }
            }
            return Quantity{static_cast<std::uint64_t>(units)};
        }

        /// Returns the stored number of scaled units.
        [[nodiscard]] constexpr std::uint64_t scaled_units() const noexcept {
            return scaled_units_;
        }

        friend constexpr bool operator==(Quantity, Quantity) noexcept = default;

        /**
         * @brief Adds two quantities with overflow checking.
         * @pre Both quantities use the same unit.
         * @param other The quantity to add.
         * @return The sum, or `std::nullopt` if it exceeds the unsigned 64-bit range.
         */
        [[nodiscard]] constexpr std::optional<Quantity> checked_add(
            const Quantity other) const noexcept {
            if (other.scaled_units_ > max_units - scaled_units_) {
                return std::nullopt;
            }
            return Quantity{scaled_units_ + other.scaled_units_};
        }

        /**
         * @brief Subtracts another quantity with underflow checking.
         * @pre Both quantities use the same unit.
         * @param other The quantity to subtract.
         * @return The remainder, or `std::nullopt` if it would be negative.
         */
        [[nodiscard]] constexpr std::optional<Quantity> checked_subtract(
            const Quantity other) const noexcept {
            if (other.scaled_units_ > scaled_units_) {
                return std::nullopt;
            }
            return Quantity{scaled_units_ - other.scaled_units_};
        }

    private:
        static constexpr auto max_units = std::numeric_limits<std::uint64_t>::max();

        explicit constexpr Quantity(const std::uint64_t units) noexcept : scaled_units_{units} {}

        std::uint64_t scaled_units_{};
    };

    static_assert(sizeof(Quantity) == 8);
    static_assert(std::is_trivially_copyable_v<Quantity>);

}  // namespace orvyquant

#endif
