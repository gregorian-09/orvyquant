#ifndef ORVYQUANT_DOMAIN_REPLAY_EVENT_HPP
#define ORVYQUANT_DOMAIN_REPLAY_EVENT_HPP

#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/market_data/bar_event.hpp"
#include "orvyquant/domain/headers/market_data/bar_open_event.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/orders/order_update.hpp"

#include <optional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Payloads delivered by market, execution, and accounting replay.
    using ReplayPayload = std::variant<MarketEvent, BarEvent, Fill, OrderUpdate,
                                       BarOpenEvent, FeePosting, QuoteEvent, TradePrintEvent>;

    /**
     * @brief Owns an event payload and its simulated availability time.
     *
     * The payload retains its original observation, execution, or effective
     * time. The replay caller schedules delivery at or after availability
     * and determines the order of events that share a timestamp.
     */
    class ReplayEvent {
    public:
        /**
         * @brief Copies a payload into a replay envelope.
         * @param payload The observation or report to deliver.
         * @param available_at Earliest delivery time in Unix-epoch nanoseconds.
         * @return The event, or `std::nullopt` for a valueless payload or a time
         *         earlier than the payload allows. A completed bar also
         *         preserves the data source's existing availability bound;
         *         quotes and trade prints are unavailable before their source time;
         *         and a fee posting is unavailable before its effective time.
         */
        [[nodiscard]] static constexpr std::optional<ReplayEvent> from_payload(
            const ReplayPayload& payload, const MarketTimestamp available_at) noexcept {
            if (payload.valueless_by_exception() ||
                available_at < std::visit([](const auto& event) { return earliest_delivery(event); },
                                          payload)) {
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

        ReplayPayload payload_;
        MarketTimestamp available_at_;
    };

    static_assert(sizeof(ReplayEvent) <= 96);
    static_assert(std::is_trivially_copyable_v<ReplayEvent>);

}  // namespace orvyquant

#endif
