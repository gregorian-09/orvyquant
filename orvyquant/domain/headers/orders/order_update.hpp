#ifndef ORVYQUANT_DOMAIN_ORDER_UPDATE_HPP
#define ORVYQUANT_DOMAIN_ORDER_UPDATE_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_status.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /**
     * @brief Reports a rejection or snapshots the lifecycle of an accepted order.
     *
     * Quantities use the instrument's adapter-supplied units. A terminal
     * update has zero open quantity and retains any prior executed quantity.
     * The caller supplies the effective simulated time. Delivery may occur later.
     */
    class OrderUpdate {
    public:
        /**
         * @brief Copies the current state of an accepted order.
         * @param submission_id Key identifying this order's original submission.
         * @param order Accepted order to snapshot.
         * @param effective_at Effective time in Unix-epoch nanoseconds.
         * @return An update with the order ID, current status, and quantities.
         */
        [[nodiscard]] static constexpr OrderUpdate from_order(
                const OrderSubmissionId submission_id, const WorkingOrder &order,
                const MarketTimestamp effective_at) noexcept {
            return OrderUpdate{submission_id, order.id(), effective_at, order.filled_quantity(),
                               order.open_quantity(), order.request().instrument_id(), order.status(),
                               order.closure_reason(), order.is_triggered()};
        }

        /**
         * @brief Reports a declined submission before any order ID was assigned.
         * @param submission_id Key identifying the declined submission.
         * @param instrument_id Catalog ID of the instrument requested.
         * @param effective_at Time of the decision in Unix-epoch nanoseconds.
         * @return A rejected update with zero filled and open quantity.
         */
        [[nodiscard]] static constexpr OrderUpdate rejected(
                const OrderSubmissionId submission_id, const InstrumentId instrument_id,
                const MarketTimestamp effective_at) noexcept {
            return OrderUpdate{submission_id, std::nullopt, effective_at, Quantity{}, Quantity{},
                               instrument_id, OrderStatus::Rejected, OrderClosureReason::None, false};
        }

        /// Returns the submitter's key for this order request.
        [[nodiscard]] constexpr OrderSubmissionId submission_id() const noexcept {
            return submission_id_;
        }

        /// Returns the accepted order's ID, or `std::nullopt` for rejection.
        [[nodiscard]] constexpr std::optional<OrderId> order_id() const noexcept {
            return order_id_;
        }

        /// Returns the requested instrument's catalog ID.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

        /// Returns the reported lifecycle status.
        [[nodiscard]] constexpr OrderStatus status() const noexcept {
            return status_;
        }

        /// Returns the generic closure reason, or `None` for a live or rejected order.
        [[nodiscard]] constexpr OrderClosureReason closure_reason() const noexcept {
            return closure_reason_;
        }

        /// Returns whether a stop order has triggered, including after a partial fill.
        [[nodiscard]] constexpr bool is_triggered() const noexcept { return triggered_; }

        /// Returns the effective simulated time, independently of delivery time.
        [[nodiscard]] constexpr MarketTimestamp effective_at() const noexcept {
            return effective_at_;
        }

        /// Returns the total executed quantity recorded in this update.
        [[nodiscard]] constexpr Quantity filled_quantity() const noexcept {
            return filled_quantity_;
        }

        /// Returns the quantity still eligible for execution.
        [[nodiscard]] constexpr Quantity open_quantity() const noexcept {
            return open_quantity_;
        }

    private:
        constexpr OrderUpdate(const OrderSubmissionId submission_id, const std::optional<OrderId> order_id,
                              const MarketTimestamp effective_at, const Quantity filled_quantity, // NOLINT(bugprone-easily-swappable-parameters): filled and open quantity are ordered snapshots from the same transition.
                              const Quantity open_quantity, const InstrumentId instrument_id,
                              const OrderStatus status, const OrderClosureReason closure_reason,
                              const bool triggered) noexcept
            : submission_id_{submission_id}, order_id_{order_id}, effective_at_{effective_at},
              filled_quantity_{filled_quantity}, open_quantity_{open_quantity},
              instrument_id_{instrument_id}, status_{status}, closure_reason_{closure_reason},
              triggered_{triggered} {}

        OrderSubmissionId submission_id_;
        std::optional<OrderId> order_id_;
        MarketTimestamp effective_at_;
        Quantity filled_quantity_;
        Quantity open_quantity_;
        InstrumentId instrument_id_;
        OrderStatus status_;
        OrderClosureReason closure_reason_;
        bool triggered_;
    };

    static_assert(sizeof(OrderUpdate) <= 64);
    static_assert(std::is_trivially_copyable_v<OrderUpdate>);

} // namespace orvyquant

#endif
