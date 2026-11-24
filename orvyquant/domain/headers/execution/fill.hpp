#ifndef ORVYQUANT_DOMAIN_FILL_HPP
#define ORVYQUANT_DOMAIN_FILL_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /**
     * @brief Records one simulated execution of an order.
     *
     * Partial executions of the same order share an `OrderId` and each have
     * their own `ExecutionId`. The instrument catalog supplies the price
     * scale. Fee and accounting models interpret the executed quantity using
     * the adapter-supplied quantity convention.
     */
    class Fill {
    public:
        /**
         * @brief Records the price and quantity of an execution.
         * @param execution_id Run-unique ID assigned by the execution model and reused on delivery retries.
         * @param order_id ID of the executed order within the simulation run.
         * @param instrument_id Catalog ID of the order's instrument.
         * @param side Executed order's direction from its owner's perspective.
         * @param price Executed price in the instrument's price scale.
         * @param quantity Size of this execution in adapter-supplied quantity units.
         * @param executed_at Simulated execution time in Unix-epoch nanoseconds.
         * @return The fill, or `std::nullopt` for zero quantity.
         * @pre The execution model has checked the order's eligibility and remaining quantity.
         */
        [[nodiscard]] static constexpr std::optional<Fill> from_execution(
            const ExecutionId execution_id, const OrderId order_id,
            const InstrumentId instrument_id, const OrderSide side,
            const Price price, const Quantity quantity, const MarketTimestamp executed_at) noexcept {
            if (quantity.scaled_units() == 0) {
                return std::nullopt;
            }
            return Fill{execution_id, order_id, instrument_id, side, price, quantity, executed_at};
        }

        /// Returns the run-scoped ID of this execution.
        [[nodiscard]] constexpr ExecutionId execution_id() const noexcept {
            return execution_id_;
        }

        /// Returns simulated execution time. Event delivery may occur later.
        [[nodiscard]] constexpr MarketTimestamp executed_at() const noexcept {
            return executed_at_;
        }

        /// Returns the ID shared by executions of this order.
        [[nodiscard]] constexpr OrderId order_id() const noexcept {
            return order_id_;
        }

        /// Returns the actual execution price in the instrument's price scale.
        [[nodiscard]] constexpr Price price() const noexcept {
            return price_;
        }

        /// Returns the positive executed quantity in adapter-supplied units.
        [[nodiscard]] constexpr Quantity quantity() const noexcept {
            return quantity_;
        }

        /// Returns the catalog ID of the executed instrument.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

        /// Returns the buy or sell direction from the order owner's perspective.
        [[nodiscard]] constexpr OrderSide side() const noexcept {
            return side_;
        }

        /// Compares the execution identity and all recorded details.
        friend constexpr bool operator==(const Fill& left, const Fill& right) noexcept {
            return left.execution_id_ == right.execution_id_ && left.order_id_ == right.order_id_ &&
                   left.instrument_id_ == right.instrument_id_ && left.side_ == right.side_ &&
                   left.price_.scaled_units() == right.price_.scaled_units() &&
                   left.quantity_.scaled_units() == right.quantity_.scaled_units() &&
                   left.executed_at_ == right.executed_at_;
        }

    private:
        constexpr Fill(
            const ExecutionId execution_id, const OrderId order_id,
            const InstrumentId instrument_id, const OrderSide side,
            const Price price, const Quantity quantity, const MarketTimestamp executed_at) noexcept
            : executed_at_{executed_at}, execution_id_{execution_id}, order_id_{order_id}, price_{price},
              quantity_{quantity}, instrument_id_{instrument_id}, side_{side} {}

        MarketTimestamp executed_at_;
        ExecutionId execution_id_;
        OrderId order_id_;
        Price price_;
        Quantity quantity_;
        InstrumentId instrument_id_;
        OrderSide side_;
    };

    static_assert(sizeof(Fill) <= 48);
    static_assert(std::is_trivially_copyable_v<Fill>);

}  // namespace orvyquant

#endif
