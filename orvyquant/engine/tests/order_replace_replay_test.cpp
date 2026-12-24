#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{83};
    constexpr MarketTimestamp start{11h};
    constexpr auto quantity = [](const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    };
    constexpr auto price = [](const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    };
    constexpr auto order_key = [](const std::uint64_t sequence) {
        return OrderSubmissionId{.sequence = sequence,
                                 .submitter = OrderSubmitterId{1}};
    };
    constexpr auto cancel_key = [](const std::uint64_t sequence) {
        return OrderCancelRequestId{.sequence = sequence,
                                    .submitter = OrderSubmitterId{1}};
    };

    constexpr ReplayEvent bar(const MarketTimestamp time) {
        const auto interval = test_support::must_have_value(
                BarInterval::from_bounds(time - 1min, time));
        const auto value = price(100);
        const auto observation = test_support::must_have_value(
                BarEvent::from_observation(instrument, interval, time,
                                           OhlcBar{.open = value,
                                                   .high = value,
                                                   .low = value,
                                                   .close = value,
                                                   .volume = {}}));
        return test_support::must_have_value(
                ReplayEvent::from_payload(observation, time));
    }

    constexpr ReplayEvent print(const MarketTimestamp time,
                                const std::uint64_t size) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                TradePrintEvent{
                        .trade = Trade{.price = price(100), .size = quantity(size)},
                        .timestamp = time,
                        .instrument_id = instrument,
                },
                time));
    }

    auto policy() {
        return test_support::must_have_value(
                NextTradePrintPolicy::create(TradePrintLimitRule::TouchOrBetter,
                                             UnknownTradeSizeRule::WaitForKnownSize));
    }

    /**
     * @brief Replaces a partially filled order using the desired total quantity.
     *
     * Thirty of one hundred units fill. A desired replacement total of eighty
     * therefore creates a new order for fifty. An exact retry reuses both
     * operation keys, creates no third order, and the later print fills only
     * the replacement remainder.
     */
    bool partial_fill_replace_uses_remaining_target_and_retries() {
        constexpr auto original = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(100)));
        constexpr auto target = test_support::must_have_value(OrderRequest::limit(
                instrument, OrderSide::Buy, quantity(80), price(101)));
        constexpr std::array feed{
                bar(start),
                print(start + 1ns, 30),
                bar(start + 2ns),
                print(start + 3ns, 50),
        };
        auto execution = policy();
        std::optional<OrderId> old_id;
        std::optional<OrderId> new_id;
        std::size_t fills = 0;
        std::size_t cancel_reports = 0;
        bool cancel_snapshot_visible = false;
        bool replacement_ack_visible = false;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        if (!old_id) {
                            const auto accepted = context.submit(order_key(1), original);
                            old_id = accepted ? test_support::must_have_value(accepted).order_id
                                              : std::nullopt;
                            valid = valid && accepted && old_id;
                            return;
                        }
                        const auto replaced =
                                context.replace(cancel_key(4), order_key(2), *old_id, target);
                        const auto retried =
                                context.replace(cancel_key(4), order_key(2), *old_id, target);
                        const auto old_order = context.order(*old_id);
                        valid =
                                valid && replaced && retried &&
                                test_support::must_have_value(replaced).filled_before_replace ==
                                        quantity(30) &&
                                test_support::must_have_value(replaced).cancellation.result ==
                                        OrderCancelResult::Canceled &&
                                test_support::must_have_value(replaced).cancellation.is_new &&
                                test_support::must_have_value(replaced).replacement &&
                                test_support::must_have_value(replaced).replacement->is_new &&
                                test_support::must_have_value(replaced).replacement->order_id &&
                                test_support::must_have_value(retried).replacement &&
                                !test_support::must_have_value(retried).cancellation.is_new &&
                                !test_support::must_have_value(retried).replacement->is_new &&
                                old_order && old_order->status() == OrderStatus::PartiallyFilled &&
                                old_order->filled_quantity() == quantity(30) &&
                                old_order->open_quantity() == quantity(70);
                        if (replaced && test_support::must_have_value(replaced).replacement &&
                            test_support::must_have_value(replaced).replacement->order_id) {
                            new_id =
                                    test_support::must_have_value(replaced).replacement->order_id;
                            valid = valid && new_id != old_id && !context.order(*new_id);
                        }
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        const auto state = context.order(fill->order_id());
                        if (fills == 1) {
                            valid = valid && old_id == fill->order_id() &&
                                    fill->quantity() == quantity(30) && state &&
                                    state->status() == OrderStatus::PartiallyFilled;
                        } else {
                            valid = valid && fills == 2 && new_id == fill->order_id() &&
                                    fill->quantity() == quantity(50) && state &&
                                    state->status() == OrderStatus::Filled;
                        }
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++cancel_reports;
                        valid = valid && old_id == report->order_id() &&
                                report->result() == OrderCancelResult::Canceled &&
                                report->filled_quantity() == quantity(30) &&
                                report->open_quantity().scaled_units() == 0 &&
                                report->effective_at() == start + 2ns;
                        const auto state = old_id ? context.order(*old_id) : std::nullopt;
                        cancel_snapshot_visible = state &&
                                                  state->status() == OrderStatus::Canceled &&
                                                  state->filled_quantity() == quantity(30) &&
                                                  state->open_quantity() == Quantity{};
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Acknowledgement &&
                            new_id && update->order_id() == new_id) {
                            const auto state = context.order(*new_id);
                            replacement_ack_visible =
                                    state && state->request().quantity() == quantity(50) &&
                                    state->status() == OrderStatus::Working;
                        }
                    }
                });
        return replayed && valid && old_id && new_id && fills == 2 &&
               cancel_reports == 1 && cancel_snapshot_visible &&
               replacement_ack_visible;
    }

    /**
     * @brief Cancels the old remainder without creating an order when the target is
     * already filled.
     *
     * After thirty units have filled, a replacement target of twenty creates
     * no compensating trade and consumes no new order ID.
     */
    bool target_at_or_below_fills_creates_no_replacement() {
        constexpr auto original = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(30)));
        constexpr auto target = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(20)));
        constexpr std::array feed{bar(start), print(start + 1ns, 25),
                                  bar(start + 2ns)};
        auto execution = policy();
        std::optional<OrderId> old_id;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        if (!old_id) {
                            const auto accepted = context.submit(order_key(1), original);
                            old_id = accepted ? test_support::must_have_value(accepted).order_id
                                              : std::nullopt;
                        } else {
                            const auto result =
                                    context.replace(cancel_key(4), order_key(2), *old_id, target);
                            valid =
                                    valid && result &&
                                    test_support::must_have_value(result).filled_before_replace ==
                                            quantity(25) &&
                                    !test_support::must_have_value(result).replacement &&
                                    context.order(OrderId{2}) == std::nullopt;
                        }
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fills;
                    }
                });
        return replayed && valid && old_id == OrderId{1} && fills == 1;
    }

    /**
     * @brief Leaves the old order canceled when replacement validation rejects the
     * new request.
     *
     * The replacement uses unresolved TIF, which the run rejects. Sequential
     * replacement does not restore the order that was already canceled.
     */
    bool rejected_replacement_does_not_restore_old_order() {
        constexpr auto original = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(10)));
        constexpr auto invalid = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity(5), OrderValidity::unresolved()));
        constexpr std::array feed{bar(start), bar(start + 1ns)};
        auto execution = policy();
        std::optional<OrderId> old_id;
        bool valid = true;
        bool cancellation_visible = false;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *report = std::get_if<OrderCancelReport>(&event.payload())) {
                        if (old_id && report->order_id() == old_id) {
                            const auto visible = context.order(*old_id);
                            cancellation_visible =
                                    visible && visible->status() == OrderStatus::Canceled;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    if (!old_id) {
                        const auto accepted = context.submit(order_key(1), original);
                        old_id = accepted ? test_support::must_have_value(accepted).order_id
                                          : std::nullopt;
                        valid = valid && accepted && old_id;
                        return;
                    }
                    const auto replaced =
                            context.replace(cancel_key(4), order_key(2), *old_id, invalid);
                    const auto old_order = context.order(*old_id);
                    valid =
                            valid && !replaced &&
                            std::get_if<OrderSubmissionError>(&replaced.error()) != nullptr &&
                            std::get<OrderSubmissionError>(replaced.error()) ==
                                    OrderSubmissionError::UnresolvedTimeInForce &&
                            old_order && old_order->status() == OrderStatus::Working;
                });
        return replayed && valid && old_id == OrderId{1} && cancellation_visible;
    }

} // namespace

int main() try {
    if (!partial_fill_replace_uses_remaining_target_and_retries()) {
        std::fputs("Partial-fill replacement target or idempotent retry failed\n",
                   stderr);
        return 1;
    }
    if (!target_at_or_below_fills_creates_no_replacement()) {
        std::fputs("Replacement below prior fills created an order\n", stderr);
        return 1;
    }
    if (!rejected_replacement_does_not_restore_old_order()) {
        std::fputs("Rejected replacement restored the old order\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
