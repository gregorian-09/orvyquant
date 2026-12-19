#include "orvyquant/domain/headers/accounting/fee_posting.hpp"

#include <chrono>

namespace {

    using orvyquant::CurrencyId;
    using orvyquant::FeeCategoryId;
    using orvyquant::FeePosting;
    using orvyquant::MarketTimestamp;
    using orvyquant::Money;
    using orvyquant::OrderId;

    constexpr CurrencyId usd{1};
    constexpr OrderId order{42};
    constexpr FeeCategoryId commission{1};
    constexpr FeeCategoryId liquidity_rebate{2};
    constexpr MarketTimestamp execution_time{std::chrono::seconds{10}};
    constexpr MarketTimestamp completion_time{std::chrono::seconds{20}};

    constexpr FeePosting execution_fee{
            .amount = Money::from_scaled_units(usd, 80, 2).value(),
            .posting_time = execution_time,
            .attribution = order,
            .category_id = commission,
    };
    constexpr FeePosting minimum_adjustment{
            .amount = Money::from_scaled_units(usd, 20, 2).value(),
            .posting_time = completion_time,
            .attribution = order,
            .category_id = commission,
    };
    constexpr FeePosting rebate{
            .amount = Money::from_scaled_units(usd, -15, 3).value(),
            .posting_time = execution_time,
            .attribution = order,
            .category_id = liquidity_rebate,
    };

    static_assert(execution_fee.order_id() == order && minimum_adjustment.order_id() == order);
    static_assert(execution_fee.category_id == minimum_adjustment.category_id);
    static_assert(execution_fee.posting_time == execution_time);
    static_assert(minimum_adjustment.posting_time == completion_time);
    static_assert(execution_fee.amount.checked_add(minimum_adjustment.amount)->scaled_units() == 100);
    static_assert(rebate.order_id() == order && rebate.category_id == liquidity_rebate);
    static_assert(rebate.amount.currency_id() == usd && rebate.amount.decimal_places() == 3);
    static_assert(rebate.amount.scaled_units() == -15);

} // namespace

int main() {}
