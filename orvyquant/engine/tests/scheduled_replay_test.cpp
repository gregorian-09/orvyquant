#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <ranges>
#include <sstream>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr MarketTimestamp opened{9h + 30min};
    constexpr InstrumentId instrument{42};

    constexpr ReplayEvent observation(MarketTimestamp time, int price) {
        return ReplayEvent::from_payload(MarketEvent{
            .timestamp = time,
            .price = Price::from_scaled_units(price).value(),
            .instrument_id = instrument,
        }, time).value();
    }

    constexpr ReplayEvent acknowledgment() {
        constexpr auto qty = Quantity::from_scaled_units(1).value();
        constexpr auto order = WorkingOrder::from_accepted(
            OrderId{1}, OrderRequest::market(instrument, OrderSide::Buy, qty).value());
        constexpr OrderSubmissionId key{.sequence = 1, .submitter = OrderSubmitterId{1}};
        return ReplayEvent::from_payload(OrderUpdate::from_order(key, order, opened + 1ms),
                                         opened + 2ms).value();
    }

    bool interleaves_followups_and_preserves_ties() {
        constexpr std::array feed{
            observation(opened, 100),
            observation(opened + 2ms, 102),
            observation(opened + 2ms, 103),
        };
        std::vector<int> trace;
        bool valid = true;

        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event,
                                                      const ReplayContext& context) {
            if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                trace.push_back(201);
                valid = valid && update->effective_at() == opened + 1ms &&
                        event.available_at() == opened + 2ms &&
                        context.schedule(observation(opened + 2ms, 203)).has_value();
                return;
            }

            const auto price = static_cast<int>(std::get<MarketEvent>(event.payload()).price.scaled_units());
            trace.push_back(price);
            if (price == 100) {
                valid = valid && context.schedule(acknowledgment()).has_value() &&
                        context.schedule(observation(opened + 2ms, 202)).has_value() &&
                        context.schedule(observation(opened + 1ms, 101)).has_value();
            }
            if (price == 103) {
                const auto past = context.schedule(observation(opened, 99));
                valid = valid && !past && past.error() == ReplayScheduleError::BeforeCurrentTime &&
                        context.schedule(observation(opened + 3ms, 104)).has_value();
            }
        }, 3);
        return valid && result && trace == std::vector{100, 101, 201, 202, 203, 102, 103, 104};
    }

    bool delivers_same_time_followup_before_reading_the_next_row() {
        constexpr std::array events{observation(opened, 100), observation(opened, 102)};
        std::istringstream rows{"0 1"};
        auto feed = std::views::istream<std::size_t>(rows) | std::views::transform([&](std::size_t index) {
            return events.at(index);
        });
        static_assert(std::ranges::input_range<decltype(feed)>);
        static_assert(!std::ranges::forward_range<decltype(feed)>);

        std::vector<int> trace;
        bool valid = true;
        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event,
                                                      const ReplayContext& context) {
            const auto price = static_cast<int>(std::get<MarketEvent>(event.payload()).price.scaled_units());
            trace.push_back(price);
            if (price == 100) {
                valid = context.schedule(observation(opened, 101)).has_value();
            }
            if (price == 101) {
                valid = valid && rows.peek() == ' ';
            }
        });
        return valid && result && trace == std::vector{100, 101, 102};
    }

    bool stops_at_the_first_regression() {
        constexpr std::array feed{
            observation(opened + 1ms, 100),
            observation(opened, 99),
            observation(opened + 3ms, 103),
        };
        std::vector<int> trace;
        bool queued = false;
        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event,
                                                      const ReplayContext& context) {
            const auto price = static_cast<int>(std::get<MarketEvent>(event.payload()).price.scaled_units());
            trace.push_back(price);
            if (price == 100) {
                queued = context.schedule(observation(opened + 2ms, 102)).has_value();
            }
        });
        return queued && !result && result.error() == ReplayScheduleError::BeforeCurrentTime &&
               trace == std::vector{100};
    }

    bool empty_feed_is_a_noop() {
        const std::array<ReplayEvent, 0> feed{};
        bool called = false;
        const auto result = replay_scheduled(feed, [&](const ReplayEvent&, const ReplayContext&) {
            called = true;
        });
        return result && !called;
    }

    struct OwningEventProxy {
        ReplayEvent event;
        bool& alive;

        OwningEventProxy(const ReplayEvent& source, bool& proxy_alive)
            : event{source}, alive{proxy_alive} {
            alive = true;
        }

        ~OwningEventProxy() {
            alive = false;
        }

        operator const ReplayEvent&() const && noexcept {
            return event;
        }
    };

    struct ProxyIterator {
        using iterator_concept = std::input_iterator_tag;
        using value_type = ReplayEvent;
        using difference_type = std::ptrdiff_t;

        const ReplayEvent* current{};
        bool* alive{};

        OwningEventProxy operator*() const {
            return {*current, *alive};
        }

        ProxyIterator& operator++() {
            ++current;
            return *this;
        }

        void operator++(int) {
            ++*this;
        }

        bool operator==(const ProxyIterator&) const = default;
    };

    bool keeps_temporary_proxy_alive() {
        constexpr std::array events{observation(opened, 100), observation(opened + 1ms, 101)};
        bool alive = false;
        const std::ranges::subrange feed{
            ProxyIterator{events.data(), &alive},
            ProxyIterator{events.data() + events.size(), &alive},
        };
        static_assert(std::ranges::input_range<decltype(feed)>);
        static_assert(!std::ranges::forward_range<decltype(feed)>);
        static_assert(std::convertible_to<OwningEventProxy, const ReplayEvent&>);
        static_assert(!std::convertible_to<OwningEventProxy&, const ReplayEvent&>);

        std::vector<MarketTimestamp> delivered;
        bool alive_in_each_callback = true;
        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event, const ReplayContext&) {
            alive_in_each_callback = alive_in_each_callback && alive;
            delivered.push_back(event.available_at());
        });
        return result && alive_in_each_callback && !alive &&
               delivered == std::vector{opened, opened + 1ms};
    }

    class AdlFeed {
    public:
        explicit AdlFeed(const std::array<ReplayEvent, 2>& events)
            : begin{events.data()}, end{events.data() + events.size()} {}

    private:
        const ReplayEvent* begin;
        const ReplayEvent* end;

        friend const ReplayEvent* begin(const AdlFeed& feed) noexcept {
            return feed.begin;
        }

        friend const ReplayEvent* end(const AdlFeed& feed) noexcept {
            return feed.end;
        }
    };

    bool traverses_feed_through_adl() {
        constexpr std::array events{observation(opened, 100), observation(opened + 1ms, 101)};
        const AdlFeed feed{events};
        static_assert(std::ranges::input_range<decltype(feed)>);

        std::vector<MarketTimestamp> delivered;
        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event, const ReplayContext&) {
            delivered.push_back(event.available_at());
        });
        return result && delivered == std::vector{opened, opened + 1ms};
    }

}  // namespace

int main() {
    if (!interleaves_followups_and_preserves_ties() ||
        !delivers_same_time_followup_before_reading_the_next_row()) {
        std::fputs("Scheduled replay broke event or input ordering\n", stderr);
        return 1;
    }
    if (!stops_at_the_first_regression() || !empty_feed_is_a_noop()) {
        std::fputs("Scheduled replay broke input validation\n", stderr);
        return 1;
    }
    if (!keeps_temporary_proxy_alive() || !traverses_feed_through_adl()) {
        std::fputs("Scheduled replay broke proxy lifetime or ADL traversal\n", stderr);
        return 1;
    }
}
