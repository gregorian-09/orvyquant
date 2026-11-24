#include "orvyquant/domain/headers/orders/order_request.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::InstrumentId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderType;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr InstrumentId instrument{42};
    constexpr auto size = Quantity::from_scaled_units(100).value();
    constexpr auto price = Price::from_scaled_units(10205).value();

    constexpr auto market = OrderRequest::market(instrument, OrderSide::Buy, size);
    static_assert(market && market->type() == OrderType::Market);
    static_assert(market->instrument_id() == instrument);
    static_assert(market->side() == OrderSide::Buy);
    static_assert(market->quantity().scaled_units() == 100);
    static_assert(!market->limit_price());

    constexpr auto limit = OrderRequest::limit(instrument, OrderSide::Sell, size, price);
    static_assert(limit && limit->type() == OrderType::Limit);
    static_assert(limit->side() == OrderSide::Sell);
    static_assert(limit->limit_price() && limit->limit_price()->scaled_units() == 10205);

    constexpr auto zero_price = OrderRequest::limit(instrument, OrderSide::Buy, size, Price{});
    static_assert(zero_price && zero_price->type() == OrderType::Limit);
    static_assert(zero_price->limit_price() && zero_price->limit_price()->scaled_units() == 0);
    static_assert(!OrderRequest::market(instrument, OrderSide::Buy, Quantity{}));
    static_assert(!OrderRequest::limit(instrument, OrderSide::Sell, Quantity{}, price));

    constexpr auto max_units = std::numeric_limits<std::uint64_t>::max();
    constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
    constexpr auto extreme = OrderRequest::limit(
        instrument, OrderSide::Buy, Quantity::from_scaled_units(max_units).value(),
        Price::from_scaled_units(min_price).value());
    static_assert(extreme && extreme->quantity().scaled_units() == max_units);
    static_assert(extreme->limit_price()->scaled_units() == min_price);
    static_assert(!std::is_default_constructible_v<OrderRequest>);
    static_assert(noexcept(OrderRequest::market(instrument, OrderSide::Buy, size)));

}  // namespace

int main() {}
