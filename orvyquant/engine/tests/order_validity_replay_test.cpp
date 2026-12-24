#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/instruments/stock_terms.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{81};
    constexpr MarketTimestamp start{9h + 30min};
    constexpr auto deadline = start + 2ns;
    constexpr auto price = [](const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    };
    constexpr auto quantity = [](const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    };
    constexpr auto key = [](const std::uint64_t sequence) {
        return OrderSubmissionId{.sequence = sequence,
                                 .submitter = OrderSubmitterId{1}};
    };

    constexpr ReplayEvent bar_at(const MarketTimestamp time) {
        const auto interval = test_support::must_have_value(
                BarInterval::from_bounds(time - 1min, time));
        const auto close = price(100);
        const auto bar = test_support::must_have_value(
                BarEvent::from_observation(instrument, interval, time,
                                           OhlcBar{.open = close,
                                                   .high = close,
                                                   .low = close,
                                                   .close = close,
                                                   .volume = {}}));
        return test_support::must_have_value(ReplayEvent::from_payload(bar, time));
    }

    constexpr ReplayEvent print_at(const MarketTimestamp time,
                                   const std::uint64_t size,
                                   const std::int64_t units = 100) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                TradePrintEvent{
                        .trade = Trade{.price = price(units), .size = quantity(size)},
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
     * @brief A same-time eligible fill wins over inclusive GTD expiry.
     *
     * The order is accepted before the deadline, then the only eligible print
     * arrives exactly at that deadline. Replay must apply the fill before
     * expiring the remaining quantity and must not also emit an expiry report.
     */
    bool gtd_fill_wins_the_expiry_timestamp_tie() {
        constexpr auto order = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(1),
                                     OrderValidity::good_till_date(deadline)));
        constexpr std::array feed{bar_at(start), print_at(deadline, 1)};
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t fills = 0;
        std::size_t expiry_reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(key(1), order);
                        id = accepted ? test_support::must_have_value(accepted).order_id
                                      : std::nullopt;
                        valid = valid && accepted &&
                                test_support::must_have_value(accepted).is_new && id;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        const auto state = id ? context.order(*id) : std::nullopt;
                        valid = valid && id && fill->order_id() == *id &&
                                fill->executed_at() == deadline && state &&
                                state->status() == OrderStatus::Filled &&
                                state->filled_quantity() == quantity(1) &&
                                state->open_quantity().scaled_units() == 0;
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        ++expiry_reports;
                        valid = valid && update->status() == OrderStatus::Expired;
                    }
                });
        return replayed && valid && id && fills == 1 && expiry_reports == 0;
    }

    /**
     * @brief Expires an unfilled GTD order at its inclusive absolute deadline.
     *
     * An above-limit print is the current-time event at the deadline. It gives
     * the order a valid execution opportunity that cannot fill; expiry then
     * takes effect before the strategy receives that event's callback.
     */
    bool gtd_expires_after_the_deadline_attempt() {
        constexpr auto order = test_support::must_have_value(
                OrderRequest::limit(instrument, OrderSide::Buy, quantity(2), price(99),
                                    OrderValidity::good_till_date(deadline)));
        constexpr std::array feed{bar_at(start), print_at(deadline, 2, 100)};
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t expiry_reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(key(1), order);
                        id = accepted ? test_support::must_have_value(accepted).order_id
                                      : std::nullopt;
                        valid = valid && accepted && id;
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        ++expiry_reports;
                        const auto state = update->order_id()
                                                   ? context.order(*update->order_id())
                                                   : std::nullopt;
                        valid = valid && id == update->order_id() &&
                                update->status() == OrderStatus::Expired &&
                                update->closure_reason() == OrderClosureReason::TimeInForce &&
                                update->effective_at() == deadline &&
                                update->open_quantity() == Quantity{} &&
                                update->filled_quantity() == Quantity{} && state &&
                                state->status() == OrderStatus::Expired;
                    }
                });
        return replayed && valid && id && expiry_reports == 1;
    }

    /**
     * @brief Applies IOC partial-fill cancellation and preserves size after a
     * failed FOK attempt.
     *
     * A three-unit FOK order sees only two units and cancels without consuming
     * them. The following five-unit IOC order uses those two units, then
     * cancels its unfilled remainder in the same fill transaction.
     */
    bool fok_failure_preserves_liquidity_for_ioc() {
        constexpr auto fok = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity(3), OrderValidity::fill_or_kill()));
        constexpr auto ioc = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(5),
                                     OrderValidity::immediate_or_cancel()));
        constexpr std::array feed{bar_at(start), print_at(start + 1ns, 2)};
        auto execution = policy();
        std::optional<OrderId> fok_id;
        std::optional<OrderId> ioc_id;
        std::vector<Fill> fills;
        std::size_t fok_cancel_reports = 0;
        std::size_t ioc_cancel_reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto first = context.submit(key(1), fok);
                        const auto second = context.submit(key(2), ioc);
                        fok_id = first ? test_support::must_have_value(first).order_id
                                       : std::nullopt;
                        ioc_id = second ? test_support::must_have_value(second).order_id
                                        : std::nullopt;
                        valid =
                                valid && first && second && fok_id && ioc_id && *fok_id < *ioc_id;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        fills.push_back(*fill);
                        const auto state = context.order(fill->order_id());
                        valid = valid && state && fill->order_id() == ioc_id &&
                                fill->quantity() == quantity(2) &&
                                state->status() == OrderStatus::Canceled &&
                                state->filled_quantity() == quantity(2) &&
                                state->open_quantity() == Quantity{};
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        const auto state = update->order_id()
                                                   ? context.order(*update->order_id())
                                                   : std::nullopt;
                        valid = valid && update->status() == OrderStatus::Canceled &&
                                update->closure_reason() == OrderClosureReason::TimeInForce &&
                                state && state->status() == OrderStatus::Canceled &&
                                state->open_quantity() == Quantity{};
                        if (update->order_id() == fok_id) {
                            ++fok_cancel_reports;
                            valid = valid && update->filled_quantity() == Quantity{};
                        } else if (update->order_id() == ioc_id) {
                            ++ioc_cancel_reports;
                            valid = valid && update->filled_quantity() == quantity(2);
                        } else {
                            valid = false;
                        }
                    }
                });
        return replayed && valid && fills.size() == 1 && fok_cancel_reports == 1 &&
               ioc_cancel_reports == 1;
    }

    /**
     * @brief Fills a FOK order only when the current print covers its full
     * remainder.
     *
     * The first print is too small and causes a terminal no-fill cancellation;
     * a later larger print cannot revive the order. A separate run with enough
     * current size completes the whole order without a cancellation report.
     */
    bool fok_requires_one_complete_current_attempt() {
        constexpr auto fok = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity(2), OrderValidity::fill_or_kill()));
        constexpr std::array insufficient_feed{
                bar_at(start),
                print_at(start + 1ns, 1),
                print_at(start + 2ns, 2),
        };
        auto insufficient_policy = policy();
        std::optional<OrderId> rejected_id;
        std::size_t rejected_fills = 0;
        std::size_t rejected_updates = 0;
        bool valid = true;
        const auto rejected = replay_with_execution(
                insufficient_feed, insufficient_policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto receipt = context.submit(key(1), fok);
                        rejected_id = receipt
                                              ? test_support::must_have_value(receipt).order_id
                                              : std::nullopt;
                        valid = valid && receipt && rejected_id;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++rejected_fills;
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        ++rejected_updates;
                        valid = valid && update->status() == OrderStatus::Canceled &&
                                update->closure_reason() == OrderClosureReason::TimeInForce &&
                                update->effective_at() == start + 1ns;
                    }
                });

        constexpr std::array sufficient_feed{bar_at(start), print_at(start + 1ns, 2)};
        auto sufficient_policy = policy();
        std::size_t complete_fills = 0;
        std::size_t complete_updates = 0;
        const auto accepted = replay_with_execution(
                sufficient_feed, sufficient_policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        valid = valid && context.submit(key(1), fok).has_value();
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++complete_fills;
                        const auto state = context.order(fill->order_id());
                        valid = valid && fill->quantity() == quantity(2) && state &&
                                state->status() == OrderStatus::Filled;
                    } else if (std::holds_alternative<OrderUpdate>(event.payload())) {
                        ++complete_updates;
                    }
                });
        return rejected && accepted && valid && rejected_id && rejected_fills == 0 &&
               rejected_updates == 1 && complete_fills == 1 && complete_updates == 0;
    }

    /**
     * @brief Resolves a DAY order to its session close and lets a same-time fill
     * win.
     *
     * The calendar supplies a close at the second print. DAY is not derived
     * from the timestamp's date; the order fills at that close before any
     * remainder could expire.
     */
    bool day_order_uses_calendar_close_inclusive_of_fill() {
        struct Calendar {
            [[nodiscard]] static std::optional<TradingSessionWindow>
            session_at([[maybe_unused]] const InstrumentId instrument_id,
                       [[maybe_unused]] const MarketTimestamp at) {
                return TradingSessionWindow{
                        .opens_at = start, .closes_at = deadline, .session_key = 9};
            }
        };
        constexpr auto day = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity(1), OrderValidity::day()));
        constexpr std::array feed{bar_at(start), print_at(deadline, 1)};
        const Calendar calendar;
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t fills = 0;
        std::size_t expiry_reports = 0;
        bool expiry_visible_on_ack = false;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && id && update->order_id() == id) {
                            const auto visible = context.order(*id);
                            expiry_visible_on_ack =
                                    visible && visible->request().expires_at() == deadline;
                        }
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(key(1), day);
                        id = accepted ? test_support::must_have_value(accepted).order_id
                                      : std::nullopt;
                        const auto state = id ? context.order(*id) : std::nullopt;
                        valid = valid && accepted && !state;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && id && fill->order_id() == *id &&
                                fill->executed_at() == deadline;
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        ++expiry_reports;
                        valid = valid && update->status() == OrderStatus::Expired;
                    }
                },
                0, {}, {}, OrderSessionCalendar::borrow(calendar));
        return replayed && valid && id && fills == 1 && expiry_reports == 0 &&
               expiry_visible_on_ack;
    }

    /**
     * @brief Applies point-in-time tick and quantity rules before assigning an
     * order ID.
     *
     * The first request is off tick and the second violates the lot increment.
     * Replaying the first submission key returns the same rejection. A valid
     * request then receives ID 1 and fills using the terms active at acceptance.
     */
    bool instrument_rules_reject_before_order_id_assignment() {
        constexpr auto tick =
                test_support::must_have_value(Price::from_scaled_units(5));
        constexpr auto increment =
                test_support::must_have_value(Quantity::from_scaled_units(5));
        constexpr auto valid_order =
                test_support::must_have_value(OrderRequest::limit(
                        instrument, OrderSide::Buy, quantity(10), price(100)));
        constexpr auto off_tick_order =
                test_support::must_have_value(OrderRequest::limit(
                        instrument, OrderSide::Buy, quantity(10), price(103)));
        constexpr auto off_increment_order = test_support::must_have_value(
                OrderRequest::limit(instrument, OrderSide::Buy, quantity(6), price(100)));
        constexpr auto currency = CurrencyId{1};
        InstrumentTermsCatalog terms;
        InstrumentTermsRevision revision{
                .terms =
                        CommonInstrumentTerms{
                                .instrument_id = instrument,
                                .asset_class = AssetClass::Stock,
                                .pricing_currency_id = currency,
                                .price_scale = test_support::must_have_value(
                                        PriceScale::from_decimal_places(2)),
                                .quantity_unit_id = QuantityUnitId{1},
                                .quantity_decimal_places = 0,
                                .calendars = {},
                                .trading_rules = {InstrumentTradingRules{
                                        .effective_at = start,
                                        .effective_until = std::nullopt,
                                        .tick_size = TickSize::from_increment(tick),
                                        .quantity_increment = increment,
                                }},
                        },
                .family_terms =
                        StockInstrumentTerms{
                                .shares = test_support::must_have_value(
                                        StockTerms::from_share_decimal_places(currency, 0)),
                                .listing_id = ListingId{1},
                                .venue_id = VenueId{1}},
                .version = 1,
                .known_at = start,
                .effective_at = start,
                .effective_until = std::nullopt,
        };
        if (!terms.insert(std::move(revision))) {
            return false;
        }

        constexpr std::array feed{bar_at(start), print_at(start + 1ns, 10, 100)};
        auto execution = policy();
        std::optional<OrderId> accepted_id;
        std::size_t fills = 0;
        bool accepted_ack_visible = false;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && accepted_id &&
                            update->order_id() == accepted_id) {
                            const auto working = context.order(*accepted_id);
                            accepted_ack_visible =
                                    working && working->request() == valid_order;
                        }
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto off_tick = context.submit(key(1), off_tick_order);
                        const auto off_tick_retry = context.submit(key(1), off_tick_order);
                        const auto off_increment =
                                context.submit(key(2), off_increment_order);
                        const auto accepted = context.submit(key(3), valid_order);
                        accepted_id = accepted
                                              ? test_support::must_have_value(accepted).order_id
                                              : std::nullopt;
                        const auto original = accepted_id
                                                      ? context.original_request(*accepted_id)
                                                      : std::nullopt;
                        const auto working =
                                accepted_id ? context.order(*accepted_id) : std::nullopt;
                        valid =
                                valid && !off_tick &&
                                std::get_if<OrderSubmissionError>(&off_tick.error()) != nullptr &&
                                std::get<OrderSubmissionError>(off_tick.error()) == OrderSubmissionError::PriceOffTick &&
                                !off_tick_retry &&
                                std::get_if<OrderSubmissionError>(&off_tick_retry.error()) != nullptr &&
                                std::get<OrderSubmissionError>(off_tick_retry.error()) == OrderSubmissionError::PriceOffTick &&
                                !off_increment &&
                                std::get_if<OrderSubmissionError>(&off_increment.error()) != nullptr &&
                                std::get<OrderSubmissionError>(off_increment.error()) ==
                                        OrderSubmissionError::QuantityOffIncrement &&
                                accepted && test_support::must_have_value(accepted).is_new &&
                                accepted_id == OrderId{1} && original == valid_order && !working;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && accepted_id && fill->order_id() == *accepted_id &&
                                fill->quantity() == quantity(10) &&
                                fill->price() == price(100);
                    }
                },
                0, {}, {}, {}, &terms);
        return replayed && valid && accepted_id == OrderId{1} && fills == 1 &&
               accepted_ack_visible;
    }

    /**
     * @brief Keeps original intent separate from a custom policy's effective
     * adjustment.
     *
     * The policy reduces a ten-unit request to five. The accepted order and
     * fill use five, while the replay context exposes the original ten-unit
     * request. An exact retry returns the prior receipt without rerunning the
     * validation policy.
     */
    bool custom_validation_adjustment_is_auditable_and_idempotent() {
        struct AdjustQuantity {
            mutable std::size_t calls{};

            Result<OrderRequest, OrderValidationError>
            validate(const OrderRequest &request,
                     [[maybe_unused]] const InstrumentTermsRevision *terms,
                     [[maybe_unused]] const MarketTimestamp at) const noexcept {
                ++calls;
                const auto adjusted = request.with_quantity(quantity(5));
                return adjusted ? Result<OrderRequest, OrderValidationError>::success(
                                          *adjusted)
                                : Result<OrderRequest, OrderValidationError>::failure(
                                          OrderValidationError::InvalidEffectiveRequest);
            }
        } validation;
        constexpr auto requested = test_support::must_have_value(OrderRequest::limit(
                instrument, OrderSide::Buy, quantity(10), price(100)));
        constexpr std::array feed{bar_at(start), print_at(start + 1ns, 10, 100)};
        auto execution = policy();
        std::optional<OrderId> id;
        std::size_t fills = 0;
        bool adjusted_request_visible = false;
        bool valid = true;
        const auto replayed = replay_with_execution(
                feed, execution,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (id && update != nullptr && update->order_id() == id) {
                            const auto working = context.order(*id);
                            adjusted_request_visible =
                                    working && working->status() == OrderStatus::Working &&
                                    working->request().quantity() == quantity(5);
                        }
                        return;
                    }
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto accepted = context.submit(key(1), requested);
                        const auto retry = context.submit(key(1), requested);
                        id = accepted ? test_support::must_have_value(accepted).order_id
                                      : std::nullopt;
                        const auto original =
                                id ? context.original_request(*id) : std::nullopt;
                        valid = valid && accepted &&
                                test_support::must_have_value(accepted).is_new && retry &&
                                !test_support::must_have_value(retry).is_new &&
                                test_support::must_have_value(retry).order_id == id &&
                                id == OrderId{1} && !context.order(*id) &&
                                original == requested && validation.calls == 1;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && id && fill->order_id() == *id &&
                                fill->quantity() == quantity(5);
                    }
                },
                0, {}, {}, {}, nullptr, validation);
        return replayed && valid && adjusted_request_visible && id == OrderId{1} && fills == 1 &&
               validation.calls == 1;
    }

} // namespace

int main() try {
    if (!gtd_fill_wins_the_expiry_timestamp_tie()) {
        std::fputs("GTD fill/deadline tie failed\n", stderr);
        return 1;
    }
    if (!gtd_expires_after_the_deadline_attempt()) {
        std::fputs("GTD deadline attempt failed\n", stderr);
        return 1;
    }
    if (!fok_failure_preserves_liquidity_for_ioc()) {
        std::fputs("FOK/IOC liquidity transition failed\n", stderr);
        return 1;
    }
    if (!fok_requires_one_complete_current_attempt()) {
        std::fputs("FOK current-attempt rule failed\n", stderr);
        return 1;
    }
    if (!day_order_uses_calendar_close_inclusive_of_fill()) {
        std::fputs("DAY session-close ordering failed\n", stderr);
        return 1;
    }
    if (!instrument_rules_reject_before_order_id_assignment()) {
        std::fputs("Instrument rule validation failed\n", stderr);
        return 1;
    }
    if (!custom_validation_adjustment_is_auditable_and_idempotent()) {
        std::fputs("Custom validation adjustment failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
