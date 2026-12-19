#include "orvyquant/domain/headers/execution/depth_sweep.hpp"
#include "orvyquant/domain/headers/market_data/depth_book.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>

namespace {

    using namespace orvyquant;

    constexpr DepthBookKey key{.instrument_id = InstrumentId{1},
                               .book_id = BookId{1}};

    constexpr Price price(const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    }

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    OrderSide invalid_order_side() {
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): tests invalid-enum rejection.
        return static_cast<OrderSide>(255);
    }

    constexpr DepthLevel level(const std::int64_t price_units,
                               const std::uint64_t size) {
        return {.price = price(price_units), .displayed_size = quantity(size)};
    }

    constexpr WorkingOrder
    working(const OrderId id, const OrderSide side, const std::uint64_t size,
            const std::optional<Price> limit = std::nullopt) {
        const auto request =
                limit
                        ? OrderRequest::limit(key.instrument_id, side, quantity(size), *limit)
                        : OrderRequest::market(key.instrument_id, side, quantity(size));
        return WorkingOrder::from_accepted(id,
                                           test_support::must_have_value(request));
    }

    constexpr auto displayed_liquidity = [](const DepthBookKey &, BookSide,
                                            const DepthLevel &observed) {
        return DepthLevelLiquidity{observed.displayed_size};
    };

    constexpr bool is_fill(const DepthFillProposal &proposal,
                           const std::int64_t price_units,
                           const std::uint64_t size) {
        return proposal.price.scaled_units() == price_units &&
               proposal.quantity.scaled_units() == size;
    }

    static_assert(DepthSweepLiquidityLookup<decltype(displayed_liquidity)>);
    static_assert(!DepthSweepLiquidityLookup<decltype([](DepthBookKey, BookSide,
                                                         const DepthLevel &) {
        return Quantity{};
    })>);

    bool shares_consumption_after_each_fill_commits() {
        constexpr std::array asks{level(10'200, 100), level(10'205, 80),
                                  level(10'210, 200)};
        DepthBook observed;
        if (!observed.replace_snapshot({.bids = {}, .asks = asks})) {
            return false;
        }
        const DepthSweepBookView book{.depth = observed.view(), .key = key};
        const DepthSweepBookView other_venue{
                .depth = observed.view(),
                .key = DepthBookKey{.instrument_id = key.instrument_id,
                                    .book_id = BookId{2}}};
        DepthLevelLiquidity best{asks[0].displayed_size};
        DepthLevelLiquidity next{asks[1].displayed_size};
        bool correct_route = true;
        unsigned queried = 0;
        auto lookup = [&](const DepthBookKey actual, const BookSide side,
                          const DepthLevel &level) {
            correct_route &=
                    (actual == key || actual == other_venue.key) && side == BookSide::Ask;
            ++queried;
            if (actual == key) {
                return level.price.scaled_units() == 10'200 ? best : next;
            }
            return displayed_liquidity(actual, side, level);
        };

        std::array<DepthFillProposal, 2> buffer{};
        auto order = working(OrderId{1}, OrderSide::Buy, 150, price(10'205));
        const auto first = plan_depth_sweep(order, book, lookup, buffer);
        if (!first || first.value().fills.size() != 2 ||
            first.value().fills.data() != buffer.data() ||
            !is_fill(first.value().fills[0], 10'200, 100) ||
            !is_fill(first.value().fills[1], 10'205, 50) ||
            first.value().unfilled.scaled_units() != 0 || queried != 2 ||
            order.open_quantity().scaled_units() != 150 ||
            best.consumed().scaled_units() != 0 ||
            next.consumed().scaled_units() != 0) {
            return false;
        }

        std::uint64_t execution = 0;
        for (const auto &[fill_price, size] : first.value().fills) {
            auto &liquidity = fill_price.scaled_units() == 10'200 ? best : next;
            const auto proposed = liquidity.after_consumption(size);
            const auto fill = Fill::from_execution(ExecutionId{++execution}, order.id(),
                                                   key.instrument_id, OrderSide::Buy,
                                                   fill_price, size, MarketTimestamp{});
            if (!proposed || !fill || !order.apply_fill(*fill)) {
                return false;
            }
            liquidity = *proposed;
        }

        const auto second = working(OrderId{2}, OrderSide::Buy, 50, price(10'205));
        const auto partial = plan_depth_sweep(second, book, lookup, buffer);
        if (queried != 4 || order.status() != OrderStatus::Filled || !partial ||
            partial.value().fills.size() != 1 ||
            !is_fill(partial.value().fills.front(), 10'205, 30) ||
            partial.value().unfilled.scaled_units() != 20 ||
            next.available().scaled_units() != 30) {
            return false;
        }
        const auto separate = plan_depth_sweep(second, other_venue, lookup, buffer);
        return correct_route && queried == 5 && separate &&
               separate.value().fills.size() == 1 &&
               is_fill(separate.value().fills.front(), 10'200, 50) &&
               separate.value().unfilled.scaled_units() == 0 &&
               observed.view().asks[1].displayed_size.scaled_units() == 80;
    }

    bool sweeps_sells_with_limit_and_open_quantity() {
        constexpr auto high = std::numeric_limits<std::int64_t>::max();
        constexpr auto low = std::numeric_limits<std::int64_t>::min();
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        constexpr std::array bids{level(high, 20), level(0, 25), level(low, maximum)};
        const DepthSweepBookView book{
                .depth = DepthSnapshotView{.bids = bids, .asks = {}}, .key = key};
        auto order = working(OrderId{1}, OrderSide::Sell, 50, price(0));
        const auto earlier = Fill::from_execution(
                ExecutionId{1}, order.id(), key.instrument_id, OrderSide::Sell,
                price(high), quantity(10), MarketTimestamp{});
        if (!earlier || !order.apply_fill(*earlier)) {
            return false;
        }

        std::array<DepthFillProposal, 3> buffer{};
        bool correct_side = true;
        unsigned queried = 0;
        const auto lookup = [&](const DepthBookKey &book_id, const BookSide side,
                                const DepthLevel &observed) {
            correct_side &= book_id == key && side == BookSide::Bid;
            ++queried;
            return displayed_liquidity(book_id, side, observed);
        };
        const auto limited = plan_depth_sweep(order, book, lookup, buffer);
        if (!limited || queried != 2 || limited.value().fills.size() != 2 ||
            !is_fill(limited.value().fills[0], high, 20) ||
            !is_fill(limited.value().fills[1], 0, 20) ||
            limited.value().unfilled.scaled_units() != 0 || !order.cancel()) {
            return false;
        }
        const auto closed = plan_depth_sweep(order, book, lookup, {});
        if (!closed || !closed.value().fills.empty() ||
            closed.value().unfilled.scaled_units() != 0 || queried != 2) {
            return false;
        }

        const auto market = working(OrderId{2}, OrderSide::Sell, maximum);
        const auto swept = plan_depth_sweep(market, book, lookup, buffer);
        return correct_side && queried == 5 && swept &&
               swept.value().fills.size() == 3 &&
               is_fill(swept.value().fills[0], high, 20) &&
               is_fill(swept.value().fills[1], 0, 25) &&
               is_fill(swept.value().fills[2], low, maximum - 45) &&
               swept.value().unfilled.scaled_units() == 0;
    }

    bool rejects_unusable_inputs_and_allows_retry() {
        constexpr std::array asks{level(100, 10), level(101, 10)};
        const DepthSweepBookView book{
                .depth = DepthSnapshotView{.bids = {}, .asks = asks}, .key = key};
        const auto order = working(OrderId{1}, OrderSide::Buy, 25);
        std::array<DepthFillProposal, 2> buffer{};
        const auto small = plan_depth_sweep(order, book, displayed_liquidity,
                                            std::span{buffer}.first(1));
        if (small || small.error() != DepthSweepError::OutputTooSmall ||
            order.open_quantity().scaled_units() != 25) {
            return false;
        }

        const auto retried =
                plan_depth_sweep(order, book, displayed_liquidity, buffer);
        if (!retried || retried.value().fills.size() != 2 ||
            !is_fill(retried.value().fills[0], 100, 10) ||
            !is_fill(retried.value().fills[1], 101, 10) ||
            retried.value().unfilled.scaled_units() != 5) {
            return false;
        }

        unsigned queried = 0;
        const auto stale_lookup = [&](DepthBookKey, BookSide, const DepthLevel &) {
            ++queried;
            return DepthLevelLiquidity{quantity(11)};
        };
        const DepthSweepBookView wrong_instrument{
                .depth = book.depth,
                .key = DepthBookKey{.instrument_id = InstrumentId{2},
                                    .book_id = key.book_id}};
        const auto mismatch =
                plan_depth_sweep(order, wrong_instrument, stale_lookup, buffer);
        const auto invalid_side = OrderRequest::market(
                key.instrument_id, invalid_order_side(), quantity(25));
        const auto passive = working(OrderId{3}, OrderSide::Buy, 25, price(99));
        const auto no_match = plan_depth_sweep(passive, book, stale_lookup, {});
        if (queried != 0 || mismatch ||
            mismatch.error() != DepthSweepError::InstrumentMismatch || invalid_side ||
            !no_match || !no_match.value().fills.empty() ||
            no_match.value().unfilled.scaled_units() != 25) {
            return false;
        }

        const auto stale = plan_depth_sweep(order, book, stale_lookup, buffer);
        return queried == 1 && !stale &&
               stale.error() == DepthSweepError::LiquidityMismatch;
    }

} // namespace

int main() noexcept try {
    if (!shares_consumption_after_each_fill_commits() ||
        !sweeps_sells_with_limit_and_open_quantity() ||
        !rejects_unusable_inputs_and_allows_retry()) {
        std::fputs("Depth sweep planning failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
