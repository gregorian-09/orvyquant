#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{82};
    constexpr MarketTimestamp start{10h};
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

    struct DelayedCancellationEligibility {
        [[nodiscard]] constexpr Result<MarketTimestamp, OrderEligibilityError>
        order_effective_at(const MarketTimestamp now,
                           const OrderRequest &request) const noexcept {
            const auto delay = request.quantity().scaled_units() == 1 ? 5ns : 1ns;
            return Result<MarketTimestamp, OrderEligibilityError>::success(now + delay);
        }

        [[nodiscard]] constexpr Result<MarketTimestamp, OrderEligibilityError>
        cancellation_effective_at(const MarketTimestamp now,
                                  [[maybe_unused]] const OrderRequest &request) const noexcept {
            return Result<MarketTimestamp, OrderEligibilityError>::success(now + 3ns);
        }
    };

    constexpr ReplayEvent bar(const MarketTimestamp time) {
        const auto interval = test_support::must_have_value(
                BarInterval::from_bounds(time - 1min, time));
        const auto value = price(100);
        const auto observed = test_support::must_have_value(
                BarEvent::from_observation(instrument, interval, time,
                                           OhlcBar{.open = value,
                                                   .high = value,
                                                   .low = value,
                                                   .close = value,
                                                   .volume = {}}));
        return test_support::must_have_value(
                ReplayEvent::from_payload(observed, time));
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
        return test_support::must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
    }

    /**
     * @brief Cancels a live order once, reports the terminal snapshot, and
     * deduplicates retries.
     *
     * The exact cancel key is retried in the same strategy callback. It must
     * return the original decision without emitting a second report. Reusing
     * that key for another order is a conflict and leaves the second order live.
     */
    bool cancel_is_idempotent_and_reported() {
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(2)));
        constexpr std::array feed{bar(start), print(start + 1ns, 2)};
        auto execution = policy();
        std::optional<OrderId> canceled_id;
        std::optional<OrderId> live_id;
        std::size_t cancel_reports = 0;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto first = context.submit(order_key(1), request);
                        const auto second = context.submit(order_key(2), request);
                        canceled_id = first
                                              ? std::optional{test_support::must_have_value(first)
                                                                      .order_id}
                                              : std::nullopt;
                        live_id = second
                                          ? std::optional{test_support::must_have_value(second)
                                                                  .order_id}
                                          : std::nullopt;
                        if (!first || !second || !canceled_id || !live_id) {
                            valid = false;
                            return;
                        }
                        const auto canceled = context.cancel(cancel_key(1), *canceled_id);
                        const auto retry = context.cancel(cancel_key(1), *canceled_id);
                        const auto conflict = context.cancel(cancel_key(1), *live_id);
                        const auto canceled_state = context.order(*canceled_id);
                        const auto live_state = context.order(*live_id);
                        valid = valid && canceled &&
                                test_support::must_have_value(canceled).is_new &&
                                test_support::must_have_value(canceled).result ==
                                        OrderCancelResult::Canceled &&
                                retry &&
                                !test_support::must_have_value(retry).is_new &&
                                test_support::must_have_value(retry).result ==
                                        test_support::must_have_value(canceled).result &&
                                !conflict &&
                                conflict.error() == OrderCancelError::ConflictingRequest &&
                                canceled_state &&
                                canceled_state->status() == OrderStatus::Canceled &&
                                canceled_state->closure_reason() ==
                                        OrderClosureReason::UserRequest &&
                                canceled_state->open_quantity().scaled_units() == 0 &&
                                live_state && live_state->status() == OrderStatus::Working;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fills;
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++cancel_reports;
                        const auto state = context.order(report->order_id());
                        valid = valid && canceled_id == report->order_id() &&
                                report->request_id() == cancel_key(1) &&
                                report->result() == OrderCancelResult::Canceled &&
                                report->requested_at() == start &&
                                report->effective_at() == start &&
                                report->order_status() == OrderStatus::Canceled &&
                                report->closure_reason() == OrderClosureReason::UserRequest &&
                                report->filled_quantity().scaled_units() == 0 &&
                                report->open_quantity().scaled_units() == 0 && state &&
                                state->status() == OrderStatus::Canceled;
                    }
                });
        return replayed && valid && canceled_id && live_id && cancel_reports == 1 &&
               fills == 1;
    }

    /**
     * @brief Cancels only the open remainder after a prior partial execution.
     *
     * One unit of a two-unit order fills first. The later cancellation retains
     * the executed unit, closes the remainder, and prevents the following
     * print from reviving the order.
     */
    bool partial_fill_then_cancel_preserves_executed_quantity() {
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(2)));
        constexpr std::array feed{bar(start), print(start + 1ns, 1), bar(start + 2ns),
                                  print(start + 3ns, 2)};
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t fills = 0;
        std::size_t cancel_reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        if (!id) {
                            const auto accepted = context.submit(order_key(1), request);
                            id = accepted
                                         ? std::optional{test_support::must_have_value(accepted)
                                                                 .order_id}
                                         : std::nullopt;
                            valid = valid && accepted && id;
                        } else {
                            const auto canceled = context.cancel(cancel_key(2), *id);
                            const auto state = context.order(*id);
                            valid = valid && canceled &&
                                    test_support::must_have_value(canceled).is_new && state &&
                                    state->status() == OrderStatus::Canceled &&
                                    state->filled_quantity() == quantity(1) &&
                                    state->open_quantity().scaled_units() == 0;
                        }
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && id == fill->order_id() &&
                                fill->quantity() == quantity(1);
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++cancel_reports;
                        valid = valid && id == report->order_id() &&
                                report->result() == OrderCancelResult::Canceled &&
                                report->order_status() == OrderStatus::Canceled &&
                                report->filled_quantity() == quantity(1) &&
                                report->open_quantity().scaled_units() == 0 &&
                                report->effective_at() == start + 2ns;
                    }
                });
        return replayed && valid && id && fills == 1 && cancel_reports == 1;
    }

    /**
     * @brief Reports TooLateToCancel when the order has already filled completely.
     *
     * An exact retry returns the first result and does not emit another report.
     */
    bool filled_order_rejects_later_cancel_once() {
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(1)));
        constexpr std::array feed{bar(start), print(start + 1ns, 1)};
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t fills = 0;
        std::size_t reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(order_key(1), request);
                        id = accepted
                                     ? std::optional{test_support::must_have_value(accepted)
                                                             .order_id}
                                     : std::nullopt;
                        valid = valid && accepted && id;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        const auto first = context.cancel(cancel_key(7), fill->order_id());
                        const auto retry = context.cancel(cancel_key(7), fill->order_id());
                        const auto state = context.order(fill->order_id());
                        valid = valid && first &&
                                test_support::must_have_value(first).is_new &&
                                test_support::must_have_value(first).result ==
                                        OrderCancelResult::TooLateToCancel &&
                                retry &&
                                !test_support::must_have_value(retry).is_new && state &&
                                state->status() == OrderStatus::Filled;
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++reports;
                        valid = valid && id == report->order_id() &&
                                report->request_id() == cancel_key(7) &&
                                report->result() == OrderCancelResult::TooLateToCancel &&
                                report->order_status() == OrderStatus::Filled &&
                                report->filled_quantity() == quantity(1) &&
                                report->open_quantity().scaled_units() == 0;
                    }
                });
        return replayed && valid && id && fills == 1 && reports == 1;
    }

    /** @brief Delayed cancellation permits fills through its effective timestamp.
     * The second print shares the cancellation timestamp and must execute before
     * the cancellation takes effect. The following print must not revive it.
     */
    bool delayed_cancel_is_effective_at_its_exact_time() {
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(3)));
        constexpr std::array feed{bar(start), print(start + 2ns, 1), print(start + 3ns, 1),
                                  print(start + 4ns, 2)};
        auto execution = policy();
        constexpr DelayedCancellationEligibility timing{};
        std::optional<OrderId> id;
        std::optional<OrderId> canceled_before_arrival;
        std::size_t fills = 0;
        std::size_t reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(order_key(11), request);
                        id = accepted ? accepted.value().order_id : std::nullopt;
                        const auto replaced = id
                                                      ? context.replace(cancel_key(11), order_key(12),
                                                                        *id, request)
                                                      : Result<OrderReplaceReceipt,
                                                               RiskAwareOrderReplaceError>::failure(OrderSubmissionError::ConflictingRequest);
                        constexpr auto later_request = test_support::must_have_value(
                                OrderRequest::market(instrument, OrderSide::Buy, quantity(1)));
                        const auto later = context.submit(order_key(13), later_request);
                        canceled_before_arrival =
                                later ? later.value().order_id : std::nullopt;
                        const auto later_cancel = canceled_before_arrival
                                                          ? context.cancel(cancel_key(12),
                                                                           *canceled_before_arrival)
                                                          : Result<OrderCancelReceipt,
                                                                   OrderCancelError>::failure(OrderCancelError::UnknownOrder);
                        const auto cancellation = id ? context.cancel(cancel_key(11), *id)
                                                     : Result<OrderCancelReceipt,
                                                              OrderCancelError>::failure(OrderCancelError::UnknownOrder);
                        const auto state = id ? context.order(*id) : std::nullopt;
                        const auto *replace_issue = replaced
                                                            ? nullptr
                                                            : std::get_if<OrderReplaceFailure>(
                                                                      &replaced.error());
                        valid = valid && accepted && id && !replaced &&
                                replace_issue != nullptr &&
                                *replace_issue == OrderReplaceFailure::CancellationPending &&
                                cancellation && !cancellation.value().is_new &&
                                cancellation.value().result == OrderCancelResult::Pending &&
                                state && state->status() == OrderStatus::PendingCancel && later &&
                                canceled_before_arrival && later_cancel &&
                                later_cancel.value().is_new &&
                                later_cancel.value().result == OrderCancelResult::Pending;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && id == fill->order_id() &&
                                (fill->executed_at() == start + 2ns ||
                                 fill->executed_at() == start + 3ns);
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++reports;
                        const auto retry = context.cancel(report->request_id(), report->order_id());
                        const auto expected_filled = report->order_id() == id
                                                             ? quantity(2)
                                                             : quantity(0);
                        valid = valid &&
                                (report->order_id() == id ||
                                 report->order_id() == canceled_before_arrival) &&
                                report->result() == OrderCancelResult::Canceled &&
                                report->requested_at() == start &&
                                report->effective_at() == start + 3ns &&
                                report->filled_quantity() == expected_filled &&
                                report->open_quantity().scaled_units() == 0 && retry &&
                                !retry.value().is_new &&
                                retry.value().result == OrderCancelResult::Canceled;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{},
                detail::NoHardRiskGate{}, timing);
        return replayed && valid && id && canceled_before_arrival && fills == 2 && reports == 2;
    }

    /** @brief Batched stale-arrival compaction preserves a still-live arrival.
     * Sixty-five orders are canceled before their arrival time. The live order's
     * timer must survive compaction and remain fillable at its exact arrival.
     */
    bool stale_arrival_compaction_preserves_live_orders() {
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(1)));
        constexpr std::array feed{bar(start), print(start + 4ns, 65),
                                  print(start + 5ns, 1)};
        auto execution = policy();
        constexpr DelayedCancellationEligibility timing{};
        std::optional<OrderId> live_id;
        std::size_t accepted_count = 0;
        std::size_t canceled_count = 0;
        std::size_t fill_count = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        for (std::uint64_t sequence = 1; sequence <= 65; ++sequence) {
                            const auto accepted = context.submit(order_key(sequence), request);
                            if (!accepted || !accepted.value().order_id) {
                                valid = false;
                                continue;
                            }
                            ++accepted_count;
                            const auto canceled = context.cancel(
                                    cancel_key(sequence), *accepted.value().order_id);
                            valid = valid && canceled && canceled.value().is_new &&
                                    canceled.value().result == OrderCancelResult::Pending;
                        }
                        const auto live = context.submit(order_key(100), request);
                        live_id = live ? live.value().order_id : std::nullopt;
                        valid = valid && live && live_id;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fill_count;
                        valid = valid && live_id == fill->order_id() &&
                                fill->executed_at() == start + 5ns;
                    } else if (const auto *report =
                                       std::get_if<OrderCancelReport>(&event.payload())) {
                        ++canceled_count;
                        valid = valid && report->result() == OrderCancelResult::Canceled &&
                                report->effective_at() == start + 3ns &&
                                report->filled_quantity().scaled_units() == 0;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{},
                detail::NoHardRiskGate{}, timing);
        return replayed && valid && live_id && accepted_count == 65 &&
               canceled_count == 65 && fill_count == 1;
    }

} // namespace

int main() try {
    return cancel_is_idempotent_and_reported() &&
                           partial_fill_then_cancel_preserves_executed_quantity() &&
                           filled_order_rejects_later_cancel_once() &&
                           delayed_cancel_is_effective_at_its_exact_time() &&
                           stale_arrival_compaction_preserves_live_orders()
                   ? 0
                   : 1;
} catch (...) {
    return 1;
}
