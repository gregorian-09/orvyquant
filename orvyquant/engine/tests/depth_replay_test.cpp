#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr DepthBookKey primary{InstrumentId{1}, BookId{1}};
    constexpr DepthBookKey other_venue{InstrumentId{1}, BookId{2}};
    constexpr DepthBookKey other_instrument{InstrumentId{2}, BookId{1}};

    constexpr DepthLevel level(const std::int64_t price, const std::uint64_t size) {
        return {Price::from_scaled_units(price).value(), Quantity::from_scaled_units(size).value()};
    }

    constexpr DepthUpdate update(const BookSide side, const std::int64_t price, const std::uint64_t size) {
        const auto [level_price, displayed_size] = level(price, size);
        return {side, level_price, displayed_size};
    }

    constexpr DepthFrame snapshot(const DepthBookKey key, const MarketTimestamp source,
                                  const std::span<const DepthLevel> asks) {
        return {DepthSnapshotView{.asks = asks}, source, key};
    }

    constexpr ReplayEvent at(const ReplayPayload& payload, const MarketTimestamp available) {
        return ReplayEvent::from_payload(payload, available).value();
    }

    constexpr ReplayEvent probe(const MarketTimestamp available) {
        return at(MarketEvent{.timestamp = available, .instrument_id = primary.instrument_id}, available);
    }

    std::optional<std::uint64_t> best_ask_size(const DepthBooksView& books, const DepthBookKey key) {
        const auto book = books.find(key);
        if (!book || book->asks.empty()) {
            return std::nullopt;
        }
        return book->asks.front().displayed_size.scaled_units();
    }

    bool respects_delivery_and_book_identity() {
        constexpr std::array initial{level(7'854'180, 11'837), level(7'854'190, 1)};
        constexpr std::array second{level(7'854'180, 22'000)};
        constexpr std::array third{level(7'854'180, 33'000)};
        constexpr std::array changes{update(BookSide::Bid, 7'854'170, 200),
                                     update(BookSide::Ask, 7'854'180, 11'790),
                                     update(BookSide::Ask, 7'854'190, 0)};
        const std::array feed{
            probe(MarketTimestamp{130ms}),
            at(snapshot(primary, MarketTimestamp{129ms}, initial), MarketTimestamp{134ms}),
            at(snapshot(other_venue, MarketTimestamp{129ms}, second), MarketTimestamp{135ms}),
            at(snapshot(other_instrument, MarketTimestamp{129ms}, third), MarketTimestamp{135ms}),
            probe(MarketTimestamp{232ms}),
            at(DepthFrame{std::span{changes}, MarketTimestamp{229ms}, primary}, MarketTimestamp{234ms}),
            probe(MarketTimestamp{234ms}),
            at(snapshot(primary, MarketTimestamp{235ms}, {}), MarketTimestamp{235ms}),
        };
        if (ReplayEvent::from_payload(feed[5].payload(), MarketTimestamp{228ms})) {
            return false;
        }

        using Size = std::optional<std::uint64_t>;
        constexpr std::array expected_times{130ms, 134ms, 135ms, 135ms, 232ms, 234ms, 234ms, 234ms, 235ms};
        constexpr std::array<Size, expected_times.size()> primary_sizes{
            std::nullopt, 11'837, 11'837, 11'837, 11'837, 11'837, 11'790, 11'790, std::nullopt,
        };
        bool correct = true;
        std::size_t count = 0;
        const auto result = replay_with_depth(feed, [&](const ReplayEvent& event, const ReplayContext& replay,
                                                       const DepthBooksView& books) {
            const auto index = count++;
            if (index >= expected_times.size()) {
                correct = false;
                return;
            }
            correct &= event.available_at() == MarketTimestamp{expected_times[index]};
            correct &= best_ask_size(books, primary) == primary_sizes[index];
            correct &= best_ask_size(books, other_venue) == (index >= 2 ? Size{22'000} : Size{});
            correct &= best_ask_size(books, other_instrument) == (index >= 3 ? Size{33'000} : Size{});
            const auto book = books.find(primary);
            correct &= book.has_value() == (index != 0);
            if (index == 4) {
                correct &= replay.schedule(probe(MarketTimestamp{234ms})).has_value();
            }
            if (index == 6) {
                correct &= std::holds_alternative<DepthFrame>(event.payload()) && book &&
                           book->asks.size() == 1 && book->bids.size() == 1 &&
                           book->bids.front().displayed_size.scaled_units() == 200;
            }
            if (index == 8) {
                correct &= book && book->bids.empty() && book->asks.empty();
            }
        });
        return result && correct && count == expected_times.size();
    }

    bool rejects_missing_or_malformed_frames() {
        constexpr std::array asks{level(100, 10), level(100, 20)};
        constexpr std::array malformed_updates{update(static_cast<BookSide>(255), 100, 20)};
        const auto initial = at(snapshot(primary, MarketTimestamp{1ms}, std::span{asks}.first(1)),
                                MarketTimestamp{1ms});
        const std::array bad_events{
            at(DepthFrame{std::span<const DepthUpdate>{}, MarketTimestamp{2ms}, other_venue}, MarketTimestamp{3ms}),
            at(snapshot(primary, MarketTimestamp{2ms}, asks), MarketTimestamp{3ms}),
            at(DepthFrame{std::span{malformed_updates}, MarketTimestamp{2ms}, primary}, MarketTimestamp{3ms}),
        };
        using Issue = decltype(DepthReplayDiagnostic::issue);
        constexpr std::array<Issue, 3> expected{DepthReplayFailure::MissingSnapshot,
            DepthSnapshotError::InvalidAskOrder, DepthUpdateError::InvalidSide};
        for (std::size_t index = 0; index < bad_events.size(); ++index) {
            const std::array feed{initial, bad_events[index], probe(MarketTimestamp{4ms})};
            std::size_t count = 0;
            const auto result = replay_with_depth(feed, [&](const ReplayEvent&, const ReplayContext&,
                                                           const DepthBooksView&) { ++count; });
            const auto* diagnostic = result ? nullptr : std::get_if<DepthReplayDiagnostic>(&result.error());
            if (!diagnostic || count != 1 || diagnostic->available_at != MarketTimestamp{3ms} ||
                diagnostic->book != std::get<DepthFrame>(bad_events[index].payload()).book ||
                diagnostic->issue != expected[index]) {
                return false;
            }
        }
        return true;
    }

    struct SnapshotEntry {
        std::array<DepthLevel, 1> asks;

        operator ReplayEvent() const {
            return at(snapshot(primary, MarketTimestamp{1ms}, asks), MarketTimestamp{2ms});
        }
    };

    struct SnapshotIterator {
        using iterator_concept = std::input_iterator_tag;
        using value_type = ReplayEvent;
        using difference_type = std::ptrdiff_t;

        const std::uint64_t* current{};

        SnapshotEntry operator*() const { return {{level(100, *current)}}; }
        SnapshotIterator& operator++() { ++current; return *this; }
        void operator++(int) { ++current; }
        bool operator==(const SnapshotIterator&) const = default;
    };

    bool consumes_storage_owned_by_a_temporary_feed_entry() {
        constexpr std::array sizes{std::uint64_t{12}};
        const std::ranges::subrange feed{SnapshotIterator{sizes.data()}, SnapshotIterator{sizes.data() + sizes.size()}};
        bool correct = false;
        const auto result = replay_with_depth(feed, [&](const ReplayEvent&, const ReplayContext&,
                                                       const DepthBooksView& books) {
            correct = best_ask_size(books, primary) == 12;
        });
        return result && correct;
    }

}  // namespace

int main() {
    if (!respects_delivery_and_book_identity() || !rejects_missing_or_malformed_frames() ||
        !consumes_storage_owned_by_a_temporary_feed_entry()) {
        std::fputs("Depth replay timing, routing, validation, or feed lifetime failed\n", stderr);
        return 1;
    }
}
