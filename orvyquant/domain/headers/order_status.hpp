#ifndef ORVYQUANT_DOMAIN_ORDER_STATUS_HPP
#define ORVYQUANT_DOMAIN_ORDER_STATUS_HPP

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Lifecycle status of a submitted order.
    enum class OrderStatus : std::uint8_t {
        PendingAcceptance,  ///< Submitted and awaiting an acceptance decision.
        Working,            ///< Accepted with its full quantity still open.
        PartiallyFilled,    ///< Some quantity executed and the remainder remains open.
        Filled,             ///< The entire order quantity executed.
        Canceled,           ///< Cancellation closed the remaining quantity.
        Rejected,           ///< The submission was declined.
        Expired,            ///< The order's validity ended with quantity remaining.
    };

    /// Returns whether the lifecycle has ended for this order.
    [[nodiscard]] constexpr bool is_terminal(const OrderStatus status) noexcept {
        switch (status) {
            case OrderStatus::PendingAcceptance:
            case OrderStatus::Working:
            case OrderStatus::PartiallyFilled:
                return false;
            case OrderStatus::Filled:
            case OrderStatus::Canceled:
            case OrderStatus::Rejected:
            case OrderStatus::Expired:
                return true;
        }
        return false;
    }

    static_assert(sizeof(OrderStatus) == 1);
    static_assert(std::is_trivially_copyable_v<OrderStatus>);

}  // namespace orvyquant

#endif
