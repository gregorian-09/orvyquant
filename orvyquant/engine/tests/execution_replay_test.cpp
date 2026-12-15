#include "orvyquant/concepts/headers/concepts.hpp"

// Check the public concepts before including any execution or replay headers.
static_assert(orvyquant::MidpointTickLookup<decltype([](orvyquant::InstrumentId) noexcept {
    return std::optional<orvyquant::TickSize>{};
})>);
static_assert(!orvyquant::MidpointTickLookup<decltype([](orvyquant::InstrumentId) noexcept { return 0; })>);
static_assert(orvyquant::MidpointSizeModel<decltype([](const auto&, const auto&) noexcept {
    return std::optional<orvyquant::Quantity>{};
})>);
static_assert(!orvyquant::MidpointSizeModel<decltype([](const auto&, const auto&) noexcept { return 0; })>);

#include "orvyquant/domain/headers/execution/fresh_standing_quote.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/headers/execution/next_quote_midpoint.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <utility>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId stock{42};
    constexpr InstrumentId other_stock{43};
    constexpr MarketTimestamp open_time{9h + 31min};
    constexpr auto close_time = open_time + 1min;
    constexpr auto one = Quantity::from_scaled_units(1).value();
    constexpr auto price = [](std::int64_t units) { return Price::from_scaled_units(units).value(); };
    constexpr OrderSubmissionId close_signal{.sequence = 1, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId open_signal{.sequence = 2, .submitter = OrderSubmitterId{1}};
    constexpr auto buy = OrderRequest::market(stock, OrderSide::Buy, one).value();

    constexpr ReplayEvent close(MarketTimestamp end, int closing_price) {
        const auto interval = BarInterval::from_bounds(end - 1min, end).value();
        const auto value = price(closing_price);
        const auto bar = BarEvent::from_observation(stock, interval, end,
            OhlcBar{.open = value, .high = value, .low = value, .close = value, .volume = {}}).value();
        return ReplayEvent::from_payload(bar, end).value();
    }

    constexpr ReplayEvent opening(InstrumentId instrument) {
        return ReplayEvent::from_payload(
            BarOpenEvent{.starts_at = open_time, .price = price(102), .instrument_id = instrument}, open_time).value();
    }

    constexpr ReplayEvent quote(const MarketTimestamp timestamp, const std::int64_t bid, const std::int64_t ask,
                                const std::optional<Quantity> bid_size = std::nullopt,
                                const std::optional<Quantity> ask_size = std::nullopt) {
        const auto top = TopOfBook{
            .bid = QuoteSide{.price = price(bid), .displayed_size = bid_size},
            .ask = QuoteSide{.price = price(ask), .displayed_size = ask_size},
        };
        return ReplayEvent::from_payload(
            QuoteEvent{.top_of_book = top, .timestamp = timestamp, .instrument_id = stock}, timestamp).value();
    }

    constexpr ReplayEvent incomplete_quote(const MarketTimestamp timestamp) {
        const auto top = TopOfBook{
            .bid = QuoteSide{.price = price(99), .displayed_size = std::nullopt},
            .ask = std::nullopt,
        };
        return ReplayEvent::from_payload(
            QuoteEvent{.top_of_book = top, .timestamp = timestamp, .instrument_id = stock}, timestamp).value();
    }

    constexpr ReplayEvent ask_quote(const MarketTimestamp observed_at, const MarketTimestamp available_at,
                                    const std::optional<Quantity> displayed_size) {
        const auto top = TopOfBook{
            .bid = QuoteSide{.price = price(99), .displayed_size = std::nullopt},
            .ask = QuoteSide{.price = price(100), .displayed_size = displayed_size},
        };
        return ReplayEvent::from_payload(
            QuoteEvent{.top_of_book = top, .timestamp = observed_at, .instrument_id = stock},
            available_at).value();
    }

    constexpr std::array feed{close(open_time, 101), opening(other_stock), opening(stock), close(close_time, 104)};

    enum class Delivery { Signal, OtherOpening, Opening, Fill, Close };

    template <typename Policy>
    bool replays_same_feed_with(Policy&& policy, const bool expect_fill) {
        std::optional<OrderId> early;
        std::optional<OrderId> late;
        bool valid = true;
        std::vector<Delivery> deliveries;
        const auto replayed = replay_with_execution(feed, std::forward<Policy>(policy),
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                valid = valid && context.now() == event.available_at();
                if (const auto* bar = std::get_if<BarEvent>(&event.payload())) {
                    if (bar->bar().close.scaled_units() == 101) {
                        deliveries.push_back(Delivery::Signal);
                        const auto accepted = context.submit(close_signal, buy);
                        const auto retry = context.submit(close_signal, buy);
                        valid = valid && accepted && accepted.value().is_new && retry &&
                                !retry.value().is_new && retry.value().order_id == accepted.value().order_id;
                        if (accepted) {
                            early = accepted.value().order_id;
                        }
                    } else {
                        deliveries.push_back(Delivery::Close);
                        const auto order = late ? context.order(*late) : std::nullopt;
                        valid = valid && order && order->status() == OrderStatus::Working;
                    }
                } else if (const auto* open = std::get_if<BarOpenEvent>(&event.payload())) {
                    const auto order = early ? context.order(*early) : std::nullopt;
                    if (open->instrument_id == other_stock) {
                        deliveries.push_back(Delivery::OtherOpening);
                        valid = valid && order && order->status() == OrderStatus::Working;
                        return;
                    }
                    deliveries.push_back(Delivery::Opening);
                    valid = valid && order && order->status() ==
                        (expect_fill ? OrderStatus::Filled : OrderStatus::Working);
                    const auto accepted = context.submit(open_signal, buy);
                    if (accepted) {
                        late = accepted.value().order_id;
                    }
                    valid = valid && accepted && accepted.value().is_new && late && late != early;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    deliveries.push_back(Delivery::Fill);
                    valid = valid && early && fill->order_id() == *early &&
                            fill->price().scaled_units() == 102 && fill->executed_at() == open_time &&
                            fill->quantity().scaled_units() == 1;
                } else {
                    valid = false;
                }
            }, 1);
        const auto expected = expect_fill
            ? std::vector{Delivery::Signal, Delivery::OtherOpening, Delivery::Fill, Delivery::Opening, Delivery::Close}
            : std::vector{Delivery::Signal, Delivery::OtherOpening, Delivery::Opening, Delivery::Close};
        return valid && replayed && deliveries == expected;
    }

    bool custom_policy_can_leave_orders_pending() {
        std::size_t opening_calls = 0;
        bool valid = true;
        const auto hold = [&](const ReplayEvent& event, const WorkingOrder& order, MarketTimestamp&& accepted_at,
                              OrderAcceptanceCutoff&& cutoff, ExecutionId&& execution) -> std::optional<Fill> {
            if (std::holds_alternative<BarOpenEvent>(event.payload())) {
                ++opening_calls;
                valid = accepted_at == open_time && cutoff.includes(order.id()) && execution == ExecutionId{1};
            }
            return std::nullopt;
        };
        return replays_same_feed_with(hold, false) && opening_calls == 1 && valid;
    }

    bool rejects_a_colliding_historical_fill() {
        constexpr auto historical_time = open_time + 1ns;
        constexpr auto historical_fill = Fill::from_execution(
            ExecutionId{1}, OrderId{27}, stock, OrderSide::Buy, price(104), one, historical_time).value();
        constexpr std::array input{
            close(open_time, 101), opening(stock),
            ReplayEvent::from_payload(historical_fill, historical_time).value(), close(close_time, 104),
        };
        std::size_t reads = 0;
        std::size_t reports = 0;
        bool valid = true;
        const auto rows = input | std::views::transform([&](const ReplayEvent& event) -> const ReplayEvent& {
            ++reads;
            return event;
        });
        const auto replayed = replay_with_execution(rows, next_bar_open_fill,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    valid = valid && receipt && receipt.value().order_id.has_value();
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++reports;
                    valid = valid && fill->execution_id() == historical_fill.execution_id() &&
                            fill->order_id() != historical_fill.order_id() &&
                            fill->price().scaled_units() == 102;
                }
            });
        const auto* error = replayed ? nullptr : std::get_if<ExecutionReplayFailure>(&replayed.error());
        return valid && reads == 3 && reports == 1 && error && *error == ExecutionReplayFailure::HistoricalFill;
    }

    bool rejects_a_fill_that_violates_the_limit() {
        constexpr std::array input{close(open_time, 101), opening(stock), close(close_time, 104)};
        std::size_t reads = 0;
        std::size_t delivered = 0;
        bool accepted = false;
        const auto rows = input | std::views::transform([&](const ReplayEvent& event) -> const ReplayEvent& {
            ++reads;
            return event;
        });
        const auto outside_limit = [](const ReplayEvent& event, const WorkingOrder& order, MarketTimestamp,
                                      OrderAcceptanceCutoff, ExecutionId execution) {
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        price(102), one, event.available_at());
        };
        const auto replayed = replay_with_execution(rows, outside_limit,
            [&](const ReplayEvent&, const ExecutionReplayContext& context) {
                ++delivered;
                constexpr auto limit = OrderRequest::limit(stock, OrderSide::Buy, one, price(101)).value();
                const auto receipt = context.submit(close_signal, limit);
                accepted = receipt && receipt.value().order_id.has_value();
            });
        return accepted && !replayed && reads == 2 && delivered == 1 &&
               std::get_if<ExecutionReplayFailure>(&replayed.error()) &&
               std::get<ExecutionReplayFailure>(replayed.error()) == ExecutionReplayFailure::InvalidFill;
    }

    bool quote_events_reach_policy_with_invalid_quotes_preserved() {
        constexpr auto crossed_at = open_time + 1ns;
        constexpr auto locked_at = open_time + 2ns;
        constexpr auto incomplete_at = open_time + 3ns;
        constexpr auto valid_at = open_time + 4ns;
        constexpr std::array input{
            close(open_time, 101),
            quote(crossed_at, 101, 100),
            quote(locked_at, 100, 100),
            incomplete_quote(incomplete_at),
            quote(valid_at, 99, 100),
        };

        std::optional<OrderId> order_id;
        std::size_t positive = 0;
        std::size_t strategy_crossed = 0;
        std::size_t strategy_locked = 0;
        std::size_t strategy_incomplete = 0;
        std::size_t fills = 0;
        bool valid = true;
        const auto ask_policy = [&](const ReplayEvent& event, const WorkingOrder& order,
                                    const MarketTimestamp accepted_at, OrderAcceptanceCutoff,
                                    const ExecutionId execution) -> std::optional<Fill> {
            const auto* observed = std::get_if<QuoteEvent>(&event.payload());
            if (!observed) {
                return std::nullopt;
            }
            valid = valid && accepted_at == open_time;
            if (observed->top_of_book.spread_state() != SpreadState::Positive ||
                !observed->top_of_book.ask) {
                valid = false;
                return std::nullopt;
            }
            ++positive;
            return Fill::from_execution(
                execution, order.id(), order.request().instrument_id(), order.request().side(),
                observed->top_of_book.ask->price, order.open_quantity(), event.available_at());
        };
        const auto replayed = replay_with_execution(input, ask_policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (const auto* bar = std::get_if<BarEvent>(&event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    valid = valid && bar->bar().close.scaled_units() == 101 && receipt &&
                            receipt.value().is_new && receipt.value().order_id;
                    if (receipt) {
                        order_id = receipt.value().order_id;
                    }
                    return;
                }
                if (const auto* observed = std::get_if<QuoteEvent>(&event.payload())) {
                    strategy_crossed += observed->top_of_book.spread_state() == SpreadState::Crossed;
                    strategy_locked += observed->top_of_book.spread_state() == SpreadState::Locked;
                    strategy_incomplete += observed->top_of_book.spread_state() == SpreadState::Incomplete;
                    const auto order = order_id ? context.order(*order_id) : std::nullopt;
                    valid = valid && order && order->status() ==
                        (observed->timestamp == valid_at ? OrderStatus::Filled : OrderStatus::Working);
                    return;
                }
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && order_id && fill->order_id() == *order_id &&
                            fill->price().scaled_units() == 100 && fill->executed_at() == valid_at;
                    return;
                }
                valid = false;
            });
        return replayed && valid && strategy_crossed == 1 && strategy_locked == 1 &&
               strategy_incomplete == 1 &&
               positive == 1 && fills == 1;
    }

    bool strict_quote_quality_returns_diagnostic_without_waiting_orders() {
        constexpr auto crossed_at = open_time + 1ns;
        constexpr std::array input{quote(crossed_at, 101, 100)};
        std::size_t policy_calls = 0;
        std::size_t strategy_calls = 0;
        const auto policy = [&](const ReplayEvent&, const WorkingOrder&, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++policy_calls;
            return std::nullopt;
        };
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent&, const ExecutionReplayContext&) { ++strategy_calls; }, 0,
            QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::StopReplay});
        const auto* diagnostic = replayed ? nullptr : std::get_if<QuoteQualityDiagnostic>(&replayed.error());
        return diagnostic && diagnostic->instrument_id == stock && diagnostic->observed_at == crossed_at &&
               diagnostic->available_at == crossed_at && diagnostic->spread_state == SpreadState::Crossed &&
               diagnostic->issue == QuoteQualityIssue::Crossed &&
               diagnostic->bid && diagnostic->bid->scaled_units() == 101 &&
               diagnostic->ask && diagnostic->ask->scaled_units() == 100 &&
               diagnostic->action == QuoteQualityAction::StopReplay &&
               policy_calls == 0 && strategy_calls == 0;
    }

    bool explicit_allow_mode_passes_locked_quotes_to_execution_policy() {
        constexpr auto locked_at = open_time + 1ns;
        constexpr std::array input{close(open_time, 101), quote(locked_at, 100, 100)};
        std::optional<OrderId> order_id;
        std::size_t calls = 0;
        bool valid = true;
        const auto policy = [&](const ReplayEvent& event, const WorkingOrder& order,
                                MarketTimestamp, OrderAcceptanceCutoff, ExecutionId execution)
            -> std::optional<Fill> {
            const auto* observed = std::get_if<QuoteEvent>(&event.payload());
            if (!observed) {
                return std::nullopt;
            }
            ++calls;
            valid = valid && observed->top_of_book.spread_state() == SpreadState::Locked;
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        observed->top_of_book.ask->price, order.open_quantity(),
                                        event.available_at());
        };
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    if (receipt) {
                        order_id = receipt.value().order_id;
                    }
                    valid = valid && receipt && receipt.value().is_new && order_id;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    valid = valid && order_id && fill->order_id() == *order_id &&
                            fill->price().scaled_units() == 100 && fill->executed_at() == locked_at;
                }
            }, 0, QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::AllowForExecution});
        return replayed && valid && calls == 1;
    }

    bool unknown_size_rule_requires_an_explicit_assumption() {
        const auto run = [](const UnknownQuoteSizeRule rule, const std::optional<Quantity> size,
                            const bool expect_fill) {
            constexpr auto quote_at = open_time + 1ns;
            const std::array input{close(open_time, 101), ask_quote(quote_at, quote_at, size)};
            auto policy = NextQuoteAtTouchPolicy::create(rule);
            if (!policy) {
                return false;
            }
            std::optional<OrderId> order_id;
            bool valid = true;
            std::size_t fills = 0;
            const auto replayed = replay_with_execution(input, *policy,
                [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto receipt = context.submit(close_signal, buy);
                        valid = valid && receipt && receipt.value().is_new && receipt.value().order_id;
                        if (receipt) {
                            order_id = receipt.value().order_id;
                        }
                    } else if (const auto* quote = std::get_if<QuoteEvent>(&event.payload())) {
                        const auto order = order_id ? context.order(*order_id) : std::nullopt;
                        valid = valid && order && order->status() ==
                            (expect_fill ? OrderStatus::Filled : OrderStatus::Working) &&
                            quote->top_of_book.ask &&
                            quote->top_of_book.ask->displayed_size.has_value() == size.has_value() &&
                            (!size || quote->top_of_book.ask->displayed_size->scaled_units() ==
                                          size->scaled_units());
                    } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && order_id && fill->order_id() == *order_id &&
                                fill->price().scaled_units() == 100 &&
                                fill->quantity().scaled_units() == 1;
                    }
                });
            return replayed && valid && fills == (expect_fill ? 1U : 0U);
        };
        return !NextQuoteAtTouchPolicy::create(static_cast<UnknownQuoteSizeRule>(255)) &&
               run(UnknownQuoteSizeRule::WaitForKnownSize, std::nullopt, false) &&
               run(UnknownQuoteSizeRule::AssumeFullRemainder, std::nullopt, true) &&
               run(UnknownQuoteSizeRule::AssumeFullRemainder, Quantity{}, false);
    }

    bool stale_quote_does_not_trigger_execution() {
        constexpr auto observed_at = open_time + 1ns;
        constexpr auto available_at = open_time + 3ns;
        constexpr std::array input{close(open_time, 101), ask_quote(observed_at, available_at, std::nullopt)};
        auto policy = NextQuoteAtTouchPolicy::create(UnknownQuoteSizeRule::AssumeFullRemainder);
        if (!policy) {
            return false;
        }
        std::optional<OrderId> order_id;
        std::size_t fills = 0;
        bool working = false;
        const auto replayed = replay_with_execution(input, *policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    if (receipt) {
                        order_id = receipt.value().order_id;
                    }
                } else if (std::holds_alternative<QuoteEvent>(event.payload()) && order_id) {
                    const auto order = context.order(*order_id);
                    working = order && order->status() == OrderStatus::Working;
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fills;
                }
            }, 0, QuoteQualityPolicy{.maximum_quote_age = 1ns});
        return replayed && working && fills == 0;
    }

    bool stale_quote_stops_with_a_distinct_diagnostic() {
        constexpr auto observed_at = open_time + 1ns;
        constexpr auto available_at = open_time + 3ns;
        constexpr std::array input{ask_quote(observed_at, available_at, std::nullopt)};
        std::size_t policy_calls = 0;
        std::size_t strategy_calls = 0;
        const auto policy = [&](const ReplayEvent&, const WorkingOrder&, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++policy_calls;
            return std::nullopt;
        };
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent&, const ExecutionReplayContext&) { ++strategy_calls; }, 0,
            QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::StopReplay,
                               .maximum_quote_age = 1ns});
        const auto* diagnostic = replayed ? nullptr : std::get_if<QuoteQualityDiagnostic>(&replayed.error());
        return diagnostic && diagnostic->issue == QuoteQualityIssue::Stale &&
               diagnostic->spread_state == SpreadState::Positive && diagnostic->instrument_id == stock &&
               diagnostic->observed_at == observed_at && diagnostic->available_at == available_at &&
               diagnostic->bid && diagnostic->bid->scaled_units() == 99 &&
               diagnostic->ask && diagnostic->ask->scaled_units() == 100 &&
               diagnostic->action == QuoteQualityAction::StopReplay &&
               policy_calls == 0 && strategy_calls == 0;
    }

    bool stale_quote_policy_obeys_age_boundary_and_allow_action() {
        constexpr auto observed_at = open_time + 1ns;
        constexpr auto available_at = open_time + 3ns;
        constexpr std::array input{close(open_time, 101), ask_quote(observed_at, available_at, std::nullopt)};
        auto policy = NextQuoteAtTouchPolicy::create(UnknownQuoteSizeRule::AssumeFullRemainder);
        if (!policy) {
            return false;
        }
        std::size_t fills = 0;
        const auto boundary = replay_with_execution(input, *policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    static_cast<void>(context.submit(close_signal, buy));
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fills;
                }
            }, 0, QuoteQualityPolicy{.maximum_quote_age = 2ns});
        if (!boundary || fills != 1) {
            return false;
        }

        std::size_t custom_calls = 0;
        const auto custom = [&](const ReplayEvent&, const WorkingOrder&, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++custom_calls;
            return std::nullopt;
        };
        const auto allowed = replay_with_execution(input, custom,
            [](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    static_cast<void>(context.submit(close_signal, buy));
                }
            }, 0,
            QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::AllowForExecution,
                               .maximum_quote_age = 1ns});
        constexpr std::array<ReplayEvent, 0> no_events{};
        const auto invalid = replay_with_execution(no_events, custom,
            [](const ReplayEvent&, const ExecutionReplayContext&) {}, 0,
            QuoteQualityPolicy{.maximum_quote_age = -1ns});
        return allowed && custom_calls == 1 && !invalid &&
               std::get_if<ExecutionReplayFailure>(&invalid.error()) &&
               std::get<ExecutionReplayFailure>(invalid.error()) ==
                   ExecutionReplayFailure::InvalidQuoteQualityPolicy;
    }

    bool sell_orders_execute_at_the_bid() {
        constexpr auto quote_at = open_time + 1ns;
        constexpr std::array input{
            close(open_time, 101),
            ask_quote(quote_at, quote_at, Quantity::from_scaled_units(1).value()),
        };
        constexpr auto sell = OrderRequest::market(stock, OrderSide::Sell, one).value();
        auto policy = NextQuoteAtTouchPolicy::create(UnknownQuoteSizeRule::AssumeFullRemainder);
        if (!policy) {
            return false;
        }
        std::optional<OrderId> order_id;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, *policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, sell);
                    if (receipt) {
                        order_id = receipt.value().order_id;
                    }
                    valid = valid && receipt && receipt.value().is_new && order_id;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && fill->side() == OrderSide::Sell &&
                            fill->price().scaled_units() == 99 && fill->executed_at() == quote_at;
                }
            });
        return replayed && valid && order_id && fills == 1;
    }

    /**
     * @brief Keeps later same-quote fills out of the strategy view until their reports arrive.
     *
     * Two accepted orders share one displayed-size budget. Their fills are
     * committed before report delivery, so each report must advance only its
     * own order snapshot.
     */
    bool displayed_size_is_shared_and_partial_fills_reuse_the_order_id() {
        constexpr auto first_quote_at = open_time + 1ns;
        constexpr auto second_quote_at = open_time + 2ns;
        constexpr auto two_shares = Quantity::from_scaled_units(2).value();
        constexpr auto two_share_buy = OrderRequest::market(stock, OrderSide::Buy, two_shares).value();
        constexpr OrderSubmissionId second_signal{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr std::array input{
            close(open_time, 101),
            ask_quote(first_quote_at, first_quote_at, Quantity::from_scaled_units(3).value()),
            ask_quote(second_quote_at, second_quote_at, Quantity::from_scaled_units(1).value()),
        };
        auto policy = NextQuoteAtTouchPolicy::create(UnknownQuoteSizeRule::WaitForKnownSize);
        if (!policy) {
            return false;
        }
        std::optional<OrderId> first_order;
        std::optional<OrderId> second_order;
        std::array<OrderId, 3> fill_orders{};
        std::array<std::uint64_t, 3> fill_sizes{};
        std::size_t fill_count = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, *policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto first = context.submit(open_signal, two_share_buy);
                    const auto second = context.submit(second_signal, two_share_buy);
                    valid = valid && first && second && first.value().is_new && second.value().is_new;
                    if (first) {
                        first_order = first.value().order_id;
                    }
                    if (second) {
                        second_order = second.value().order_id;
                    }
                } else if (const auto* quote = std::get_if<QuoteEvent>(&event.payload())) {
                    const auto first = first_order ? context.order(*first_order) : std::nullopt;
                    const auto second = second_order ? context.order(*second_order) : std::nullopt;
                    if (quote->timestamp == first_quote_at) {
                        valid = valid && first && second && first->status() == OrderStatus::Filled &&
                                second->status() == OrderStatus::PartiallyFilled &&
                                second->filled_quantity().scaled_units() == 1;
                    } else {
                        valid = valid && second && second->status() == OrderStatus::Filled &&
                                second->filled_quantity().scaled_units() == 2;
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    valid = valid && fill_count < fill_orders.size() &&
                            fill->execution_id() == ExecutionId{fill_count + 1};
                    const auto first_state = first_order ? context.order(*first_order) : std::nullopt;
                    const auto second_state = second_order ? context.order(*second_order) : std::nullopt;
                    valid = valid && first_state && first_state->status() == OrderStatus::Filled && second_state &&
                        second_state->status() == (fill_count == 0 ? OrderStatus::Working :
                            (fill_count == 1 ? OrderStatus::PartiallyFilled : OrderStatus::Filled));
                    if (fill_count < fill_orders.size()) {
                        fill_orders[fill_count] = fill->order_id();
                        fill_sizes[fill_count] = fill->quantity().scaled_units();
                    }
                    ++fill_count;
                }
            });
        return replayed && valid && first_order && second_order && fill_count == 3 &&
               fill_orders[0] == *first_order && fill_sizes[0] == 2 &&
               fill_orders[1] == *second_order && fill_sizes[1] == 1 &&
               fill_orders[2] == *second_order && fill_sizes[2] == 1;
    }

    bool standing_quote_matches_once_at_arrival() {
        constexpr auto policy = FreshStandingQuotePolicy::create(
            2ns, UnknownQuoteSizeRule::AssumeFullRemainder).value();
        constexpr auto two = Quantity::from_scaled_units(2).value();
        constexpr auto large = OrderRequest::market(stock, OrderSide::Buy, two).value();
        constexpr std::array input{
            close(open_time, 101),                                      // No quote yet.
            ask_quote(open_time, open_time + 2ns, one),                  // Age at the bound.
            close(open_time + 2ns, 101),                                 // Displayed size used up.
            quote(open_time + 2ns, 100, 101),                            // New quote at the same time.
            quote(open_time + 3ns, 103, 102),                            // Clears the cached quote.
            close(open_time + 3ns, 101),
            ask_quote(open_time + 4ns, open_time + 4ns, std::nullopt),
            close(open_time + 7ns, 101),                                 // Standing quote has aged out.
        };
        std::size_t rows = 0;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    const auto order = context.order(fill->order_id());
                    valid = valid && rows == 2 && fill->order_id() == OrderId{2} &&
                            fill->price().scaled_units() == 100 && fill->quantity().scaled_units() == 1 &&
                            fill->executed_at() == open_time + 2ns && order &&
                            order->status() == OrderStatus::PartiallyFilled;
                    return;
                }
                ++rows;
                if (rows == 4) {
                    const auto retry = context.submit({2, OrderSubmitterId{1}}, large);
                    valid = valid && retry && !retry.value().is_new;
                } else if (rows != 5 && rows != 7) {
                    const auto receipt = context.submit({rows, OrderSubmitterId{1}}, large);
                    valid = valid && receipt && receipt.value().is_new && receipt.value().order_id;
                }
            });
        return replayed && valid && rows == input.size() && fills == 1;
    }

    constexpr auto quantity = [](const std::uint64_t units) { return Quantity::from_scaled_units(units).value(); };
    constexpr MidpointSizeRules example_size{
        BothMidpointSizes::AverageDown, OneMidpointSize::UseKnown, NoMidpointSizes::Wait};
    constexpr MidpointSizeRules rounded_up_size{
        BothMidpointSizes::AverageUp, OneMidpointSize::Wait, NoMidpointSizes::AssumeFullRemainder};
    constexpr MidpointSizeRules minimum_size{
        BothMidpointSizes::Minimum, OneMidpointSize::Wait, NoMidpointSizes::Wait};
    constexpr auto maximum_size = quantity(std::numeric_limits<std::uint64_t>::max());
    static_assert(example_size(quantity(40), quantity(20))->scaled_units() == 30);
    static_assert(example_size(quantity(40), std::nullopt)->scaled_units() == 40);
    static_assert(example_size(std::nullopt, std::nullopt)->scaled_units() == 0);
    static_assert(example_size(Quantity{}, quantity(40))->scaled_units() == 20);
    static_assert(example_size(std::nullopt, Quantity{})->scaled_units() == 0);
    static_assert(example_size(maximum_size, quantity(maximum_size.scaled_units() - 1))->scaled_units() ==
                  maximum_size.scaled_units() - 1);
    static_assert(rounded_up_size(maximum_size, quantity(maximum_size.scaled_units() - 1))->scaled_units() ==
                  maximum_size.scaled_units());
    static_assert(rounded_up_size(quantity(40), std::nullopt)->scaled_units() == 0);
    static_assert(!rounded_up_size(std::nullopt, std::nullopt));
    static_assert(minimum_size(quantity(40), quantity(20))->scaled_units() == 20);

    bool midpoint_rounds_to_the_instrument_grid() {
        struct Case {
            std::int64_t bid, ask, tick;
            MidpointPriceRounding rounding;
            std::optional<std::int64_t> expected;
        };
        using Rounding = MidpointPriceRounding;
        constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
        constexpr auto max_price = std::numeric_limits<std::int64_t>::max();
        constexpr Case cases[]{
            {10'000, 10'001, 1, Rounding::HalfUp, 10'001},
            {10'000, 10'001, 1, Rounding::HalfEven, 10'000},
            {10'005, 10'010, 5, Rounding::HalfEven, 10'010},
            {10'000, 10'005, 5, Rounding::HalfUp, 10'005},
            {-10'005, -10'000, 5, Rounding::HalfUp, -10'000},
            {min_price, max_price, 1, Rounding::HalfEven, 0},
            {max_price - 1, max_price, 1, Rounding::HalfUp, max_price},
            {10'001, 10'005, 5, Rounding::HalfUp, std::nullopt},
            {10'000, 10'005, 0, Rounding::HalfUp, std::nullopt},
        };
        for (const auto& [bid, ask, tick, rounding, expected] : cases) {
            const std::array input{close(open_time, 101), quote(open_time + 1ns, bid, ask, one, one)};
            NextQuoteMidpointPolicy policy{
                [&](InstrumentId id) noexcept {
                    return id == stock ? TickSize::from_increment(price(tick)) : std::nullopt;
                }, rounding, example_size};
            std::optional<std::int64_t> actual;
            std::size_t fills = 0;
            bool submitted = false;
            const auto replayed = replay_with_execution(input, policy,
                [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        submitted = context.submit(close_signal, buy).has_value();
                    } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                        actual = fill->price().scaled_units();
                        ++fills;
                    }
                });
            if (!replayed || !submitted || actual != expected || fills != expected.has_value()) {
                return false;
            }
        }
        return true;
    }

    bool midpoint_shares_its_budget_and_replenishes_on_the_next_quote() {
        constexpr auto first_quote_at = open_time + 2ns;
        constexpr auto second_quote_at = open_time + 3ns;
        constexpr auto large_buy = OrderRequest::market(stock, OrderSide::Buy, quantity(35)).value();
        constexpr auto sell = OrderRequest::market(stock, OrderSide::Sell, quantity(2)).value();
        constexpr auto below_midpoint = OrderRequest::limit(stock, OrderSide::Buy, one, price(10'000)).value();
        constexpr OrderSubmissionId limit_signal{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr std::array input{
            close(open_time, 101),
            quote(open_time + 1ns, 10'003, 10'001, quantity(40), quantity(20)), // Crossed.
            quote(first_quote_at, 10'000, 10'001, quantity(40), quantity(20)),
            quote(second_quote_at, 10'000, 10'001, quantity(40)),
        };
        NextQuoteMidpointPolicy policy{
            [](InstrumentId) noexcept { return TickSize::from_increment(price(1)); },
            MidpointPriceRounding::HalfUp, example_size};
        std::vector<Fill> fills;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    valid = context.submit(limit_signal, below_midpoint) &&
                            context.submit(close_signal, large_buy) && context.submit(open_signal, sell);
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    fills.push_back(*fill);
                    valid = valid && fill->price().scaled_units() == 10'001;
                }
            });
        return replayed && valid && fills.size() == 3 &&
               fills[0].order_id() == OrderId{2} && fills[0].quantity().scaled_units() == 30 &&
               fills[0].executed_at() == first_quote_at &&
               fills[1].order_id() == OrderId{2} && fills[1].quantity().scaled_units() == 5 &&
               fills[1].executed_at() == second_quote_at &&
               fills[2].order_id() == OrderId{3} && fills[2].quantity().scaled_units() == 2 &&
               fills[2].executed_at() == second_quote_at;
    }

    bool midpoint_rejects_reentry_and_releases_the_policy() {
        constexpr std::array input{close(open_time, 101), quote(open_time + 1ns, 100, 102, one, one)};
        constexpr std::array nested_input{quote(open_time, 102, 104)};
        std::function<void()> attempt_nested;
        auto lookup = [&](InstrumentId) noexcept {
            attempt_nested();
            return TickSize::from_increment(price(1));
        };
        auto size = [&](const auto&, const auto&) noexcept -> std::optional<Quantity> {
            attempt_nested();
            return quantity(2);
        };
        NextQuoteMidpointPolicy<decltype(lookup)&, decltype(size)&> policy{
            lookup, MidpointPriceRounding::HalfUp, size};
        std::size_t rejected = 0;
        std::size_t nested_deliveries = 0;
        attempt_nested = [&] {
            const auto nested = replay_with_execution(nested_input, policy,
                [&](const ReplayEvent&, const ExecutionReplayContext&) { ++nested_deliveries; });
            const auto* error = nested ? nullptr : std::get_if<ExecutionReplayFailure>(&nested.error());
            rejected += error && *error == ExecutionReplayFailure::PolicyInUse;
        };

        struct Stop {};
        try {
            static_cast<void>(replay_with_execution(input, policy,
                [](const ReplayEvent&, const ExecutionReplayContext&) { throw Stop{}; }));
            return false;
        } catch (const Stop&) {
            // The same instance must still accept a later run.
        }
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    valid = context.submit(close_signal, buy) && context.submit(open_signal, buy);
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && fill->order_id() == OrderId{fills} &&
                            fill->quantity().scaled_units() == 1 && fill->price().scaled_units() == 101;
                }
            });
        return replayed && valid && fills == 2 && rejected == 2 && nested_deliveries == 0;
    }

    constexpr ReplayEvent trade_print(const MarketTimestamp timestamp, const MarketTimestamp available_at,
                                      const int units, const std::optional<Quantity> size,
                                      const InstrumentId instrument = stock) {
        return ReplayEvent::from_payload(TradePrintEvent{
            .trade = Trade{.price = price(units), .size = size},
            .timestamp = timestamp,
            .instrument_id = instrument,
        }, available_at).value();
    }

    bool trade_print_limit_rules_apply_to_both_sides() {
        constexpr auto touch_at = open_time + 2ns;
        constexpr auto through_at = open_time + 3ns;
        constexpr int limit = 10'005;
        for (const auto side : {OrderSide::Buy, OrderSide::Sell}) {
            const int better = side == OrderSide::Buy ? limit - 1 : limit + 1;
            const int worse = side == OrderSide::Buy ? limit + 1 : limit - 1;
            const std::array input{
                close(open_time, 101),
                trade_print(open_time + 1ns, open_time + 1ns, worse, one),
                trade_print(touch_at, touch_at, limit, one),
                trade_print(through_at, through_at, better, one),
            };
            const auto request = OrderRequest::limit(stock, side, one, price(limit)).value();
            for (const auto rule : {TradePrintLimitRule::TouchOrBetter, TradePrintLimitRule::TradeThrough}) {
                auto policy = NextTradePrintPolicy::create(rule, UnknownTradeSizeRule::WaitForKnownSize).value();
                const bool touches = rule == TradePrintLimitRule::TouchOrBetter;
                bool valid = true;
                std::size_t fills = 0;
                const auto replayed = replay_with_execution(input, policy,
                    [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                        if (std::holds_alternative<BarEvent>(event.payload())) {
                            valid = context.submit(close_signal, request).has_value();
                        } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                            ++fills;
                            valid = valid && fill->side() == side &&
                                fill->price().scaled_units() == (touches ? limit : better) &&
                                fill->executed_at() == (touches ? touch_at : through_at);
                        }
                    });
                if (!replayed || !valid || fills != 1) {
                    return false;
                }
            }
        }
        return true;
    }

    bool trade_print_shares_size_and_preserves_causality() {
        constexpr auto source_at = open_time + 1ns;
        constexpr auto signal_at = open_time + 2ns;
        constexpr auto report_at = open_time + 3ns;
        constexpr auto next_at = open_time + 4ns;
        constexpr auto last_report_at = open_time + 5ns;
        constexpr auto large_buy = OrderRequest::market(stock, OrderSide::Buy, quantity(35)).value();
        constexpr auto sell = OrderRequest::market(stock, OrderSide::Sell, quantity(10)).value();
        constexpr OrderSubmissionId late_signal{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId reaction_signal{.sequence = 4, .submitter = OrderSubmitterId{1}};
        constexpr std::array input{
            close(open_time, 101),
            trade_print(source_at, source_at, 10'003, quantity(20), other_stock),
            close(signal_at, 101),
            quote(signal_at, 10'003, 10'004),
            trade_print(source_at, report_at, 10'004, quantity(20)),
            trade_print(next_at, next_at, 10'006, quantity(17)),
            trade_print(source_at, last_report_at, 10'004, quantity(10)),
        };
        auto policy = NextTradePrintPolicy::create(
            TradePrintLimitRule::TradeThrough, UnknownTradeSizeRule::WaitForKnownSize).value();
        std::vector<Fill> fills;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    if (context.now() == open_time) {
                        valid = context.submit(close_signal, large_buy) && context.submit(open_signal, sell);
                    } else {
                        valid = valid && context.submit(late_signal, buy).has_value();
                    }
                } else if (std::holds_alternative<TradePrintEvent>(event.payload())) {
                    if (context.now() == report_at) {
                        const auto first = context.order(OrderId{1});
                        const auto later = context.order(OrderId{3});
                        valid = valid && first && first->open_quantity().scaled_units() == 15 &&
                                later && later->status() == OrderStatus::Working &&
                                context.submit(reaction_signal, buy).has_value();
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    fills.push_back(*fill);
                }
            });
        return replayed && valid && fills.size() == 4 &&
               fills[0].order_id() == OrderId{1} && fills[0].quantity().scaled_units() == 20 &&
               fills[0].executed_at() == report_at && fills[0].price().scaled_units() == 10'004 &&
               fills[1].order_id() == OrderId{1} && fills[1].quantity().scaled_units() == 15 &&
               fills[1].executed_at() == next_at &&
               fills[2].order_id() == OrderId{2} && fills[2].quantity().scaled_units() == 2 &&
               fills[2].executed_at() == next_at &&
               fills[3].order_id() == OrderId{2} && fills[3].quantity().scaled_units() == 8 &&
               fills[3].executed_at() == last_report_at;
    }

    bool trade_print_preserves_source_order_for_equal_times() {
        constexpr std::array input{
            trade_print(open_time, open_time, 10'004, one),
            trade_print(open_time, open_time, 10'005, one),
        };
        auto policy = NextTradePrintPolicy::create(
            TradePrintLimitRule::TouchOrBetter, UnknownTradeSizeRule::WaitForKnownSize).value();
        bool submitted = false;
        bool valid = true;
        std::size_t prints = 0;
        std::size_t fills = 0;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<TradePrintEvent>(event.payload()) && ++prints == 1) {
                    submitted = context.submit(close_signal, buy).has_value();
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && prints == 1 && fill->price().scaled_units() == 10'005 &&
                            fill->executed_at() == open_time;
                }
            });
        return replayed && submitted && valid && prints == 2 && fills == 1;
    }

    static_assert(ReplayExecutionPolicy<NextTradePrintPolicy&>);
    static_assert(!ReplayExecutionPolicy<const NextTradePrintPolicy&>);

    struct CountedTradePrintPolicy : NextTradePrintPolicy {
        std::size_t proposals{};
        std::optional<NextTradePrintPolicy> copy;

        std::optional<Fill> operator()(auto&&... inputs) noexcept {
            ++proposals;
            return NextTradePrintPolicy::operator()(std::forward<decltype(inputs)>(inputs)...);
        }

        void on_fill_applied(const Fill& fill) noexcept {
            if (!copy) {
                copy.emplace(*this);
            }
            NextTradePrintPolicy::on_fill_applied(fill);
        }
    };

    bool trade_print_stops_at_capacity_and_keeps_order_priority() {
        constexpr auto first = open_time + 1ns;
        constexpr auto second = open_time + 2ns;
        constexpr auto third = open_time + 3ns;
        constexpr auto limited = OrderRequest::limit(stock, OrderSide::Buy, one, price(95)).value();
        constexpr std::array input{
            close(open_time, 101), trade_print(first, first, 100, one),
            trade_print(second, second, 95, quantity(2)), trade_print(third, third, 90, one),
        };
        CountedTradePrintPolicy policy{
            NextTradePrintPolicy::create(TradePrintLimitRule::TouchOrBetter, UnknownTradeSizeRule::WaitForKnownSize)
                .value(), 0, std::nullopt};
        std::vector<OrderId> fills;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    for (std::uint64_t id = 1; id <= 4; ++id) {
                        valid = valid && context.submit({id, OrderSubmitterId{1}}, id == 1 ? limited : buy).has_value();
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    fills.push_back(fill->order_id());
                }
            });
        if (!replayed || !valid || policy.proposals != 5 ||
            fills != std::vector{OrderId{2}, OrderId{1}, OrderId{3}, OrderId{4}} ||
            !policy.copy || policy.copy->can_match_more_orders()) {
            return false;
        }
        fills.clear();
        const auto copied = replay_with_execution(input, *policy.copy,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    valid = context.submit(close_signal, limited).has_value();
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    valid = valid && fill->executed_at() == second;
                    fills.push_back(fill->order_id());
                }
            });
        return copied && valid && fills == std::vector{OrderId{1}};
    }

    bool trade_print_distinguishes_zero_from_unknown() {
        constexpr auto zero_at = open_time + 1ns;
        constexpr auto unknown_at = open_time + 2ns;
        constexpr auto known_at = open_time + 3ns;
        constexpr std::array input{
            close(open_time, 101),
            trade_print(zero_at, zero_at, 10'004, Quantity{}),
            trade_print(unknown_at, unknown_at, 10'004, std::nullopt),
            trade_print(known_at, known_at, 10'004, one),
        };
        for (const auto rule : {UnknownTradeSizeRule::WaitForKnownSize, UnknownTradeSizeRule::AssumeFullRemainder}) {
            auto policy = NextTradePrintPolicy::create(TradePrintLimitRule::TouchOrBetter, rule).value();
            bool valid = true;
            std::size_t fills = 0;
            const auto expected = rule == UnknownTradeSizeRule::WaitForKnownSize ? known_at : unknown_at;
            const auto replayed = replay_with_execution(input, policy,
                [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        valid = context.submit(close_signal, buy).has_value();
                    } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && fill->executed_at() == expected;
                    }
                });
            if (!replayed || !valid || fills != 1) {
                return false;
            }
        }
        return true;
    }

}  // namespace

int main() {
    if (!replays_same_feed_with(next_bar_open_fill, true) ||
        !custom_policy_can_leave_orders_pending() ||
        !rejects_a_colliding_historical_fill() ||
        !rejects_a_fill_that_violates_the_limit() ||
        !quote_events_reach_policy_with_invalid_quotes_preserved() ||
        !strict_quote_quality_returns_diagnostic_without_waiting_orders() ||
        !stale_quote_stops_with_a_distinct_diagnostic() ||
        !stale_quote_policy_obeys_age_boundary_and_allow_action() ||
        !explicit_allow_mode_passes_locked_quotes_to_execution_policy() ||
        !unknown_size_rule_requires_an_explicit_assumption() ||
        !stale_quote_does_not_trigger_execution() ||
        !sell_orders_execute_at_the_bid() ||
        !displayed_size_is_shared_and_partial_fills_reuse_the_order_id() ||
        !standing_quote_matches_once_at_arrival() ||
        !midpoint_rounds_to_the_instrument_grid() ||
        !midpoint_shares_its_budget_and_replenishes_on_the_next_quote() ||
        !midpoint_rejects_reentry_and_releases_the_policy() ||
        !trade_print_limit_rules_apply_to_both_sides() ||
        !trade_print_shares_size_and_preserves_causality() ||
        !trade_print_preserves_source_order_for_equal_times() ||
        !trade_print_stops_at_capacity_and_keeps_order_priority() ||
        !trade_print_distinguishes_zero_from_unknown()) {
        std::fputs("Execution replay broke policy selection, causality, or fill validation\n", stderr);
        return 1;
    }
}
