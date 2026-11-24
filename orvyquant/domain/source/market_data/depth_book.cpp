#include "orvyquant/domain/headers/market_data/depth_book.hpp"

#include <algorithm>
#include <functional>
#include <span>
#include <vector>

namespace orvyquant {
    namespace {

        constexpr auto level_price = [](const DepthLevel& level) {
            return level.price.scaled_units();
        };

        bool has_zero_size(const std::span<const DepthLevel> levels) {
            return std::ranges::any_of(levels, [](const DepthLevel& level) {
                return level.displayed_size.scaled_units() == 0;
            });
        }

        template <typename Order>
        bool is_strictly_ordered(const std::span<const DepthLevel> levels, Order order) {
            const auto out_of_order = std::ranges::adjacent_find(
                levels, [order](auto first, auto second) { return !order(first, second); }, level_price);
            return out_of_order == levels.end();
        }

        template <typename Order>
        void apply_update(std::vector<DepthLevel>& levels, const DepthUpdate update, Order order) {
            const auto units = update.price().scaled_units();
            const auto position = std::ranges::lower_bound(levels, units, order, level_price);
            const bool exists = position != levels.end() && level_price(*position) == units;

            if (update.removes_level()) {
                if (exists) {
                    levels.erase(position);
                }
            } else if (exists) {
                position->displayed_size = update.displayed_size();
            } else {
                levels.insert(position, DepthLevel{
                    .price = update.price(),
                    .displayed_size = update.displayed_size(),
                });
            }
        }

    }  // namespace

    Result<void, DepthSnapshotError> DepthBook::replace_snapshot(const DepthSnapshotView snapshot) {
        using Outcome = Result<void, DepthSnapshotError>;
        if (has_zero_size(snapshot.bids) || has_zero_size(snapshot.asks)) {
            return Outcome::failure(DepthSnapshotError::ZeroSize);
        }
        if (!is_strictly_ordered(snapshot.bids, std::ranges::greater{})) {
            return Outcome::failure(DepthSnapshotError::InvalidBidOrder);
        }
        if (!is_strictly_ordered(snapshot.asks, std::ranges::less{})) {
            return Outcome::failure(DepthSnapshotError::InvalidAskOrder);
        }

        // Copy both sides before changing either, including when the view aliases this book.
        std::vector<DepthLevel> bids(snapshot.bids.begin(), snapshot.bids.end());
        std::vector<DepthLevel> asks(snapshot.asks.begin(), snapshot.asks.end());
        bids_.swap(bids);
        asks_.swap(asks);
        return Outcome::success();
    }

    void DepthBook::apply(const DepthUpdate update) {
        switch (update.side()) {
        case BookSide::Bid:
            apply_update(bids_, update, std::ranges::greater{});
            break;
        case BookSide::Ask:
            apply_update(asks_, update, std::ranges::less{});
            break;
        }
    }

    DepthSnapshotView DepthBook::view() const & noexcept {
        return {.bids = bids_, .asks = asks_};
    }

    TopOfBook DepthBook::top_of_book() const noexcept {
        return view().top_of_book();
    }

}  // namespace orvyquant
