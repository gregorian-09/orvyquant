#include "orvyquant/domain/headers/market_data/depth_book.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <span>

namespace {

    using orvyquant::BookSide;
    using orvyquant::DepthBook;
    using orvyquant::DepthLevel;
    using orvyquant::DepthSnapshotError;
    using orvyquant::DepthSnapshotView;
    using orvyquant::DepthUpdate;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::SpreadState;

    constexpr DepthLevel level(const std::int64_t price, const std::uint64_t size) {
        return {
            .price = Price::from_scaled_units(price).value(),
            .displayed_size = Quantity::from_scaled_units(size).value(),
        };
    }

    void update(DepthBook& book, const BookSide side, const std::int64_t price,
                const std::uint64_t size) {
        const auto replacement = level(price, size);
        book.apply({side, replacement.price, replacement.displayed_size});
    }

    bool levels_equal(const std::span<const DepthLevel> actual,
                      const std::span<const DepthLevel> expected) {
        return std::ranges::equal(actual, expected, [](const DepthLevel& left, const DepthLevel& right) {
            return left.price.scaled_units() == right.price.scaled_units() &&
                   left.displayed_size.scaled_units() == right.displayed_size.scaled_units();
        });
    }

    constexpr std::array bids{level(10200, 80), level(10195, 120)};
    constexpr std::array asks{level(10205, 100), level(10210, 200)};

    bool owns_and_replaces_both_sides() {
        auto source_bids = bids;
        DepthBook book;
        if (!book.replace_snapshot({.bids = source_bids, .asks = asks})) {
            return false;
        }

        source_bids.front() = level(10199, 5);
        if (!levels_equal(book.view().bids, bids) || !levels_equal(book.view().asks, asks)) {
            return false;
        }

        if (!book.replace_snapshot(book.view()) || !levels_equal(book.view().bids, bids)) {
            return false;
        }
        if (!book.replace_snapshot({.asks = asks})) {
            return false;
        }
        return book.view().bids.empty() && levels_equal(book.view().asks, asks) &&
               book.top_of_book().spread_state() == SpreadState::Incomplete;
    }

    bool applies_absolute_updates_in_side_order() {
        DepthBook book;
        if (!book.replace_snapshot({.bids = bids, .asks = asks})) {
            return false;
        }

        update(book, BookSide::Bid, 10200, 60);
        update(book, BookSide::Bid, 10200, 60);
        update(book, BookSide::Ask, 10203, 50);
        update(book, BookSide::Ask, 10208, 75);
        update(book, BookSide::Bid, 10190, 10);
        update(book, BookSide::Ask, 10300, 0);

        constexpr std::array expected_bids{level(10200, 60), level(10195, 120), level(10190, 10)};
        constexpr std::array expected_asks{
            level(10203, 50), level(10205, 100), level(10208, 75), level(10210, 200),
        };
        if (!levels_equal(book.view().bids, expected_bids) ||
            !levels_equal(book.view().asks, expected_asks)) {
            return false;
        }

        update(book, BookSide::Ask, 10200, 25);
        if (book.top_of_book().spread_state() != SpreadState::Locked) {
            return false;
        }
        update(book, BookSide::Bid, 10205, 10);
        if (book.top_of_book().spread_state() != SpreadState::Crossed) {
            return false;
        }
        update(book, BookSide::Bid, 10205, 0);
        update(book, BookSide::Bid, 10200, 0);
        const auto quote = book.top_of_book();
        return quote.spread_state() == SpreadState::Positive &&
               quote.bid->price.scaled_units() == 10195 &&
               quote.ask->price.scaled_units() == 10200;
    }

    bool rejects_invalid_snapshots_without_mutation() {
        DepthBook book;
        if (!book.replace_snapshot({.bids = bids, .asks = asks})) {
            return false;
        }

        constexpr std::array zero_size{level(10205, 0)};
        constexpr std::array unordered_bids{level(10195, 10), level(10200, 20)};
        constexpr std::array duplicate_asks{level(10205, 10), level(10205, 20)};
        const auto zero = book.replace_snapshot({.asks = zero_size});
        const auto bid_order = book.replace_snapshot({.bids = unordered_bids});
        const auto ask_order = book.replace_snapshot({.asks = duplicate_asks});
        return !zero && zero.error() == DepthSnapshotError::ZeroSize &&
               !bid_order && bid_order.error() == DepthSnapshotError::InvalidBidOrder &&
               !ask_order && ask_order.error() == DepthSnapshotError::InvalidAskOrder &&
               levels_equal(book.view().bids, bids) && levels_equal(book.view().asks, asks);
    }

}  // namespace

int main() {
    if (!owns_and_replaces_both_sides()) {
        std::fputs("DepthBook failed to own and replace snapshot levels\n", stderr);
        return 1;
    }
    if (!applies_absolute_updates_in_side_order()) {
        std::fputs("DepthBook failed to apply an absolute update\n", stderr);
        return 1;
    }
    if (!rejects_invalid_snapshots_without_mutation()) {
        std::fputs("DepthBook changed while rejecting a malformed snapshot\n", stderr);
        return 1;
    }
    return 0;
}
