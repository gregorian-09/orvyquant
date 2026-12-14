#ifndef ORVYQUANT_DOMAIN_WORKING_ORDER_HPP
#define ORVYQUANT_DOMAIN_WORKING_ORDER_HPP

#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_status.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Reasons an execution cannot be recorded.
    enum class ApplyFillError : std::uint8_t {
        OrderClosed,          ///< The order has reached a terminal state.
        OrderMismatch,        ///< The order ID, instrument, or side differs.
        ExcessQuantity,       ///< The execution exceeds the open quantity.
        UnknownOrder,         ///< No accepted order has the supplied ID.
        ConflictingExecution, ///< A recorded execution ID was reused with different details.
        AdmissionInProgress, ///< Order state may not change during admission or a staged fill.
        InstrumentClosed, ///< The instrument cutoff makes this execution ineligible.
    };

    /**
     * @brief Tracks an accepted order through executions, cancellation, or expiry.
     *
     * Quantities share the instrument's adapter-supplied unit convention.
     * Closing an order preserves its original request and cumulative fills.
     * The engine applies lifecycle changes in simulation order.
     */
    class WorkingOrder {
    public:
        /**
         * @brief Starts tracking an accepted order with zero executed quantity.
         * @param id The order's unique identifier within the run.
         * @param request The accepted request, copied into the order.
         * @pre The engine has completed acceptance checks and reserved the ID
         *      for this order. Use `OrderSubmissions` to accept retryable requests.
         * @return A working order with the full requested quantity open.
         */
        [[nodiscard]] static constexpr WorkingOrder from_accepted(
            const OrderId id, const OrderRequest& request) noexcept {
            return WorkingOrder{id, request};
        }

        /// Returns the order identifier assigned by the engine.
        [[nodiscard]] constexpr OrderId id() const noexcept {
            return id_;
        }

        /// Returns a copy of the accepted request.
        [[nodiscard]] constexpr OrderRequest request() const noexcept {
            return request_;
        }

        /// Returns the current lifecycle status.
        [[nodiscard]] constexpr OrderStatus status() const noexcept {
            return status_;
        }

        /// Returns the generic cause of cancellation or expiry, if terminal for that reason.
        [[nodiscard]] constexpr OrderClosureReason closure_reason() const noexcept {
            return closure_reason_;
        }

        /// Returns the cumulative executed quantity, including after closure.
        [[nodiscard]] constexpr Quantity filled_quantity() const noexcept {
            return filled_quantity_;
        }

        /// Returns the quantity still available for execution, or zero after closure.
        [[nodiscard]] constexpr Quantity open_quantity() const noexcept {
            if (is_terminal(status_)) {
                return Quantity{};
            }
            return *request_.quantity().checked_subtract(filled_quantity_);
        }

        /**
         * @brief Applies one execution and updates the lifecycle status.
         * @param fill An execution in the order's quantity units.
         * @pre The caller checks price and timing and deduplicates delivery.
         *      `OrderSubmissions::apply_fill()` handles deduplication for registered orders.
         * @return Success, or an error that leaves the order unchanged.
         *
         * Errors are checked in order of closure, identity, then quantity.
         */
        [[nodiscard]] constexpr Result<void, ApplyFillError> apply_fill(const Fill& fill) noexcept {
            using Outcome = Result<void, ApplyFillError>;
            if (is_terminal(status_)) {
                return Outcome::failure(ApplyFillError::OrderClosed);
            }
            if (fill.order_id() != id_ || fill.instrument_id() != request_.instrument_id() ||
                fill.side() != request_.side()) {
                return Outcome::failure(ApplyFillError::OrderMismatch);
            }
            const auto total = filled_quantity_.checked_add(fill.quantity());
            const auto requested = request_.quantity().scaled_units();
            if (!total || total->scaled_units() > requested) {
                return Outcome::failure(ApplyFillError::ExcessQuantity);
            }
            filled_quantity_ = *total;
            status_ = total->scaled_units() == requested
                ? OrderStatus::Filled
                : OrderStatus::PartiallyFilled;
            return Outcome::success();
        }

        /// Closes the open quantity on effective cancellation. Returns false if already closed.
        [[nodiscard]] constexpr bool cancel(
            const OrderClosureReason reason = OrderClosureReason::UserRequest) noexcept {
            return close(OrderStatus::Canceled, reason);
        }

        /// Closes the open quantity on effective expiry. Returns false if already closed.
        [[nodiscard]] constexpr bool expire() noexcept {
            return close(OrderStatus::Expired, OrderClosureReason::TimeInForce);
        }

    private:
        constexpr WorkingOrder(const OrderId id, const OrderRequest& request) noexcept
            : request_{request}, id_{id} {}

        constexpr bool close(const OrderStatus status, const OrderClosureReason reason) noexcept {
            if (is_terminal(status_)) {
                return false;
            }
            status_ = status;
            closure_reason_ = reason;
            return true;
        }

        OrderRequest request_;
        OrderId id_;
        Quantity filled_quantity_{};
        OrderStatus status_{OrderStatus::Working};
        OrderClosureReason closure_reason_{OrderClosureReason::None};
    };

    static_assert(sizeof(WorkingOrder) <= 56);
    static_assert(std::is_trivially_copyable_v<WorkingOrder>);

}  // namespace orvyquant

#endif
