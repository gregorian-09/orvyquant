#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace {

    using orvyquant::ApplyFillError;
    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::StopTriggerEvidence;
    using orvyquant::StopTriggerSource;
    using orvyquant::WorkingOrder;
    namespace test_support = orvyquant::test_support;

    constexpr InstrumentId instrument{42};
    constexpr OrderId id{7};
    constexpr auto limit =
            test_support::must_have_value(Price::from_scaled_units(10205));

    constexpr WorkingOrder order(const std::uint64_t requested) {
        const auto size =
                test_support::must_have_value(Quantity::from_scaled_units(requested));
        const auto request = test_support::must_have_value(
                OrderRequest::limit(instrument, OrderSide::Buy, size, limit));
        return WorkingOrder::from_accepted(id, request);
    }

    constexpr Fill execution(const std::uint64_t executed,
                             const OrderId order_id = id,
                             const InstrumentId instrument_id = instrument,
                             const OrderSide side = OrderSide::Buy) {
        return test_support::must_have_value(Fill::from_execution(
                ExecutionId{executed}, order_id, instrument_id, side, limit,
                test_support::must_have_value(Quantity::from_scaled_units(executed)),
                MarketTimestamp{}));
    }

    constexpr bool has_state(const WorkingOrder &working, const OrderStatus status,
                             const std::uint64_t filled, const std::uint64_t open) {
        return working.status() == status &&
               working.filled_quantity().scaled_units() == filled &&
               working.open_quantity().scaled_units() == open;
    }

    constexpr bool can_fill_in_parts() {
        auto working = order(100);
        const auto request_limit = working.request().limit_price();
        return working.id() == id && request_limit.has_value() &&
               request_limit->scaled_units() == limit.scaled_units() &&
               has_state(working, OrderStatus::Working, 0, 100) &&
               working.apply_fill(execution(30)) &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70) &&
               working.apply_fill(execution(70)) &&
               has_state(working, OrderStatus::Filled, 100, 0) && !working.cancel() &&
               !working.expire() &&
               working.apply_fill(execution(1)).error() ==
                       ApplyFillError::OrderClosed &&
               has_state(working, OrderStatus::Filled, 100, 0);
    }

    constexpr bool rejects_mismatched_and_excess_fills() {
        auto working = order(100);
        const auto wrong_order = working.apply_fill(execution(10, OrderId{8}));
        const auto wrong_instrument =
                working.apply_fill(execution(10, id, InstrumentId{43}));
        const auto wrong_side =
                working.apply_fill(execution(10, id, instrument, OrderSide::Sell));
        return wrong_order.error() == ApplyFillError::OrderMismatch &&
               wrong_instrument.error() == ApplyFillError::OrderMismatch &&
               wrong_side.error() == ApplyFillError::OrderMismatch &&
               has_state(working, OrderStatus::Working, 0, 100) &&
               working.apply_fill(execution(30)) &&
               working.apply_fill(execution(71, OrderId{8})).error() ==
                       ApplyFillError::OrderMismatch &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70) &&
               working.apply_fill(execution(71)).error() ==
                       ApplyFillError::ExcessQuantity &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70);
    }

    constexpr bool closes_without_losing_executions() {
        auto canceled = order(100);
        auto expired = order(100);
        return canceled.apply_fill(execution(30)) &&
               expired.apply_fill(execution(70)) && canceled.cancel() &&
               expired.expire() && !canceled.expire() && !expired.cancel() &&
               canceled.apply_fill(execution(70)).error() ==
                       ApplyFillError::OrderClosed &&
               expired.apply_fill(execution(30)).error() ==
                       ApplyFillError::OrderClosed &&
               has_state(canceled, OrderStatus::Canceled, 30, 0) &&
               has_state(expired, OrderStatus::Expired, 70, 0) &&
               canceled.request().quantity().scaled_units() == 100 &&
               expired.request().quantity().scaled_units() == 100;
    }

    /// @brief Keeps a pending-cancel order fill-eligible until cancellation takes
    /// effect.
    constexpr bool cancellation_pending_preserves_partial_fills() {
        auto working = order(100);
        return working.request_cancel() && !working.request_cancel() &&
               has_state(working, OrderStatus::PendingCancel, 0, 100) &&
               working.apply_fill(execution(30)) &&
               has_state(working, OrderStatus::PendingCancel, 30, 70) &&
               working.cancel() && has_state(working, OrderStatus::Canceled, 30, 0) &&
               working.apply_fill(execution(1)).error() ==
                       ApplyFillError::OrderClosed;
    }

    constexpr bool handles_quantity_at_the_limit() {
        constexpr auto max_units = std::numeric_limits<std::uint64_t>::max();
        auto working = order(max_units);
        return working.apply_fill(execution(max_units - 1)) &&
               working.apply_fill(execution(2)).error() ==
                       ApplyFillError::ExcessQuantity &&
               has_state(working, OrderStatus::PartiallyFilled, max_units - 1, 1) &&
               working.apply_fill(execution(1)) &&
               has_state(working, OrderStatus::Filled, max_units, 0);
    }

    /// @brief Exercises stop activation guards and preserves partial-fill state.
    constexpr bool activates_stop_only_on_a_qualifying_observation() {
        constexpr auto request = OrderRequest::stop_market(
                instrument, OrderSide::Buy,
                test_support::must_have_value(Quantity::from_scaled_units(100)), limit,
                StopTriggerSource::TradePrice);
        constexpr auto valid_request = test_support::must_have_value(request);
        auto working = WorkingOrder::from_accepted(id, valid_request);
        return working.apply_fill(execution(1)).error() ==
                       ApplyFillError::StopNotTriggered &&
               working.activate_stop({.triggered_at = MarketTimestamp{},
                                      .observed_price = test_support::must_have_value(
                                              Price::from_scaled_units(99)),
                                      .trigger_level = limit,
                                      .source = StopTriggerSource::TradePrice})
                               .error() == ApplyFillError::TriggerNotReached &&
               !working.is_triggered() &&
               working.activate_stop({.triggered_at = MarketTimestamp{},
                                      .observed_price = limit,
                                      .trigger_level = limit,
                                      .source = StopTriggerSource::TradePrice}) &&
               working.apply_fill(execution(30)) &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70);
    }

    /// @brief Rejects forged trailing thresholds and activates only at the derived
    /// watermark level.
    constexpr bool trailing_activation_requires_the_current_derived_threshold() {
        constexpr auto offset =
                test_support::must_have_value(orvyquant::TrailingStopOffset::absolute(
                        test_support::must_have_value(Price::from_scaled_units(5))));
        constexpr auto request =
                test_support::must_have_value(OrderRequest::trailing_stop_market(
                        instrument, OrderSide::Sell,
                        test_support::must_have_value(Quantity::from_scaled_units(100)),
                        StopTriggerSource::TradePrice, offset));
        auto working = WorkingOrder::from_accepted(id, request);
        if (working.observe_trailing_price(
                    test_support::must_have_value(Price::from_scaled_units(100))) !=
            orvyquant::TrailingReferenceChange::Seeded) {
            return false;
        }
        const StopTriggerEvidence forged{
                .triggered_at = MarketTimestamp{},
                .observed_price =
                        test_support::must_have_value(Price::from_scaled_units(95)),
                .trigger_level =
                        test_support::must_have_value(Price::from_scaled_units(94)),
                .source = StopTriggerSource::TradePrice};
        const StopTriggerEvidence actual{
                .triggered_at = MarketTimestamp{},
                .observed_price =
                        test_support::must_have_value(Price::from_scaled_units(95)),
                .trigger_level =
                        test_support::must_have_value(Price::from_scaled_units(95)),
                .source = StopTriggerSource::TradePrice};
        return working.activate_stop(forged).error() ==
                       ApplyFillError::OrderMismatch &&
               !working.is_triggered() && working.activate_stop(actual) &&
               working.is_triggered();
    }

    static_assert(can_fill_in_parts());
    static_assert(rejects_mismatched_and_excess_fills());
    static_assert(closes_without_losing_executions());
    static_assert(cancellation_pending_preserves_partial_fills());
    static_assert(handles_quantity_at_the_limit());
    static_assert(activates_stop_only_on_a_qualifying_observation());
    static_assert(trailing_activation_requires_the_current_derived_threshold());
    static_assert(!std::is_default_constructible_v<WorkingOrder>);
    static_assert(noexcept(
            std::declval<WorkingOrder &>().apply_fill(std::declval<const Fill &>())));

} // namespace

int main() {
    try {
        return can_fill_in_parts() && rejects_mismatched_and_excess_fills() &&
                               closes_without_losing_executions() &&
                               cancellation_pending_preserves_partial_fills() &&
                               handles_quantity_at_the_limit() &&
                               activates_stop_only_on_a_qualifying_observation() &&
                               trailing_activation_requires_the_current_derived_threshold()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
