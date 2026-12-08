#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <type_traits>
#include <variant>

namespace {

    using orvyquant::BarEvent;
    using orvyquant::BarInterval;
    using orvyquant::BarOpenEvent;
    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketEvent;
    using orvyquant::MarketTimestamp;
    using orvyquant::OhlcBar;
    using orvyquant::OrderId;
    using orvyquant::OrderSide;
    using orvyquant::OrderSubmissionId;
    using orvyquant::OrderSubmitterId;
    using orvyquant::OrderUpdate;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::QuoteEvent;
    using orvyquant::QuoteSide;
    using orvyquant::ReplayEvent;
    using orvyquant::ReplayPayload;
    using orvyquant::TopOfBook;
    using orvyquant::Trade;
    using orvyquant::TradePrintEvent;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{42};
    constexpr MarketTimestamp observed{9h + 30min};
    constexpr auto price = Price::from_scaled_units(10'000).value();
    constexpr MarketEvent observation{.timestamp = observed, .price = price, .instrument_id = instrument};
    constexpr TradePrintEvent print{
        .trade = Trade{.price = price, .size = Quantity::from_scaled_units(20).value()},
        .timestamp = observed,
        .instrument_id = instrument,
    };
    constexpr BarOpenEvent opening{.starts_at = observed, .price = price, .instrument_id = instrument};
    constexpr QuoteEvent quote{
        .top_of_book = TopOfBook{
            .bid = QuoteSide{.price = price, .displayed_size = std::nullopt},
            .ask = QuoteSide{.price = Price::from_scaled_units(10'001).value(),
                             .displayed_size = std::nullopt},
        },
        .timestamp = observed,
        .instrument_id = instrument,
    };
    constexpr auto interval = BarInterval::from_bounds(observed - 1min, observed).value();
    constexpr auto bar = BarEvent::from_observation(
        instrument, interval, observed + 2ms,
        OhlcBar{.open = price, .high = price, .low = price, .close = price, .volume = {}}).value();
    constexpr auto fill = Fill::from_execution(
        ExecutionId{101}, OrderId{1}, instrument, OrderSide::Buy, price,
        Quantity::from_scaled_units(1).value(), observed).value();
    constexpr auto update = OrderUpdate::rejected(
        OrderSubmissionId{.sequence = 7, .submitter = OrderSubmitterId{1}}, instrument, observed + 1ms);

    constexpr bool respects_availability_bound(const ReplayPayload& payload,
                                                const MarketTimestamp earliest,
                                                const std::chrono::nanoseconds step) {
        const auto on_time = ReplayEvent::from_payload(payload, earliest);
        const auto delayed = ReplayEvent::from_payload(payload, earliest + step);
        return !ReplayEvent::from_payload(payload, earliest - step) &&
               on_time && on_time->available_at() == earliest &&
               delayed && delayed->available_at() == earliest + step &&
               delayed->payload().index() == payload.index();
    }

    static_assert(respects_availability_bound(observation, observation.timestamp, 1ns));
    static_assert(respects_availability_bound(print, print.timestamp, 1ns));
    static_assert(respects_availability_bound(opening, opening.starts_at, 1ns));
    static_assert(respects_availability_bound(quote, quote.timestamp, 1ns));
    static_assert(respects_availability_bound(bar, bar.available_at(), 1ns));
    static_assert(respects_availability_bound(fill, fill.executed_at(), 1ns));
    static_assert(respects_availability_bound(update, update.effective_at(), 1ns));
    static_assert(!ReplayEvent::from_payload(bar, bar.interval().end()));
    static_assert(!std::is_default_constructible_v<ReplayEvent>);

    template <typename Event>
    concept BorrowsFromTemporary = requires(Event&& event) {
        static_cast<Event&&>(event).payload();
    };

    static_assert(!BorrowsFromTemporary<ReplayEvent>);

    constexpr bool keeps_an_owned_payload() {
        ReplayPayload original = observation;
        const auto replay_event = ReplayEvent::from_payload(original, observed + 1ms);
        original = fill;
        const auto* saved = replay_event ? std::get_if<MarketEvent>(&replay_event->payload()) : nullptr;
        return saved && saved->timestamp == observed && saved->instrument_id == instrument &&
               saved->price.scaled_units() == price.scaled_units();
    }

    static_assert(keeps_an_owned_payload());

    bool replay_delivers_mixed_events_in_supplied_order(const std::chrono::nanoseconds delay) {
        const auto fill_event = ReplayEvent::from_payload(fill, observed + delay);
        if (!fill_event || fill_event->available_at() != observed + 5ms) {
            return false;
        }
        const std::array events{
            ReplayEvent::from_payload(observation, observed).value(),
            ReplayEvent::from_payload(update, update.effective_at()).value(),
            ReplayEvent::from_payload(bar, bar.available_at()).value(),
            ReplayEvent::from_payload(print, observed + 3ms).value(),
            *fill_event,
        };
        std::size_t delivered = 0;
        bool correct = true;
        orvyquant::replay(events, [&](const ReplayEvent& event) {
            correct = correct && delivered < events.size() && &event == &events[delivered];
            if (const auto* delivered_fill = std::get_if<Fill>(&event.payload())) {
                correct = correct && *delivered_fill == fill &&
                          delivered_fill->executed_at() == observed &&
                          event.available_at() == observed + 5ms;
            }
            if (const auto* delivered_print = std::get_if<TradePrintEvent>(&event.payload())) {
                correct = correct && delivered_print->instrument_id == instrument &&
                          delivered_print->timestamp == observed && event.available_at() == observed + 3ms &&
                          delivered_print->trade.price.scaled_units() == 10'000 &&
                          delivered_print->trade.size && delivered_print->trade.size->scaled_units() == 20;
            }
            ++delivered;
        });
        return correct && delivered == events.size();
    }

}  // namespace

int main() {
    const volatile std::chrono::nanoseconds::rep runtime_step = 1;
    const std::chrono::nanoseconds step{runtime_step};
    if (!respects_availability_bound(observation, observation.timestamp, step) ||
        !respects_availability_bound(print, print.timestamp, step) ||
        !respects_availability_bound(opening, opening.starts_at, step) ||
        !respects_availability_bound(quote, quote.timestamp, step) ||
        !respects_availability_bound(bar, bar.available_at(), step) ||
        !respects_availability_bound(fill, fill.executed_at(), step) ||
        !respects_availability_bound(update, update.effective_at(), step) ||
        !keeps_an_owned_payload() ||
        !replay_delivers_mixed_events_in_supplied_order(5ms * step.count())) {
        std::fputs("Replay event lost its payload or allowed an invalid delivery time\n", stderr);
        return 1;
    }
}
