#include "orvyquant/domain/headers/orders/working_order.hpp"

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
    using orvyquant::WorkingOrder;

    constexpr InstrumentId instrument{42};
    constexpr OrderId id{7};
    constexpr auto limit = Price::from_scaled_units(10205).value();

    constexpr WorkingOrder order(const std::uint64_t requested) {
        const auto size = Quantity::from_scaled_units(requested).value();
        return WorkingOrder::from_accepted(id, *OrderRequest::limit(
            instrument, OrderSide::Buy, size, limit));
    }

    constexpr Fill execution(const std::uint64_t executed, const OrderId order_id = id,
                             const InstrumentId instrument_id = instrument,
                             const OrderSide side = OrderSide::Buy) {
        return *Fill::from_execution(ExecutionId{executed}, order_id, instrument_id, side, limit,
                                     Quantity::from_scaled_units(executed).value(),
                                     MarketTimestamp{});
    }

    constexpr bool has_state(const WorkingOrder& working, const OrderStatus status,
                             const std::uint64_t filled, const std::uint64_t open) {
        return working.status() == status &&
               working.filled_quantity().scaled_units() == filled &&
               working.open_quantity().scaled_units() == open;
    }

    constexpr bool can_fill_in_parts() {
        auto working = order(100);
        return working.id() == id &&
               working.request().limit_price()->scaled_units() == limit.scaled_units() &&
               has_state(working, OrderStatus::Working, 0, 100) &&
               working.apply_fill(execution(30)) &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70) &&
               working.apply_fill(execution(70)) &&
               has_state(working, OrderStatus::Filled, 100, 0) &&
               !working.cancel() && !working.expire() &&
               working.apply_fill(execution(1)).error() == ApplyFillError::OrderClosed &&
               has_state(working, OrderStatus::Filled, 100, 0);
    }

    constexpr bool rejects_mismatched_and_excess_fills() {
        auto working = order(100);
        const auto wrong_order = working.apply_fill(execution(10, OrderId{8}));
        const auto wrong_instrument = working.apply_fill(execution(10, id, InstrumentId{43}));
        const auto wrong_side = working.apply_fill(execution(10, id, instrument, OrderSide::Sell));
        return wrong_order.error() == ApplyFillError::OrderMismatch &&
               wrong_instrument.error() == ApplyFillError::OrderMismatch &&
               wrong_side.error() == ApplyFillError::OrderMismatch &&
               has_state(working, OrderStatus::Working, 0, 100) &&
               working.apply_fill(execution(30)) &&
               working.apply_fill(execution(71, OrderId{8})).error() == ApplyFillError::OrderMismatch &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70) &&
               working.apply_fill(execution(71)).error() == ApplyFillError::ExcessQuantity &&
               has_state(working, OrderStatus::PartiallyFilled, 30, 70);
    }

    constexpr bool closes_without_losing_executions() {
        auto canceled = order(100);
        auto expired = order(100);
        return canceled.apply_fill(execution(30)) && expired.apply_fill(execution(70)) &&
               canceled.cancel() && expired.expire() &&
               !canceled.expire() && !expired.cancel() &&
               canceled.apply_fill(execution(70)).error() == ApplyFillError::OrderClosed &&
               expired.apply_fill(execution(30)).error() == ApplyFillError::OrderClosed &&
               has_state(canceled, OrderStatus::Canceled, 30, 0) &&
               has_state(expired, OrderStatus::Expired, 70, 0) &&
               canceled.request().quantity().scaled_units() == 100 &&
               expired.request().quantity().scaled_units() == 100;
    }

    constexpr bool handles_quantity_at_the_limit() {
        constexpr auto max_units = std::numeric_limits<std::uint64_t>::max();
        auto working = order(max_units);
        return working.apply_fill(execution(max_units - 1)) &&
               working.apply_fill(execution(2)).error() == ApplyFillError::ExcessQuantity &&
               has_state(working, OrderStatus::PartiallyFilled, max_units - 1, 1) &&
               working.apply_fill(execution(1)) &&
               has_state(working, OrderStatus::Filled, max_units, 0);
    }

    static_assert(can_fill_in_parts());
    static_assert(rejects_mismatched_and_excess_fills());
    static_assert(closes_without_losing_executions());
    static_assert(handles_quantity_at_the_limit());
    static_assert(!std::is_default_constructible_v<WorkingOrder>);
    static_assert(noexcept(std::declval<WorkingOrder&>().apply_fill(std::declval<const Fill&>())));

}  // namespace

int main() {}
