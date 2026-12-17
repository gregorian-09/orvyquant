#ifndef ORVYQUANT_DOMAIN_WORKING_ORDER_HPP
#define ORVYQUANT_DOMAIN_WORKING_ORDER_HPP

#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_status.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Price and simulated time that activated a stop order.
    struct StopTriggerEvidence {
        MarketTimestamp triggered_at; ///< Availability time of the qualifying observation.
        Price observed_price;         ///< Value selected by the request's trigger source.
        Price trigger_level;          ///< Fixed or derived threshold that was crossed.
        StopTriggerSource source{};   ///< Source selected when the request was created.
    };

    static_assert(sizeof(StopTriggerEvidence) <= 32);
    static_assert(std::is_trivially_copyable_v<StopTriggerEvidence>);

    /// Outcome of incorporating an eligible price into a trailing stop watermark.
    enum class TrailingReferenceChange : std::uint8_t { Invalid,
                                                        Unchanged,
                                                        Seeded,
                                                        Advanced };

    /// Reasons an execution cannot be recorded.
    enum class ApplyFillError : std::uint8_t {
        OrderClosed,                ///< The order has reached a terminal state.
        OrderMismatch,              ///< The order ID, instrument, or side differs.
        ExcessQuantity,             ///< The execution exceeds the open quantity.
        UnknownOrder,               ///< No accepted order has the supplied ID.
        ConflictingExecution,       ///< A recorded execution ID was reused with different details.
        AdmissionInProgress,        ///< Order state may not change during admission or a staged fill.
        InstrumentClosed,           ///< The instrument cutoff makes this execution ineligible.
        TriggerNotReached,          ///< The supplied observation does not cross the stop threshold.
        StopNotTriggered,           ///< A conditional order cannot execute before its trigger is recorded.
        InvalidTrailingReference,   ///< The trailing watermark or derived threshold is invalid.
        ReduceOnlyViolation,        ///< The execution would add to or reverse a reduce-only position.
        OrderGroupCapacityExceeded, ///< The execution would exceed the group's shared fill limit.
        OrderNotActive,             ///< A contingent order has not yet become eligible for execution.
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
                const OrderId id, const OrderRequest &request, const bool contingent = false) noexcept {
            return WorkingOrder{id, request, contingent};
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

        /// Returns whether a stop order has been activated.
        [[nodiscard]] constexpr bool is_triggered() const noexcept { return triggered_; }

        /**
         * @brief Activates an accepted contingent order after its parent condition commits.
         * @return True only when this order was contingent and the state changed.
         */
        [[nodiscard]] constexpr bool activate_contingent() noexcept {
            if (status_ != OrderStatus::Contingent) {
                return false;
            }
            status_ = OrderStatus::Working;
            return true;
        }

        /**
         * @brief Resizes a live order's remaining quantity while preserving its fills.
         * @param new_open_quantity New executable remainder in the request's unit convention.
         * @return True when the new total request is representable and this order is live.
         */
        [[nodiscard]] constexpr bool resize_open_quantity(
                const Quantity new_open_quantity) noexcept {
            if (is_terminal(status_) || status_ == OrderStatus::Contingent ||
                new_open_quantity.scaled_units() == 0) {
                return false;
            }
            const auto new_total = filled_quantity_.checked_add(new_open_quantity);
            if (!new_total) {
                return false;
            }
            const auto resized = request_.with_quantity(*new_total);
            if (!resized) {
                return false;
            }
            request_ = *resized;
            return true;
        }

        /// Returns the observation that activated this order, when it is a triggered stop.
        [[nodiscard]] constexpr std::optional<StopTriggerEvidence> trigger_evidence() const noexcept {
            return triggered_ ? std::optional{trigger_evidence_} : std::nullopt;
        }

        /// Returns the favorable high or low watermark for a seeded trailing stop.
        [[nodiscard]] constexpr std::optional<Price> trailing_reference_price() const noexcept {
            return has_trailing_reference_ ? std::optional{trailing_reference_} : std::nullopt;
        }

        /**
         * @brief Seeds or advances a trailing stop's favorable price watermark.
         * @param observed_price Price selected by the request's trigger source.
         * @return The state change, or `Invalid` without mutation for a closed,
         *         triggered, non-trailing, or arithmetically invalid order.
         */
        [[nodiscard]] constexpr TrailingReferenceChange observe_trailing_price(
                const Price observed_price) noexcept {
            if (!request_.is_trailing() || is_triggered() || is_terminal(status_) ||
                !request_.trailing_offset().trigger_level(observed_price, request_.side())) {
                return TrailingReferenceChange::Invalid;
            }
            if (!has_trailing_reference_) {
                trailing_reference_ = observed_price;
                has_trailing_reference_ = true;
                return TrailingReferenceChange::Seeded;
            }
            const auto previous = trailing_reference_.scaled_units();
            const auto current = observed_price.scaled_units();
            const bool favorable = request_.side() == OrderSide::Sell ? current > previous : current < previous;
            if (!favorable) {
                return TrailingReferenceChange::Unchanged;
            }
            trailing_reference_ = observed_price;
            return TrailingReferenceChange::Advanced;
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
            return request_.quantity().checked_subtract(filled_quantity_).value_or(Quantity{});
        }

        /**
         * @brief Creates a transient view capped to the quantity currently executable.
         * @param maximum_open Maximum additional quantity an execution model may propose.
         * @return Empty for zero capacity or an invalid cap; the stored order is unchanged.
         *
         * Replay uses this view for constraints such as reduce-only exposure.
         * It is passed only to the execution policy; the registry always applies
         * resulting fills to the original accepted order.
         */
        [[nodiscard]] constexpr std::optional<WorkingOrder> execution_view(
                const Quantity maximum_open) const noexcept {
            const auto open = open_quantity();
            if (maximum_open.scaled_units() == 0 ||
                maximum_open.scaled_units() > open.scaled_units()) {
                return std::nullopt;
            }
            const auto total = filled_quantity_.checked_add(maximum_open);
            if (!total) {
                return std::nullopt;
            }
            const auto adjusted_request = request_.with_quantity(*total);
            if (!adjusted_request) {
                return std::nullopt;
            }
            auto view = *this;
            view.request_ = *adjusted_request;
            return view;
        }

        /**
         * @brief Applies one execution and updates the lifecycle status.
         * @param fill An execution in the order's quantity units.
         * @pre The caller checks price and timing and deduplicates delivery.
         *      `OrderSubmissions::apply_fill()` handles deduplication for registered orders.
         * @return Success, or an error that leaves the order unchanged.
         *
         * Errors are checked in order of closure, stop activation, identity,
         * and quantity.
         */
        [[nodiscard]] constexpr Result<void, ApplyFillError> apply_fill(const Fill &fill) noexcept {
            using Outcome = Result<void, ApplyFillError>;
            if (is_terminal(status_)) {
                return Outcome::failure(ApplyFillError::OrderClosed);
            }
            if (status_ == OrderStatus::Contingent) {
                return Outcome::failure(ApplyFillError::OrderNotActive);
            }
            if (request_.is_stop() && !is_triggered()) {
                return Outcome::failure(ApplyFillError::StopNotTriggered);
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
            const bool cancel_pending = status_ == OrderStatus::PendingCancel;
            filled_quantity_ = *total;
            if (total->scaled_units() == requested) {
                status_ = OrderStatus::Filled;
            } else if (cancel_pending) {
                status_ = OrderStatus::PendingCancel;
            } else {
                status_ = OrderStatus::PartiallyFilled;
            }
            return Outcome::success();
        }

        /**
         * @brief Activates a stop after its selected observation crosses its threshold.
         * @param evidence Source, price, and availability time of the qualifying observation.
         * @return Success, or an error that leaves the order unchanged.
         *
         * Buy stops trigger at or above the threshold; sell stops trigger at or
         * below it. Triggering does not execute the order or consume liquidity.
         */
        [[nodiscard]] constexpr Result<void, ApplyFillError> activate_stop(
                const StopTriggerEvidence evidence) noexcept {
            using Outcome = Result<void, ApplyFillError>;
            if (is_terminal(status_)) {
                return Outcome::failure(ApplyFillError::OrderClosed);
            }
            if (!request_.is_stop() || is_triggered() ||
                request_.stop_trigger_source() != evidence.source) {
                return Outcome::failure(ApplyFillError::OrderMismatch);
            }
            if (!request_.is_trailing() && evidence.source != StopTriggerSource::Custom &&
                request_.stop_price() != evidence.trigger_level) {
                return Outcome::failure(ApplyFillError::OrderMismatch);
            }
            if (request_.is_trailing() && evidence.source != StopTriggerSource::Custom &&
                !has_trailing_reference_) {
                return Outcome::failure(ApplyFillError::TriggerNotReached);
            }
            if (request_.is_trailing() && evidence.source != StopTriggerSource::Custom &&
                request_.trailing_offset().trigger_level(trailing_reference_, request_.side()) !=
                        evidence.trigger_level) {
                return Outcome::failure(ApplyFillError::OrderMismatch);
            }
            const auto threshold = evidence.trigger_level.scaled_units();
            const auto observed = evidence.observed_price.scaled_units();
            const bool crossed = request_.side() == OrderSide::Buy ? observed >= threshold : observed <= threshold;
            if (evidence.source != StopTriggerSource::Custom && !crossed) {
                return Outcome::failure(ApplyFillError::TriggerNotReached);
            }
            trigger_evidence_ = evidence;
            triggered_ = true;
            status_ = status_ == OrderStatus::PendingCancel
                              ? OrderStatus::PendingCancel
                              : OrderStatus::Triggered;
            return Outcome::success();
        }

        /**
         * @brief Marks a live order as pending cancellation while preserving fill eligibility.
         * @return True only when a new cancellation request changes the state.
         */
        [[nodiscard]] constexpr bool request_cancel() noexcept {
            if (is_terminal(status_) || status_ == OrderStatus::PendingCancel) {
                return false;
            }
            status_ = OrderStatus::PendingCancel;
            return true;
        }

        /// Closes the open quantity on effective cancellation. Returns false if already closed.
        [[nodiscard]] constexpr bool cancel(
                const OrderClosureReason reason = OrderClosureReason::UserRequest) noexcept {
            return close(OrderStatus::Canceled, reason);
        }

        /// Closes the open quantity on effective expiry. Returns false if already closed.
        [[nodiscard]] constexpr bool expire(
                const OrderClosureReason reason = OrderClosureReason::TimeInForce) noexcept {
            return close(OrderStatus::Expired, reason);
        }

    private:
        constexpr WorkingOrder(const OrderId id, const OrderRequest &request,
                               const bool contingent = false) noexcept
            : request_{request}, id_{id},
              status_{contingent ? OrderStatus::Contingent : OrderStatus::Working} {}

        constexpr bool close(const OrderStatus status, const OrderClosureReason reason) noexcept {
            if (is_terminal(status_)) {
                return false;
            }
            status_ = status;
            closure_reason_ = reason;
            return true;
        }

        OrderRequest request_;
        StopTriggerEvidence trigger_evidence_{};
        Price trailing_reference_;
        OrderId id_;
        Quantity filled_quantity_;
        OrderStatus status_{OrderStatus::Working};
        OrderClosureReason closure_reason_{OrderClosureReason::None};
        bool triggered_{};
        bool has_trailing_reference_{};
    };

    static_assert(sizeof(WorkingOrder) <= 128);
    static_assert(std::is_trivially_copyable_v<WorkingOrder>);

} // namespace orvyquant

#endif
