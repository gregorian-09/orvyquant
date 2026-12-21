#ifndef ORVYQUANT_DOMAIN_ORDER_STATUS_HPP
#define ORVYQUANT_DOMAIN_ORDER_STATUS_HPP

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Lifecycle status of a submitted order.
    enum class OrderStatus : std::uint8_t {
        PendingAcceptance, ///< Submitted and awaiting an acceptance decision.
        Working,           ///< Accepted with its full quantity still open.
        PartiallyFilled,   ///< Some quantity executed and the remainder remains open.
        Filled,            ///< The entire order quantity executed.
        Canceled,          ///< Cancellation closed the remaining quantity.
        Rejected,          ///< The submission was declined.
        Expired,           ///< The order's validity ended with quantity remaining.
        Triggered,         ///< Stop condition met; the order is now marketable or limit-eligible.
        PendingCancel,     ///< Cancellation is pending; the remaining quantity is still executable.
        Contingent,        ///< Accepted but not executable until its parent condition activates it.
    };

    /// Generic reason recorded when an accepted order becomes terminal without filling.
    enum class OrderClosureReason : std::uint8_t {
        None,
        UserRequest,
        CorporateAction,
        TimeInForce,
        RiskPolicy,
        VenuePolicy,
        InstrumentLifecycle,
        RunEnded,
        OcoGroup,
        Replacement,
        CapitalPolicy
    };

    /// Returns whether the lifecycle has ended for this order.
    [[nodiscard]] constexpr bool is_terminal(const OrderStatus status) noexcept {
        switch (status) {
        case OrderStatus::PendingAcceptance:
        case OrderStatus::Working:
        case OrderStatus::Triggered:
        case OrderStatus::PartiallyFilled:
        case OrderStatus::PendingCancel:
        case OrderStatus::Contingent:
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
    static_assert(sizeof(OrderClosureReason) == 1);
    static_assert(std::is_trivially_copyable_v<OrderStatus>);
    static_assert(std::is_trivially_copyable_v<OrderClosureReason>);

} // namespace orvyquant

#endif
