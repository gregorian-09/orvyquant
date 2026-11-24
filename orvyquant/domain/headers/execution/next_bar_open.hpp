#ifndef ORVYQUANT_DOMAIN_NEXT_BAR_OPEN_HPP
#define ORVYQUANT_DOMAIN_NEXT_BAR_OPEN_HPP

#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <optional>
#include <variant>

namespace orvyquant {

    /**
     * @brief Models a market fill at the opening price and start of a bar.
     * @param event The event currently being delivered at its availability time.
     * @param order Current snapshot of an accepted order.
     * @param accepted_at The order's effective acceptance time in Unix-epoch nanoseconds.
     * @param cutoff Acceptance cutoff captured from the same order registry
     *               before exposing this opening to strategy code.
     * @param execution_id Run-unique ID for the fill, reused on delivery retries.
     * @pre Evaluate the opening at delivery, using the pre-opening cutoff for
     *      every order considered at that opening.
     * @return A fill for the entire open quantity, or `std::nullopt` when
     *         the event is ineligible or the order has no eligible quantity.
     *
     * The opening must be for the same instrument and be available at its
     * bar start. Delayed openings, limit orders, and orders accepted after
     * the cutoff are ineligible. The model assumes full liquidity at the
     * opening price and leaves order state unchanged. Apply the returned
     * fill through the order registry.
     */
    [[nodiscard]] constexpr std::optional<Fill> next_bar_open_fill(
        const ReplayEvent& event, const WorkingOrder& order,
        const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff,
        const ExecutionId execution_id) noexcept {
        const auto* opening = std::get_if<BarOpenEvent>(&event.payload());
        if (!opening || !cutoff.includes(order.id()) || accepted_at > opening->starts_at ||
            event.available_at() != opening->starts_at) {
            return std::nullopt;
        }

        const auto request = order.request();
        if (request.type() != OrderType::Market || request.instrument_id() != opening->instrument_id) {
            return std::nullopt;
        }

        return Fill::from_execution(execution_id, order.id(), opening->instrument_id, request.side(),
                                    opening->price, order.open_quantity(), opening->starts_at);
    }

}  // namespace orvyquant

#endif
