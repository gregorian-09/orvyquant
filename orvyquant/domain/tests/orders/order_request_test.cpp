#include "orvyquant/domain/headers/orders/order_request.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderType;
    using orvyquant::OrderValidity;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::TimeInForce;

    constexpr InstrumentId instrument{42};
    constexpr auto size = Quantity::from_scaled_units(100).value();
    constexpr auto price = Price::from_scaled_units(10205).value();

    constexpr auto market = OrderRequest::market(instrument, OrderSide::Buy, size);
    static_assert(market && market->type() == OrderType::Market);
    static_assert(market->instrument_id() == instrument);
    static_assert(market->side() == OrderSide::Buy);
    static_assert(market->quantity().scaled_units() == 100);
    constexpr auto resized_market = market->with_quantity(Quantity::from_scaled_units(50).value());
    static_assert(resized_market && resized_market->quantity().scaled_units() == 50 &&
                  resized_market->instrument_id() == instrument && resized_market->side() == OrderSide::Buy);
    static_assert(!market->with_quantity(Quantity{}));
    constexpr auto reduce_only_market = market->with_reduce_only();
    static_assert(reduce_only_market.reduce_only() && !market->reduce_only());
    static_assert(!reduce_only_market.with_reduce_only(false).reduce_only());
    static_assert(!market->limit_price());
    static_assert(market->time_in_force() == TimeInForce::GoodTillCanceled);

    constexpr auto limit = OrderRequest::limit(instrument, OrderSide::Sell, size, price);
    static_assert(limit && limit->type() == OrderType::Limit);
    static_assert(limit->side() == OrderSide::Sell);
    static_assert(limit->limit_price() && limit->limit_price()->scaled_units() == 10205);

    constexpr MarketTimestamp expiry{std::chrono::nanoseconds{1234}};
    constexpr auto good_till_date = OrderRequest::limit(
            instrument, OrderSide::Buy, size, price, OrderValidity::good_till_date(expiry));
    static_assert(good_till_date && good_till_date->expires_at() == expiry);
    constexpr auto immediate = OrderRequest::market(
            instrument, OrderSide::Buy, size, OrderValidity::immediate_or_cancel());
    static_assert(immediate && immediate->time_in_force() == TimeInForce::ImmediateOrCancel);
    constexpr auto day = OrderRequest::market(
            instrument, OrderSide::Buy, size, OrderValidity::day());
    static_assert(day && day->time_in_force() == TimeInForce::Day && !day->expires_at());
    constexpr auto fill_or_kill = OrderRequest::market(
            instrument, OrderSide::Buy, size, OrderValidity::fill_or_kill());
    static_assert(fill_or_kill && fill_or_kill->time_in_force() == TimeInForce::FillOrKill);
    constexpr auto unresolved = OrderRequest::market(
            instrument, OrderSide::Buy, size, OrderValidity::unresolved());
    static_assert(unresolved && unresolved->time_in_force() == TimeInForce::Unresolved);

    constexpr auto zero_price = OrderRequest::limit(instrument, OrderSide::Buy, size, Price{});
    static_assert(zero_price && zero_price->type() == OrderType::Limit);
    static_assert(zero_price->limit_price() && zero_price->limit_price()->scaled_units() == 0);
    static_assert(!OrderRequest::market(instrument, OrderSide::Buy, Quantity{}));
    static_assert(!OrderRequest::market(instrument, static_cast<OrderSide>(255), size));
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

} // namespace

int main() {}
