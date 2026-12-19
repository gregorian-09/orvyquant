#include "orvyquant/domain/headers/market_data/depth_snapshot.hpp"

#include <array>
#include <span>
#include <type_traits>

namespace {

    using orvyquant::DepthLevel;
    using orvyquant::DepthSnapshotView;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::SpreadState;

    constexpr std::array bids{
            DepthLevel{
                    .price = Price::from_scaled_units(10200).value(),
                    .displayed_size = Quantity::from_scaled_units(80).value(),
            },
            DepthLevel{
                    .price = Price::from_scaled_units(10195).value(),
                    .displayed_size = Quantity::from_scaled_units(120).value(),
            },
    };
    constexpr std::array asks{
            DepthLevel{
                    .price = Price::from_scaled_units(10205).value(),
                    .displayed_size = Quantity::from_scaled_units(100).value(),
            },
            DepthLevel{
                    .price = Price::from_scaled_units(10210).value(),
                    .displayed_size = Quantity::from_scaled_units(200).value(),
            },
    };

    constexpr DepthSnapshotView snapshot{.bids = bids, .asks = asks};
    constexpr auto quote = snapshot.top_of_book();
    static_assert(snapshot.bids.data() == bids.data() && snapshot.asks.data() == asks.data());
    static_assert(quote.spread_state() == SpreadState::Positive);
    static_assert(quote.bid->price.scaled_units() == 10200);
    static_assert(quote.bid->displayed_size->scaled_units() == 80);
    static_assert(quote.ask->price.scaled_units() == 10205);
    static_assert(quote.ask->displayed_size->scaled_units() == 100);
    static_assert(noexcept(snapshot.top_of_book()));
    static_assert(std::is_aggregate_v<DepthSnapshotView>);

    constexpr auto bid_only = DepthSnapshotView{.bids = bids, .asks = {}}.top_of_book();
    constexpr auto ask_only = DepthSnapshotView{.bids = {}, .asks = asks}.top_of_book();
    constexpr auto no_levels = DepthSnapshotView{}.top_of_book();
    static_assert(bid_only.bid && !bid_only.ask);
    static_assert(!ask_only.bid && ask_only.ask);
    static_assert(!no_levels.bid && !no_levels.ask);

    constexpr DepthSnapshotView crossed{.bids = std::span{asks}.first(1),
                                        .asks = std::span{bids}.first(1)};
    static_assert(crossed.top_of_book().spread_state() == SpreadState::Crossed);

} // namespace

int main() {}
