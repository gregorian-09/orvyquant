#ifndef ORVYQUANT_DOMAIN_POSITION_HPP
#define ORVYQUANT_DOMAIN_POSITION_HPP

#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Direction of a net holding.
    enum class PositionSide : std::uint8_t { Flat,
                                             Long,
                                             Short };

    /// Reasons a fill could not be applied to a position.
    enum class PositionError : std::uint8_t {
        InstrumentMismatch,    ///< The fill belongs to another instrument.
        InvalidOrderSide,      ///< The fill side is neither buy nor sell.
        QuantityOverflow,      ///< The resulting magnitude exceeds the unsigned 64-bit range.
        InvalidAdjustmentSide, ///< A lifecycle adjustment must have a long or short direction.
    };

    /**
     * @brief Tracks signed exposure to one instrument as a direction and magnitude.
     *
     * Only a flat position has zero magnitude. A fill can reduce, close, or
     * reverse the holding. The caller supplies the instrument's quantity
     * convention and enforces eligibility, including short-sale rules.
     */
    class Position {
    public:
        /// Opens a flat position for the supplied catalog ID.
        explicit constexpr Position(const InstrumentId instrument_id) noexcept
            : instrument_id_{instrument_id} {}

        /// Returns the instrument whose holding this position tracks.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

        /// Returns the direction of the holding.
        [[nodiscard]] constexpr PositionSide side() const noexcept {
            return side_;
        }

        /// Returns the holding's nonnegative magnitude in the instrument's quantity units.
        [[nodiscard]] constexpr Quantity quantity() const noexcept {
            return quantity_;
        }

        /**
         * @brief Applies an execution to the net holding.
         * @param fill Execution in this instrument's configured quantity units.
         * @pre The caller delivers each accepted execution once, in ledger order.
         * @return Success or an error that leaves the holding unchanged.
         */
        [[nodiscard]] constexpr Result<void, PositionError> apply_fill(const Fill &fill) noexcept {
            using Outcome = Result<void, PositionError>;
            if (fill.instrument_id() != instrument_id_) {
                return Outcome::failure(PositionError::InstrumentMismatch);
            }
            switch (fill.side()) {
            case OrderSide::Buy:
                return apply_quantity(PositionSide::Long, fill.quantity());
            case OrderSide::Sell:
                return apply_quantity(PositionSide::Short, fill.quantity());
            }
            return Outcome::failure(PositionError::InvalidOrderSide);
        }

        /**
         * @brief Applies a signed lifecycle quantity change without constructing a market fill.
         * @param direction Direction of the signed change: Long is positive, Short is negative.
         *                   Flat and invalid enum values are rejected.
         * @param quantity Nonnegative magnitude in the instrument's configured units.
         * @return Success or an error that leaves the position unchanged.
         *
         * This is for splits, exercise, assignment, settlement, and delivery
         * postings. The caller validates the quantity scale and business terms.
         */
        [[nodiscard]] constexpr Result<void, PositionError> apply_adjustment(
                const PositionSide direction, const Quantity quantity) noexcept {
            if (direction != PositionSide::Long && direction != PositionSide::Short) {
                return Result<void, PositionError>::failure(PositionError::InvalidAdjustmentSide);
            }
            return apply_quantity(direction, quantity);
        }

    private:
        [[nodiscard]] constexpr Result<void, PositionError> apply_quantity(
                const PositionSide side, const Quantity quantity) noexcept {
            using Outcome = Result<void, PositionError>;
            if (side_ == side) {
                const auto total = quantity_.checked_add(quantity);
                if (!total) {
                    return Outcome::failure(PositionError::QuantityOverflow);
                }
                quantity_ = *total;
                return Outcome::success();
            }
            if (const auto remaining = quantity_.checked_subtract(quantity)) {
                quantity_ = *remaining;
                if (quantity_.scaled_units() == 0) {
                    side_ = PositionSide::Flat;
                }
            } else {
                // The fill exceeds the old holding and opens the opposite side.
                quantity_ = quantity.checked_subtract(quantity_).value_or(Quantity{});
                side_ = side;
            }
            return Outcome::success();
        }

        Quantity quantity_;
        InstrumentId instrument_id_;
        PositionSide side_{PositionSide::Flat};
    };

    static_assert(sizeof(Position) <= 16);
    static_assert(std::is_trivially_copyable_v<Position>);

} // namespace orvyquant

#endif
