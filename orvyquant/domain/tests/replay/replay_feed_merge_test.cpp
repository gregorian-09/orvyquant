#include "orvyquant/domain/headers/replay/replay_feed_merge.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <span>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    constexpr InstrumentId instrument{1};

    constexpr ReplayEvent observation(const MarketTimestamp at, const std::int64_t price_units) {
        const auto price = Price::from_scaled_units(price_units).value();
        return ReplayEvent::from_payload(ReplayPayload{MarketEvent{
            .timestamp = at, .price = price, .instrument_id = instrument}}, at).value();
    }

    /**
     * @brief Merges by availability while preserving source rows and applying tie policies.
     *
     * Default ties follow the declared feed order, a custom policy can choose
     * a different tied feed, and a strict policy reports unresolved ties.
     */
    bool merges_and_reports_feed_order() {
        const auto opened = MarketTimestamp{};
        const auto next_time = opened + 1ms;
        const std::array first{observation(opened, 100), observation(next_time, 101)};
        const std::array second{observation(opened, 200), observation(next_time, 201)};
        constexpr std::array expected_prices{100, 200, 101, 201};
        constexpr std::array expected_sources{
            ReplayFeedPosition{ReplayFeedId{0}, 0}, ReplayFeedPosition{ReplayFeedId{1}, 0},
            ReplayFeedPosition{ReplayFeedId{0}, 1}, ReplayFeedPosition{ReplayFeedId{1}, 1}};

        auto merged = merge_replay_feeds(first, second);
        std::size_t index = 0;
        for (const auto entry : merged) {
            const ReplayEvent& event = entry;
            const auto price = std::get<MarketEvent>(event.payload()).price.scaled_units();
            if (index >= expected_prices.size() || price != expected_prices[index] ||
                entry.source_position() != expected_sources[index]) {
                std::fputs("default feed priority or source row mismatch\n", stderr);
                return false;
            }
            ++index;
        }
        if (index != expected_prices.size() || merged.merge_error()) {
            std::fputs("default feed merge ended unexpectedly\n", stderr);
            return false;
        }

        const auto prefer_last = [](const std::span<const ReplayFeedHead> heads) noexcept
            -> std::optional<ReplayFeedId> {
            return heads.empty() ? std::nullopt : std::optional{heads.back().position.feed};
        };
        auto custom = merge_replay_feeds(prefer_last, first, second);
        constexpr std::array expected_custom_prices{200, 100, 201, 101};
        std::size_t custom_index = 0;
        for (const auto entry : custom) {
            const ReplayEvent& event = entry;
            if (custom_index >= expected_custom_prices.size() ||
                std::get<MarketEvent>(event.payload()).price.scaled_units() !=
                    expected_custom_prices[custom_index]) {
                std::fputs("custom feed policy violated tie or source row order\n", stderr);
                return false;
            }
            ++custom_index;
        }
        if (custom_index != expected_custom_prices.size() || custom.merge_error()) {
            std::fputs("custom feed merge ended unexpectedly\n", stderr);
            return false;
        }

        auto strict = merge_replay_feeds(RejectAmbiguousReplayFeedOrder{}, first, second);
        std::size_t strict_rows = 0;
        for ([[maybe_unused]] const auto entry : strict) {
            ++strict_rows;
        }
        if (strict_rows != 0 || !strict.merge_error() ||
            strict.merge_error()->issue != ReplayFeedMergeIssue::AmbiguousTie) {
            std::fputs("strict feed policy did not reject the tie\n", stderr);
            return false;
        }

        const std::array regressing{observation(next_time, 300), observation(opened, 301)};
        auto invalid = merge_replay_feeds(regressing);
        std::size_t delivered = 0;
        for ([[maybe_unused]] const auto entry : invalid) {
            ++delivered;
        }
        const bool regression_reported = delivered == 1 && invalid.merge_error() &&
            invalid.merge_error()->issue == ReplayFeedMergeIssue::AvailabilityRegression;
        if (!regression_reported) {
            std::fputs("feed regression was not diagnosed\n", stderr);
        }
        return regression_reported;
    }

}  // namespace

int main() {
    if (!merges_and_reports_feed_order()) {
        std::fputs("Replay feed merge violated ordering or tie policy\n", stderr);
        return 1;
    }
}
