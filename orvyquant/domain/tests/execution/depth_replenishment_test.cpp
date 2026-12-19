#include "orvyquant/domain/headers/execution/depth_level_liquidity.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr bool has_sizes(const DepthLevelLiquidity &level,
                             const std::uint64_t displayed,
                             const std::uint64_t consumed,
                             const std::uint64_t available) {
        return level.displayed().scaled_units() == displayed &&
               level.consumed().scaled_units() == consumed &&
               level.available().scaled_units() == available;
    }

    static_assert(DepthReplenishmentPolicy<ResetDepthReplenishment>);
    static_assert(DepthReplenishmentPolicy<CarryForwardDepthReplenishment>);
    static_assert(!DepthReplenishmentPolicy<
                  decltype([](const DepthReplenishmentInput &) { return 0; })>);

    bool preserves_consumption_through_size_changes() {
        constexpr DepthLevelLiquidity first{quantity(100)};
        constexpr DepthLevelLiquidity second{quantity(80)};
        // One sweep consumes 100 at the first level and 50 at the second.
        const auto first_fill = first.after_consumption(quantity(100));
        const auto second_fill = second.after_consumption(quantity(50));
        if (!first_fill || !second_fill || !has_sizes(first, 100, 0, 100) ||
            !has_sizes(*first_fill, 100, 100, 0) ||
            !has_sizes(*second_fill, 80, 50, 30) ||
            second_fill->after_consumption(quantity(31))) {
            return false;
        }

        const auto exhausted = second_fill->after_consumption(quantity(30));
        if (!exhausted || !has_sizes(*second_fill, 80, 50, 30)) {
            return false;
        }
        const auto reset =
                exhausted->after_update(quantity(60), ResetDepthReplenishment{});
        const auto carry =
                exhausted->after_update(quantity(60), CarryForwardDepthReplenishment{});
        if (!reset || !carry || !has_sizes(*reset, 60, 0, 60) ||
            !has_sizes(*carry, 60, 80, 0)) {
            return false;
        }
        const auto recovered =
                carry->after_update(quantity(100), CarryForwardDepthReplenishment{});
        const auto same_size =
                exhausted->after_update(quantity(80), ResetDepthReplenishment{});
        return recovered && has_sizes(*recovered, 100, 80, 20) && same_size &&
               has_sizes(*same_size, 80, 0, 80) &&
               has_sizes(*first_fill, 100, 100, 0);
    }

    bool supports_custom_policy_and_fresh_levels() {
        const auto level = test_support::must_have_value(
                DepthLevelLiquidity{quantity(80)}.after_consumption(quantity(50)));
        bool called = false;
        const auto custom = [&](const DepthReplenishmentInput &input) {
            called = input.previous_displayed.scaled_units() == 80 &&
                     input.updated_displayed.scaled_units() == 60;
            return quantity(input.consumed.scaled_units() / 2);
        };
        const auto partial_reset = level.after_update(quantity(60), custom);
        if (!called || !partial_reset || !has_sizes(*partial_reset, 60, 25, 35)) {
            return false;
        }
        const auto invalid =
                level.after_update(quantity(60), [](const DepthReplenishmentInput &) {
                    return quantity(51);
                });
        if (invalid || !has_sizes(level, 80, 50, 30)) {
            return false;
        }
        struct PolicyFailure {};
        const auto throwing_policy = [](const DepthReplenishmentInput &) -> Quantity {
            throw PolicyFailure{};
        };
        try {
            static_cast<void>(level.after_update(quantity(60), throwing_policy));
            return false;
        } catch (const PolicyFailure &) {
            if (!has_sizes(level, 80, 50, 30)) {
                return false;
            }
        }

        unsigned policy_calls = 0;
        const auto counted_policy = [&](const DepthReplenishmentInput &) noexcept {
            ++policy_calls;
            return Quantity{};
        };
        const auto removed = level.after_update(Quantity{}, counted_policy);
        if (policy_calls != 0 || !removed || !has_sizes(*removed, 0, 0, 0)) {
            return false;
        }
        const auto reinserted = removed->after_update(quantity(60), counted_policy);
        const DepthLevelLiquidity from_snapshot{quantity(60)};
        return policy_calls == 0 && reinserted && has_sizes(*reinserted, 60, 0, 60) &&
               has_sizes(from_snapshot, 60, 0, 60);
    }

    bool handles_unsigned_limits() {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        constexpr DepthLevelLiquidity level{quantity(maximum)};
        const auto used = level.after_consumption(quantity(maximum - 1));
        if (!used || !has_sizes(*used, maximum, maximum - 1, 1) ||
            used->after_consumption(quantity(2))) {
            return false;
        }
        const auto exhausted = used->after_consumption(quantity(1));
        if (!exhausted || exhausted->after_consumption(quantity(1))) {
            return false;
        }
        const auto carried =
                exhausted->after_update(quantity(1), CarryForwardDepthReplenishment{});
        if (!carried || carried->after_consumption(quantity(1))) {
            return false;
        }
        const auto zero_fill = carried->after_consumption(Quantity{});
        return zero_fill && has_sizes(*zero_fill, 1, maximum, 0);
    }

    bool only_replenishes_when_replay_delivers_the_frame() {
        constexpr DepthBookKey key{.instrument_id = InstrumentId{1},
                                   .book_id = BookId{1}};
        constexpr auto price =
                test_support::must_have_value(Price::from_scaled_units(10205));
        constexpr std::array asks{
                DepthLevel{.price = price, .displayed_size = quantity(80)}};
        constexpr std::array updates{DepthUpdate{BookSide::Ask, price, quantity(60)}};
        constexpr MarketTimestamp snapshot_time{10ms};
        constexpr MarketTimestamp update_time{15ms};
        const std::array feed{
                test_support::must_have_value(ReplayEvent::from_payload(
                        DepthFrame{.observation = DepthSnapshotView{.bids = {}, .asks = asks},
                                   .timestamp = snapshot_time,
                                   .book = key},
                        snapshot_time)),
                test_support::must_have_value(ReplayEvent::from_payload(
                        DepthFrame{.observation = std::span{updates},
                                   .timestamp = MarketTimestamp{11ms},
                                   .book = key},
                        update_time)),
        };
        const auto before_update = test_support::must_have_value(
                ReplayEvent::from_payload(MarketEvent{.timestamp = update_time,
                                                      .price = Price{},
                                                      .instrument_id = key.instrument_id},
                                          update_time));

        DepthLevelLiquidity reset{Quantity{}};
        DepthLevelLiquidity carry{Quantity{}};
        bool correct = true;
        unsigned delivered = 0;
        const auto replayed = replay_with_depth(
                feed, [&](const ReplayEvent &event, const ReplayContext &replay,
                          const DepthBooksView &books) {
                    const auto book = books.find(key);
                    if (!book || book->asks.size() != 1) {
                        correct = false;
                        return;
                    }
                    const auto displayed = book->asks.front().displayed_size;
                    switch (delivered++) {
                    case 0:
                        reset = test_support::must_have_value(
                                DepthLevelLiquidity{displayed}.after_consumption(quantity(80)));
                        carry = reset;
                        correct &= replay.schedule(before_update).has_value();
                        break;
                    case 1:
                        correct &= event.available_at() == update_time &&
                                   std::holds_alternative<MarketEvent>(event.payload()) &&
                                   displayed.scaled_units() == 80 &&
                                   has_sizes(reset, 80, 80, 0) && has_sizes(carry, 80, 80, 0);
                        break;
                    case 2:
                        reset = test_support::must_have_value(
                                reset.after_update(displayed, ResetDepthReplenishment{}));
                        carry = test_support::must_have_value(
                                carry.after_update(displayed, CarryForwardDepthReplenishment{}));
                        correct &= event.available_at() == update_time &&
                                   has_sizes(reset, 60, 0, 60) && has_sizes(carry, 60, 80, 0);
                        break;
                    default:
                        correct = false;
                    }
                });
        return replayed && correct && delivered == 3;
    }

} // namespace

int main() try {
    if (!preserves_consumption_through_size_changes() ||
        !supports_custom_policy_and_fresh_levels() ||
        !handles_unsigned_limits() ||
        !only_replenishes_when_replay_delivers_the_frame()) {
        std::fputs("Depth replenishment or replay visibility failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
