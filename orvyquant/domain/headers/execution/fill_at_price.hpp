#ifndef ORVYQUANT_DOMAIN_FILL_AT_PRICE_HPP
#define ORVYQUANT_DOMAIN_FILL_AT_PRICE_HPP

#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <optional>

namespace orvyquant::detail {

    [[nodiscard]] inline std::optional<Fill> fill_at_price(
            const Price price, const std::optional<Quantity> &remaining_size, const WorkingOrder &order,
            const MarketTimestamp now, const ExecutionId execution) noexcept {
        const auto &request = order.request();
        if (request.is_stop() && !order.is_triggered()) {
            return std::nullopt;
        }
        const auto limit = request.limit_price();
        if (limit && (request.side() == OrderSide::Buy
                              ? price.scaled_units() > limit->scaled_units()
                              : price.scaled_units() < limit->scaled_units())) {
            return std::nullopt;
        }
        auto quantity = order.open_quantity();
        if (remaining_size && remaining_size->scaled_units() < quantity.scaled_units()) {
            quantity = *remaining_size;
        }
        if (quantity.scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution, order.id(), request.instrument_id(), request.side(),
                                    price, quantity, now);
    }

} // namespace orvyquant::detail

#endif
