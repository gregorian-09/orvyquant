#include "orvyquant/domain/headers/market_data/depth_book.hpp"
#include "orvyquant/domain/tests/orders/order_submissions_test_allocator.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <new>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

    orvyquant::BookSide invalid_book_side() {
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): tests invalid-enum rejection.
        return static_cast<orvyquant::BookSide>(255);
    }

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
                .price = orvyquant::test_support::must_have_value(
                        Price::from_scaled_units(price)),
                .displayed_size = orvyquant::test_support::must_have_value(
                        Quantity::from_scaled_units(size)),
        };
    }

    constexpr DepthUpdate change(const BookSide side, const std::int64_t price,
                                 const std::uint64_t size) {
        const auto [level_price, displayed_size] = level(price, size);
        return {side, level_price, displayed_size};
    }

    void update(DepthBook &book, const BookSide side, const std::int64_t price,
                const std::uint64_t size) {
        book.apply(change(side, price, size));
    }

    bool levels_equal(const std::span<const DepthLevel> actual,
                      const std::span<const DepthLevel> expected) {
        return std::ranges::equal(
                actual, expected, [](const DepthLevel &left, const DepthLevel &right) {
                    return left.price.scaled_units() == right.price.scaled_units() &&
                           left.displayed_size.scaled_units() ==
                                   right.displayed_size.scaled_units();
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
        if (!levels_equal(book.view().bids, bids) ||
            !levels_equal(book.view().asks, asks)) {
            return false;
        }

        if (!book.replace_snapshot(book.view()) ||
            !levels_equal(book.view().bids, bids)) {
            return false;
        }
        if (!book.replace_snapshot({.bids = {}, .asks = asks})) {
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

        constexpr std::array expected_bids{level(10200, 60), level(10195, 120),
                                           level(10190, 10)};
        constexpr std::array expected_asks{
                level(10203, 50),
                level(10205, 100),
                level(10208, 75),
                level(10210, 200),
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
               quote.bid.has_value() && quote.ask.has_value() &&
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
        const auto zero = book.replace_snapshot({.bids = {}, .asks = zero_size});
        const auto bid_order =
                book.replace_snapshot({.bids = unordered_bids, .asks = {}});
        const auto ask_order =
                book.replace_snapshot({.bids = {}, .asks = duplicate_asks});
        return !zero && zero.error() == DepthSnapshotError::ZeroSize && !bid_order &&
               bid_order.error() == DepthSnapshotError::InvalidBidOrder &&
               !ask_order &&
               ask_order.error() == DepthSnapshotError::InvalidAskOrder &&
               levels_equal(book.view().bids, bids) &&
               levels_equal(book.view().asks, asks);
    }

    bool frame_failure_preserves_both_sides() {
        DepthBook book;
        if (!book.replace_snapshot({.bids = bids, .asks = asks})) {
            return false;
        }

        constexpr std::array changes{
                change(BookSide::Bid, 10201, 60),
                change(BookSide::Ask, 10215, 30),
                change(BookSide::Ask, 10215, 40),
        };
        const auto original = book.view();
        struct Reentry {
            DepthBook *book;
            bool rejected;
        };
        Reentry reentry{.book = &book, .rejected = false};
        const auto try_mutating = [](void *context) {
            auto &[target, rejected] = *static_cast<Reentry *>(context);
            constexpr std::array nested{change(BookSide::Bid, 10200, 77)};
            const auto frame = target->apply_frame(nested);
            const auto snapshot = target->replace_snapshot({});
            try {
                target->apply(nested.front());
            } catch (const std::logic_error &) {
                rejected =
                        !frame &&
                        frame.error() == orvyquant::DepthUpdateError::MutationInProgress &&
                        !snapshot &&
                        snapshot.error() == DepthSnapshotError::MutationInProgress;
            }
        };
        for (const std::size_t successful_allocations : {0U, 1U, 2U, 3U}) {
            reentry.rejected = false;
            orvyquant::test::hook_allocation_after(successful_allocations, try_mutating,
                                                   &reentry, true);
            try {
                static_cast<void>(book.apply_frame(changes));
                orvyquant::test::clear_allocation_fault();
                return false;
            } catch (const std::bad_alloc &) {
                if (!reentry.rejected ||
                    book.view().bids.data() != original.bids.data() ||
                    book.view().asks.data() != original.asks.data() ||
                    !levels_equal(book.view().bids, bids) ||
                    !levels_equal(book.view().asks, asks)) {
                    return false;
                }
            }
        }

        // The invalid underlying value exercises the public enum validation boundary.
        const std::array invalid{changes.front(),
                                 DepthUpdate{invalid_book_side(), {}, {}}};
        const auto rejected = book.apply_frame(invalid);
        if (rejected ||
            rejected.error() != orvyquant::DepthUpdateError::InvalidSide ||
            !levels_equal(book.view().bids, bids) ||
            !levels_equal(book.view().asks, asks)) {
            return false;
        }

        reentry.rejected = false;
        orvyquant::test::hook_allocation_after(2, try_mutating, &reentry, false);
        if (!book.apply_frame(changes) || !reentry.rejected ||
            book.view().bids.size() != 3 ||
            !levels_equal(book.view().bids.last(2), bids) ||
            book.view().bids.front().displayed_size.scaled_units() != 60 ||
            book.view().asks.size() != 3 ||
            book.view().asks.back().displayed_size.scaled_units() != 40) {
            return false;
        }

        const std::vector updates(512, change(BookSide::Ask, 10210, 250));
        const auto *const storage = book.view().asks.data();
        orvyquant::test::fail_next_allocation();
        const auto replaced = book.apply_frame(updates);
        return orvyquant::test::clear_allocation_fault() && replaced &&
               book.view().asks.data() == storage && book.view().asks.size() == 3 &&
               book.view().asks[1].displayed_size.scaled_units() == 250;
    }

} // namespace

int main() noexcept try {
    if (!owns_and_replaces_both_sides()) {
        std::fputs("DepthBook failed to own and replace snapshot levels\n", stderr);
        return 1;
    }
    if (!applies_absolute_updates_in_side_order()) {
        std::fputs("DepthBook failed to apply an absolute update\n", stderr);
        return 1;
    }
    if (!rejects_invalid_snapshots_without_mutation()) {
        std::fputs("DepthBook changed while rejecting a malformed snapshot\n",
                   stderr);
        return 1;
    }
    if (!frame_failure_preserves_both_sides()) {
        std::fputs(
                "DepthBook frame rollback, reentry guard, or storage reuse failed\n",
                stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
