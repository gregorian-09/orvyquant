#ifndef ORVYQUANT_DOMAIN_ORDER_REQUEST_HPP
#define ORVYQUANT_DOMAIN_ORDER_REQUEST_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Price instruction carried by an order request.
    enum class OrderType : std::uint8_t { Market, Limit };

    /**
     * @brief A strategy's request to submit a market or limit order.
     *
     * The request carries a positive quantity in adapter-supplied units. The
     * instrument catalog supplies the price scale. Order acceptance, tick and
     * lot rules, and execution timing are handled when the request is processed.
     */
    class OrderRequest {
    public:
        /**
         * @brief Creates a request with no price limit.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @return The request, or `std::nullopt` for zero quantity.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> market(
            const InstrumentId instrument_id, const OrderSide side,
            const Quantity quantity) noexcept {
            return make(instrument_id, side, quantity, std::nullopt);
        }

        /**
         * @brief Creates a request with an explicit limit price.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param limit_price Maximum buy price or minimum sell price in the instrument scale.
         * @return The request, or `std::nullopt` for zero quantity.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> limit(
            const InstrumentId instrument_id, const OrderSide side,
            const Quantity quantity, const Price limit_price) noexcept {
            return make(instrument_id, side, quantity, limit_price);
        }

        /// Returns the instrument targeted by this request.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

        /// Returns the requested buy or sell direction.
        [[nodiscard]] constexpr OrderSide side() const noexcept {
            return side_;
        }

        /// Returns the positive requested size in adapter-supplied units.
        [[nodiscard]] constexpr Quantity quantity() const noexcept {
            return quantity_;
        }

        /// Returns whether the request carries a limit price.
        [[nodiscard]] constexpr OrderType type() const noexcept {
            return limit_price_ ? OrderType::Limit : OrderType::Market;
        }

        /// Returns the limit price, or an empty result for a market request.
        [[nodiscard]] constexpr std::optional<Price> limit_price() const noexcept {
            return limit_price_;
        }

    private:
        [[nodiscard]] static constexpr std::optional<OrderRequest> make(
            const InstrumentId instrument_id, const OrderSide side,
            const Quantity quantity, const std::optional<Price> limit_price) noexcept {
            if (quantity.scaled_units() == 0) {
                return std::nullopt;
            }
            return OrderRequest{instrument_id, side, quantity, limit_price};
        }

        constexpr OrderRequest(const InstrumentId instrument_id, const OrderSide side,
                               const Quantity quantity, const std::optional<Price> limit_price) noexcept
            : limit_price_{limit_price}, quantity_{quantity}, instrument_id_{instrument_id}, side_{side} {}

        std::optional<Price> limit_price_;
        Quantity quantity_;
        InstrumentId instrument_id_;
        OrderSide side_;
    };

    static_assert(sizeof(OrderRequest) <= 32);
    static_assert(std::is_trivially_copyable_v<OrderRequest>);

}  // namespace orvyquant

#endif
