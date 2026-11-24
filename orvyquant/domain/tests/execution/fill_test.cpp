#include "orvyquant/domain/headers/execution/fill.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderSide;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr OrderId order{7};
    constexpr ExecutionId first_id{101};
    constexpr ExecutionId second_id{102};
    constexpr InstrumentId instrument{42};
    constexpr MarketTimestamp first_time{std::chrono::nanoseconds{10}};
    constexpr MarketTimestamp second_time{std::chrono::nanoseconds{20}};
    constexpr auto first_price = Price::from_scaled_units(10205).value();
    constexpr auto second_price = Price::from_scaled_units(10206).value();
    constexpr auto first_size = Quantity::from_scaled_units(30).value();
    constexpr auto second_size = Quantity::from_scaled_units(70).value();

    constexpr auto first = Fill::from_execution(
        first_id, order, instrument, OrderSide::Buy, first_price, first_size, first_time);
    constexpr auto second = Fill::from_execution(
        second_id, order, instrument, OrderSide::Buy, second_price, second_size, second_time);
    static_assert(first && second && first->order_id() == order && second->order_id() == order);
    static_assert(first->execution_id() == first_id && second->execution_id() == second_id);
    static_assert(first->instrument_id() == instrument && first->side() == OrderSide::Buy);
    static_assert(first->executed_at() == first_time && second->executed_at() == second_time);
    static_assert(first->price().scaled_units() == 10205 && second->price().scaled_units() == 10206);
    static_assert(first->quantity().scaled_units() == 30 && second->quantity().scaled_units() == 70);

    static_assert(!Fill::from_execution(
        first_id, order, instrument, OrderSide::Sell, first_price, Quantity{}, first_time));

    constexpr auto max_units = std::numeric_limits<std::uint64_t>::max();
    constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
    constexpr auto extreme = Fill::from_execution(
        ExecutionId{max_units}, OrderId{max_units}, instrument,
        OrderSide::Sell, Price::from_scaled_units(min_price).value(),
        Quantity::from_scaled_units(max_units).value(), first_time);
    static_assert(extreme && extreme->order_id() == OrderId{max_units});
    static_assert(extreme->side() == OrderSide::Sell && extreme->price().scaled_units() == min_price);
    static_assert(extreme->quantity().scaled_units() == max_units);
    static_assert(!std::is_default_constructible_v<Fill>);
    static_assert(noexcept(Fill::from_execution(
        first_id, order, instrument, OrderSide::Buy, first_price, first_size, first_time)));

}  // namespace

int main() {}
