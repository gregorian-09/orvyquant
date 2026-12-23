#ifndef ORVYQUANT_DOMAIN_ORDER_CANCELLATION_HPP
#define ORVYQUANT_DOMAIN_ORDER_CANCELLATION_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_status.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <compare>
#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Caller-assigned idempotency key for one cancel request within a run.
    struct OrderCancelRequestId {
        std::uint64_t sequence;
        OrderSubmitterId submitter;

        friend constexpr auto operator<=>(const OrderCancelRequestId &, const OrderCancelRequestId &) = default;
    };

    /// Outcome of a cancellation request under its configured timing model.
    enum class OrderCancelResult : std::uint8_t {
        Canceled,        ///< The order was live and its remaining quantity was canceled.
        TooLateToCancel, ///< The order was already terminal when the request was processed.
        Pending,         ///< Request was accepted; effectiveness is scheduled for later.
    };

    /// Errors returned before a cancellation request is recorded.
    enum class OrderCancelError : std::uint8_t {
        UnknownOrder,              ///< No accepted order has the supplied ID.
        ConflictingRequest,        ///< The request key was reused with a different order ID.
        SchedulingRejected,        ///< The cancellation report could not enter the replay queue.
        MutationInProgress,        ///< A reentrant order mutation was rejected.
        LifecycleFeePostingFailed, ///< Lifecycle fee accounting rejected cancellation.
        ReservationFailed,         ///< Capital reservation release could not be staged.
        EligibilityTimeInvalid,    ///< The timing policy returned an unusable effective time.
    };

    /// Receipt for a cancellation request and an exact retry.
    struct OrderCancelReceipt {
        OrderCancelRequestId request_id;
        OrderId order_id;
        OrderCancelResult result;
        bool is_new;
    };

    static_assert(sizeof(OrderCancelRequestId) <= 16);
    static_assert(sizeof(OrderCancelReceipt) <= 32);
    static_assert(std::is_trivially_copyable_v<OrderCancelRequestId>);
    static_assert(std::is_trivially_copyable_v<OrderCancelReceipt>);

    /**
     * @brief Auditable cancellation result with the final order-state snapshot.
     *
     * The effective change and report share a timestamp in the current engine
     * path. `requested_at` may precede it while a cancellation is pending.
     * Quantities use the order's adapter-supplied unit convention.
     */
    class OrderCancelReport {
    public:
        [[nodiscard]] static constexpr OrderCancelReport from_order(
                const OrderCancelRequestId request_id, const OrderCancelResult result,
                const WorkingOrder &order, const MarketTimestamp requested_at,
                const MarketTimestamp effective_at) noexcept {
            return OrderCancelReport{request_id, order.id(), result, order.request().instrument_id(),
                                     order.status(), order.closure_reason(), requested_at, effective_at,
                                     order.filled_quantity(), order.open_quantity()};
        }

        [[nodiscard]] constexpr OrderCancelRequestId request_id() const noexcept { return request_id_; }
        [[nodiscard]] constexpr OrderId order_id() const noexcept { return order_id_; }
        [[nodiscard]] constexpr OrderCancelResult result() const noexcept { return result_; }
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept { return instrument_id_; }
        [[nodiscard]] constexpr OrderStatus order_status() const noexcept { return order_status_; }
        [[nodiscard]] constexpr OrderClosureReason closure_reason() const noexcept { return closure_reason_; }
        [[nodiscard]] constexpr MarketTimestamp requested_at() const noexcept { return requested_at_; }
        [[nodiscard]] constexpr MarketTimestamp effective_at() const noexcept { return effective_at_; }
        [[nodiscard]] constexpr Quantity filled_quantity() const noexcept { return filled_quantity_; }
        [[nodiscard]] constexpr Quantity open_quantity() const noexcept { return open_quantity_; }

    private:
        constexpr OrderCancelReport(const OrderCancelRequestId request_id, const OrderId order_id,
                                    const OrderCancelResult result, const InstrumentId instrument_id, const OrderStatus order_status,
                                    const OrderClosureReason closure_reason, const MarketTimestamp requested_at, // NOLINT(bugprone-easily-swappable-parameters): requested and effective timestamps are ordered report fields.
                                    const MarketTimestamp effective_at, const Quantity filled_quantity,          // NOLINT(bugprone-easily-swappable-parameters): filled and open sizes are ordered report fields.
                                    const Quantity open_quantity) noexcept
            : requested_at_{requested_at}, effective_at_{effective_at}, filled_quantity_{filled_quantity},
              open_quantity_{open_quantity}, request_id_{request_id}, order_id_{order_id},
              instrument_id_{instrument_id}, result_{result}, order_status_{order_status},
              closure_reason_{closure_reason} {}

        MarketTimestamp requested_at_;
        MarketTimestamp effective_at_;
        Quantity filled_quantity_;
        Quantity open_quantity_;
        OrderCancelRequestId request_id_;
        OrderId order_id_;
        InstrumentId instrument_id_;
        OrderCancelResult result_;
        OrderStatus order_status_;
        OrderClosureReason closure_reason_;
    };

    static_assert(sizeof(OrderCancelReport) <= 80);
    static_assert(std::is_trivially_copyable_v<OrderCancelReport>);

} // namespace orvyquant

#endif
