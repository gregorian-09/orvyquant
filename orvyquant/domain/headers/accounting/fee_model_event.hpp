#ifndef ORVYQUANT_DOMAIN_FEE_MODEL_EVENT_HPP
#define ORVYQUANT_DOMAIN_FEE_MODEL_EVENT_HPP

#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Lifecycle transition that a fee model may assess independently of a fill.
    enum class OrderLifecycleFeeKind : std::uint8_t {
        Accepted,
        Rejected,
        Triggered,
        CancellationRequested,
        CancellationEffective,
        Expired,
        RunEnded,
        Replaced,
    };

    /** Stable identity for one order lifecycle fee decision within a run. */
    struct OrderLifecycleFeeEventId {
        OrderLifecycleFeeKind kind;
        std::variant<OrderSubmissionId, OrderCancelRequestId> source;
        std::optional<OrderId> order_id;

        friend constexpr auto operator<=>(const OrderLifecycleFeeEventId &,
                                          const OrderLifecycleFeeEventId &) = default;
    };

    static_assert(sizeof(OrderLifecycleFeeEventId) <= 48);
    static_assert(std::is_trivially_copyable_v<OrderLifecycleFeeEventId>);

    /**
     * @brief Borrowed order facts for one non-fill lifecycle fee decision.
     *
     * Accepted and rejected submissions have no `before` snapshot. Rejections
     * have no order ID and are identified by their submission key. Trigger,
     * cancellation, expiry, run-end, and replacement transitions provide the relevant
     * before/after snapshots when they exist. The event is borrowed only for
     * `prepare_lifecycle()`; a proposal must own data it retains.
     */
    struct OrderLifecycleFeeEvent {
        OrderLifecycleFeeEventId id;
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): borrowed for preparation only to avoid copying an order request.
        const OrderRequest &request;
        const WorkingOrder *before{};
        const WorkingOrder *after{};
        MarketTimestamp requested_at;
        MarketTimestamp effective_at;
        OrderClosureReason closure_reason{OrderClosureReason::None};
    };

    /**
     * @brief Borrowed facts for assessing fees on one proposed fill.
     *
     * `order_before` is the accepted order snapshot before applying `fill`.
     * `order_after` is the staged snapshot after applying exactly that fill.
     * The snapshots and fill remain valid during fee preparation only.
     *
     * A fee model can use the transition to charge on the first partial fill,
     * on completion, or according to another user-defined rule.
     *
     * @pre `fill` is a newly validated execution for `order_before`.
     * @pre Both order snapshots identify the same accepted order, and
     *      `order_after` is the result of applying exactly `fill` to `order_before`.
     * @note All references are borrowed for fee preparation. A proposal must
     *       own any data it needs after preparation returns.
     */
    struct FeeModelEvent {
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): these snapshots are borrowed only during fee preparation.
        const Fill &fill; ///< New execution being assessed.
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): these snapshots are borrowed only during fee preparation.
        const WorkingOrder &order_before; ///< Order state before this execution.
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): these snapshots are borrowed only during fee preparation.
        const WorkingOrder &order_after; ///< Staged order state after this execution.
    };

    /**
     * @brief Borrowed point-in-time facts for estimating one order's remaining fee reserve.
     *
     * The fee model may inspect its committed state and the working order to
     * report charges that remain possible, including fees accrued but not yet
     * posted. The estimate must not mutate that state or retain this reference.
     */
    struct FeeReserveEstimateEvent {
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): borrowed for one read-only estimate call.
        const WorkingOrder &order; ///< Accepted order, including partial fills and current status.
        MarketTimestamp as_of;     ///< Capital decision time for the estimate.
    };

} // namespace orvyquant

#endif
