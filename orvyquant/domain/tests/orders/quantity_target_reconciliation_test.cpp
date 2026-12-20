#include "orvyquant/domain/headers/orders/quantity_target_reconciliation.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <cstdint>
#include <limits>

namespace {

    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::Position;
    using orvyquant::PositionSide;
    using orvyquant::PositionTarget;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::QuantityTargetReconciliationError;
    using orvyquant::reconcile_quantity_target;
    using orvyquant::WorkingOrder;
    namespace test_support = orvyquant::test_support;

    constexpr InstrumentId instrument{17};
    constexpr auto price = test_support::must_have_value(Price::from_scaled_units(100));

    template <typename Value>
    bool has_error(
            const orvyquant::Result<Value, QuantityTargetReconciliationError> &result,
            const QuantityTargetReconciliationError expected) noexcept {
        if (result.has_value()) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr PositionTarget target(const PositionSide side, const std::uint64_t units,
                                    const InstrumentId target_instrument = instrument) {
        return test_support::must_have_value(PositionTarget::make(
                target_instrument, side, quantity(units)));
    }

    constexpr WorkingOrder order(const std::uint64_t id, const OrderSide side,
                                 const std::uint64_t units, const InstrumentId order_instrument = instrument,
                                 const bool contingent = false) {
        const auto request = test_support::must_have_value(
                OrderRequest::market(order_instrument, side, quantity(units)));
        return WorkingOrder::from_accepted(OrderId{id}, request, contingent);
    }

    constexpr Fill fill(const std::uint64_t order_id, const OrderSide side, const std::uint64_t units) {
        return test_support::must_have_value(Fill::from_execution(
                ExecutionId{order_id}, OrderId{order_id}, instrument, side, price,
                quantity(units), MarketTimestamp{}));
    }

    /** @brief Confirms pending cancellation remains part of projected exposure. */
    bool pending_cancel_quantity_prevents_duplicate_target_orders() {
        auto position = Position{instrument};
        if (!position.apply_fill(fill(1, OrderSide::Buy, 40))) {
            return false;
        }
        auto pending_cancel = order(2, OrderSide::Buy, 60);
        if (!pending_cancel.request_cancel()) {
            return false;
        }
        const std::array orders{pending_cancel};
        const auto result = reconcile_quantity_target(target(PositionSide::Long, 100), position, orders);
        return result && !result.value().has_value() &&
               pending_cancel.status() == OrderStatus::PendingCancel &&
               pending_cancel.open_quantity().scaled_units() == 60;
    }

    /** @brief Checks target delta against partial-order remainder and opposite-side quantity. */
    bool partial_fill_and_opposing_order_are_reconciled_by_open_remainder() {
        auto position = Position{instrument};
        if (!position.apply_fill(fill(3, OrderSide::Buy, 30))) {
            return false;
        }
        auto partially_filled = order(4, OrderSide::Buy, 70);
        if (!partially_filled.apply_fill(fill(4, OrderSide::Buy, 20))) {
            return false;
        }
        auto sell = order(5, OrderSide::Sell, 10);
        const std::array orders{partially_filled, sell};
        const auto result = reconcile_quantity_target(target(PositionSide::Long, 100), position, orders);
        return result && result.value().has_value() &&
               result.value()->side == OrderSide::Buy &&
               result.value()->quantity.scaled_units() == 30 &&
               partially_filled.status() == OrderStatus::PartiallyFilled &&
               partially_filled.open_quantity().scaled_units() == 50;
    }

    /** @brief Ensures unrelated and not-yet-eligible orders do not affect this target. */
    bool ignores_other_instruments_and_contingent_orders() {
        const auto position = Position{instrument};
        const std::array orders{
                order(6, OrderSide::Buy, 40, InstrumentId{18}),
                order(7, OrderSide::Buy, 40, instrument, true),
        };
        const auto result = reconcile_quantity_target(target(PositionSide::Long, 100), position, orders);
        return result && result.value().has_value() &&
               result.value()->side == OrderSide::Buy &&
               result.value()->quantity.scaled_units() == 100;
    }

    /** @brief Exercises cancellation of wide intermediate totals before narrowing. */
    bool wide_intermediate_totals_cancel_without_false_overflow() {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        auto position = Position{instrument};
        if (!position.apply_fill(fill(8, OrderSide::Buy, maximum))) {
            return false;
        }
        const std::array orders{
                order(9, OrderSide::Buy, maximum),
                order(10, OrderSide::Sell, maximum),
        };
        const auto result = reconcile_quantity_target(target(PositionSide::Flat, 0), position, orders);
        return result && result.value().has_value() &&
               result.value()->side == OrderSide::Sell &&
               result.value()->quantity.scaled_units() == maximum;
    }

    /** @brief Rejects unrepresentable order deltas and mismatched target instruments. */
    bool rejects_unrepresentable_delta_and_instrument_mismatch() {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        auto position = Position{instrument};
        if (!position.apply_fill(fill(11, OrderSide::Sell, maximum))) {
            return false;
        }
        const std::array<WorkingOrder, 0> no_orders{};
        const auto overflow = reconcile_quantity_target(
                target(PositionSide::Long, maximum), position, no_orders);
        const auto mismatch = reconcile_quantity_target(
                target(PositionSide::Flat, 0, InstrumentId{18}), position, no_orders);
        return has_error(overflow, QuantityTargetReconciliationError::QuantityOutOfRange) &&
               has_error(mismatch, QuantityTargetReconciliationError::InstrumentMismatch) &&
               position.side() == PositionSide::Short &&
               position.quantity().scaled_units() == maximum;
    }

    /** @brief Revalidates public aggregate targets before arithmetic. */
    bool rejects_invalid_aggregate_target() {
        const PositionTarget malformed{
                .instrument_id = instrument,
                .direction = PositionSide::Flat,
                .magnitude = quantity(1),
        };
        const Position position{instrument};
        const std::array<WorkingOrder, 0> no_orders{};
        const auto result = reconcile_quantity_target(malformed, position, no_orders);
        return has_error(result, QuantityTargetReconciliationError::InvalidTarget);
    }

} // namespace

int main() {
    return pending_cancel_quantity_prevents_duplicate_target_orders() &&
                           partial_fill_and_opposing_order_are_reconciled_by_open_remainder() &&
                           ignores_other_instruments_and_contingent_orders() &&
                           wide_intermediate_totals_cancel_without_false_overflow() &&
                           rejects_unrepresentable_delta_and_instrument_mismatch() &&
                           rejects_invalid_aggregate_target()
                   ? 0
                   : 1;
}
