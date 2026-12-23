#ifndef ORVYQUANT_DOMAIN_REPLAY_CONTROL_EVENT_HPP
#define ORVYQUANT_DOMAIN_REPLAY_CONTROL_EVENT_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    namespace detail {
        class ExecutionReplayState;
    }

    /// Engine-owned timer actions that share the replay event clock.
    enum class ReplayControlKind : std::uint8_t {
        OrderArrival,
        CancellationEffectiveness,
    };

    /**
     * @brief A scheduled engine control action that is never delivered to strategy callbacks.
     * @details Control actions participate in replay timestamp ordering. They
     * carry no market observation and are created by the engine, not feed adapters.
     */
    class ReplayControlEvent {
    public:
        [[nodiscard]] constexpr ReplayControlKind kind() const noexcept { return kind_; }
        [[nodiscard]] constexpr MarketTimestamp effective_at() const noexcept {
            return effective_at_;
        }
        [[nodiscard]] constexpr OrderId order_id() const noexcept { return order_id_; }
        [[nodiscard]] constexpr OrderCancelRequestId cancel_request_id() const noexcept {
            return cancel_request_id_;
        }

    private:
        friend class detail::ExecutionReplayState;

        [[nodiscard]] static constexpr ReplayControlEvent order_arrival(
                const OrderId order_id, const MarketTimestamp effective_at) noexcept {
            return ReplayControlEvent{ReplayControlKind::OrderArrival, effective_at,
                                      order_id, OrderCancelRequestId{}};
        }

        [[nodiscard]] static constexpr ReplayControlEvent cancellation_effectiveness(
                const OrderCancelRequestId request_id, const OrderId order_id,
                const MarketTimestamp effective_at) noexcept {
            return ReplayControlEvent{ReplayControlKind::CancellationEffectiveness,
                                      effective_at, order_id, request_id};
        }

        constexpr ReplayControlEvent(const ReplayControlKind kind,
                                     const MarketTimestamp effective_at,
                                     const OrderId order_id,
                                     const OrderCancelRequestId cancel_request_id) noexcept
            : effective_at_{effective_at}, order_id_{order_id},
              cancel_request_id_{cancel_request_id}, kind_{kind} {}

        MarketTimestamp effective_at_;
        OrderId order_id_;
        OrderCancelRequestId cancel_request_id_;
        ReplayControlKind kind_;
    };

    static_assert(std::is_trivially_copyable_v<ReplayControlEvent>);

} // namespace orvyquant

#endif
