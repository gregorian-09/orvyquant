#ifndef ORVYQUANT_DOMAIN_REPLAY_EVENT_HPP
#define ORVYQUANT_DOMAIN_REPLAY_EVENT_HPP

#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/market_data/bar_event.hpp"
#include "orvyquant/domain/headers/market_data/bar_open_event.hpp"
#include "orvyquant/domain/headers/market_data/depth_frame.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/instruments/instrument_lifecycle.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_update.hpp"
#include "orvyquant/domain/headers/replay/replay_control_event.hpp"

#include <optional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Payloads carried by replay envelopes; internal controls are not strategy callbacks.
    using ReplayPayload = std::variant<MarketEvent, BarEvent, Fill, OrderUpdate, CashPosting,
                                       BarOpenEvent, FeePosting, QuoteEvent, TradePrintEvent,
                                       DepthFrame, LifecycleReplayEvent, OrderCancelReport,
                                       ReplayControlEvent>;

    /**
     * @brief Owns an event payload and its simulated availability time.
     *
     * The payload retains its original observation, execution, or effective
     * time. The replay caller schedules delivery at or after availability
     * and determines the order of events that share a timestamp.
     * A `DepthFrame` still borrows its level arrays after the payload is copied.
     */
    class ReplayEvent {
    public:
        /**
         * @brief Copies a payload into a replay envelope.
         * @param payload The observation or report to deliver. For a `DepthFrame`,
         *                keep the arrays valid and unchanged until delivery.
         * @param available_at Earliest delivery time in Unix-epoch nanoseconds.
         * @return The event, or `std::nullopt` if the payload or depth
         *         observation is valueless or the time is earlier than
         *         the payload allows. A completed bar also
         *         preserves the data source's existing availability bound;
         *         quotes, trade prints, and depth frames preserve their source
         *         time bound; fee postings and cancellation reports are
         *         unavailable before their effective times.
         */
        [[nodiscard]] static constexpr std::optional<ReplayEvent> from_payload(
                const ReplayPayload &payload, const MarketTimestamp available_at) noexcept {
            if (payload.valueless_by_exception()) {
                return std::nullopt;
            }
            bool available = false;
            try {
                available = std::visit([available_at]<typename Event>(const Event &event) {
                    if constexpr (std::is_same_v<Event, DepthFrame>) {
                        return !event.observation.valueless_by_exception() &&
                               available_at >= event.timestamp;
                    } else {
                        return available_at >= earliest_delivery(event);
                    }
                },
                                       payload);
            } catch (const std::bad_variant_access &) {
                return std::nullopt;
            }
            if (!available) {
                return std::nullopt;
            }
            return ReplayEvent{payload, available_at};
        }

        /// Returns the first simulated instant at which this event may be delivered.
        [[nodiscard]] constexpr MarketTimestamp available_at() const noexcept {
            return available_at_;
        }

        /// Borrows the payload for the lifetime of this event.
        [[nodiscard]] constexpr const ReplayPayload& payload() const & noexcept {
            return payload_;
        }

        [[nodiscard]] const ReplayPayload& payload() const && = delete;

    private:
        constexpr ReplayEvent(const ReplayPayload& payload, const MarketTimestamp available_at) noexcept
            : payload_{payload}, available_at_{available_at} {}

        static constexpr MarketTimestamp earliest_delivery(const MarketEvent& event) noexcept {
            return event.timestamp;
        }

        static constexpr MarketTimestamp earliest_delivery(const BarEvent& event) noexcept {
            return event.available_at();
        }

        static constexpr MarketTimestamp earliest_delivery(const BarOpenEvent& event) noexcept {
            return event.starts_at;
        }

        static constexpr MarketTimestamp earliest_delivery(const QuoteEvent& event) noexcept {
            return event.timestamp;
        }

        static constexpr MarketTimestamp earliest_delivery(const TradePrintEvent& event) noexcept {
            return event.timestamp;
        }

        static constexpr MarketTimestamp earliest_delivery(const Fill& event) noexcept {
            return event.executed_at();
        }

        static constexpr MarketTimestamp earliest_delivery(const OrderUpdate& event) noexcept {
            return event.effective_at();
        }

        static constexpr MarketTimestamp earliest_delivery(const FeePosting& event) noexcept {
            return event.posting_time;
        }

        static constexpr MarketTimestamp earliest_delivery(const CashPosting& event) noexcept {
            return event.posting_time;
        }

        static constexpr MarketTimestamp earliest_delivery(const LifecycleReplayEvent& event) noexcept {
            return event.available_at;
        }

        static constexpr MarketTimestamp earliest_delivery(const OrderCancelReport &event) noexcept {
            return event.effective_at();
        }

        static constexpr MarketTimestamp earliest_delivery(const ReplayControlEvent &event) noexcept {
            return event.effective_at();
        }

        ReplayPayload payload_;
        MarketTimestamp available_at_;
    };

    // Supported standard libraries lay out the payload variant differently.
    static_assert(sizeof(ReplayEvent) <= 104);
    static_assert(std::is_trivially_copyable_v<ReplayEvent>);

}  // namespace orvyquant

#endif
