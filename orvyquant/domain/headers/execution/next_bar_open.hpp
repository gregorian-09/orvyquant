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
     * @param order_effective_at The order's venue-effective time in Unix-epoch
     * nanoseconds.
     * @param cutoff Acceptance cutoff captured from the same order registry
     *               before exposing this opening to strategy code.
     * @param execution_id Run-unique ID for the fill, reused on delivery retries.
     * @pre Evaluate the opening at delivery, using the pre-opening cutoff for
     *      every order considered at that opening.
     * @return A fill for the entire open quantity, or `std::nullopt` when
     *         the event is ineligible or the order has no eligible quantity.
     *
     * The opening must be for the same instrument and be available at its
     * bar start. A stop order is eligible only after a prior replay
     * observation triggered it; a triggered stop-limit must also satisfy its
     * limit. Delayed openings, resting limit orders, and orders accepted after
     * the cutoff are ineligible. The model assumes full liquidity at the
     * opening price and leaves order state unchanged. Apply the returned fill
     * through the order registry.
     */
    [[nodiscard]] constexpr std::optional<Fill>
    next_bar_open_fill(const ReplayEvent &event, const WorkingOrder &order,
                       const MarketTimestamp order_effective_at,
                       const OrderAcceptanceCutoff cutoff,
                       const ExecutionId execution_id) noexcept {
        const auto *opening = std::get_if<BarOpenEvent>(&event.payload());
        if ((opening == nullptr) || !cutoff.includes(order.id()) ||
            order_effective_at > opening->starts_at ||
            event.available_at() != opening->starts_at) {
            return std::nullopt;
        }

        const auto request = order.request();
        const bool marketable = request.type() == OrderType::Market ||
                                (request.is_stop() && order.is_triggered());
        if (!marketable || request.instrument_id() != opening->instrument_id) {
            return std::nullopt;
        }
        if (request.is_stop()) {
            const auto evidence = order.trigger_evidence();
            if (!evidence || opening->starts_at < evidence->triggered_at) {
                return std::nullopt;
            }
        }
        if (request.type() == OrderType::StopLimit) {
            const auto limit = request.limit_price();
            if (!limit) {
                return std::nullopt;
            }
            const auto open_price = opening->price.scaled_units();
            if (request.side() == OrderSide::Buy ? open_price > limit->scaled_units()
                                                 : open_price < limit->scaled_units()) {
                return std::nullopt;
            }
        }

        return Fill::from_execution(execution_id, order.id(), opening->instrument_id,
                                    request.side(), opening->price,
                                    order.open_quantity(), opening->starts_at);
    }

    /// Stateless policy object exposing next-bar-open execution capabilities to
    /// replay.
    struct NextBarOpenPolicy {
        [[nodiscard]] constexpr static bool
        supports_time_in_force(const OrderRequest &request) noexcept {
            return request.time_in_force() != TimeInForce::Unresolved;
        }

        /** @brief Identifies this order's one designated opening opportunity.
         * @param event Delivered replay observation.
         * @param order Current order snapshot.
         * @param submitted_at Strategy decision time.
         * @param cutoff Order acceptance snapshot captured before this opening.
         * @return True for the first matching opening after submission, if eligible by identity.
         */
        [[nodiscard]] constexpr static bool designated_opportunity(
                const ReplayEvent &event, const WorkingOrder &order,
                const MarketTimestamp submitted_at,
                const OrderAcceptanceCutoff cutoff) noexcept {
            const auto *opening = std::get_if<BarOpenEvent>(&event.payload());
            const auto request = order.request();
            const bool executable_type = request.type() == OrderType::Market ||
                                         (request.is_stop() && order.is_triggered());
            return opening != nullptr && executable_type &&
                   opening->instrument_id == request.instrument_id() &&
                   opening->starts_at >= submitted_at && cutoff.includes(order.id());
        }

        [[nodiscard]] constexpr static bool
        execution_attempt(const ReplayEvent &event, const WorkingOrder &order,
                          const MarketTimestamp order_effective_at,
                          const OrderAcceptanceCutoff cutoff) noexcept {
            const auto *opening = std::get_if<BarOpenEvent>(&event.payload());
            return (opening != nullptr) &&
                   opening->instrument_id == order.request().instrument_id() &&
                   order_effective_at <= opening->starts_at &&
                   event.available_at() == opening->starts_at &&
                   cutoff.includes(order.id());
        }

        [[nodiscard]] constexpr std::optional<Fill>
        operator()(const ReplayEvent &event, const WorkingOrder &order,
                   const MarketTimestamp order_effective_at,
                   const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution_id) const noexcept {
            return next_bar_open_fill(event, order, order_effective_at, cutoff, execution_id);
        }
    };

} // namespace orvyquant

#endif
