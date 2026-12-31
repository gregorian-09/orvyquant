#include "orvyquant/concepts/headers/concepts.hpp"

// Check the public concepts before including any execution or replay headers.
static_assert(orvyquant::MidpointTickLookup<decltype([](orvyquant::InstrumentId) noexcept {
    return std::optional<orvyquant::TickSize>{};
})>);
static_assert(!orvyquant::MidpointTickLookup<decltype([](orvyquant::InstrumentId) noexcept { return 0; })>);
static_assert(orvyquant::MidpointSizeModel<decltype([](const auto &, const auto &) noexcept {
    return std::optional<orvyquant::Quantity>{};
})>);
static_assert(!orvyquant::MidpointSizeModel<decltype([](const auto &, const auto &) noexcept { return 0; })>);

#include "orvyquant/domain/headers/execution/fresh_standing_quote.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/headers/execution/next_quote_midpoint.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/headers/orders/position_target_registry.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <optional>
#include <print>

struct ThrowingMidpointTickLookup {
    [[nodiscard]] std::optional<orvyquant::TickSize>
    operator()(orvyquant::InstrumentId) const {
        return std::nullopt;
    }
};

struct ThrowingMidpointSizeModel {
    [[nodiscard]] std::optional<orvyquant::Quantity>
    operator()(const std::optional<orvyquant::Quantity> &,
               const std::optional<orvyquant::Quantity> &) const {
        return std::nullopt;
    }
};

static_assert(orvyquant::MidpointTickLookup<ThrowingMidpointTickLookup>);
static_assert(orvyquant::MidpointSizeModel<ThrowingMidpointSizeModel>);
#include <ranges>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;
    using test_support::must_have_value;

    struct NonConstSubscriptionDeclaration {
        StrategySubscriptions subscriptions();
    };

    struct InvalidInputRequirementDeclaration {
        int required_input_capabilities() const;
    };

    struct NonVoidStrategyHandler {
        int operator()(const ReplayEvent &, const ExecutionReplayContext &) const;
    };

    static_assert(!StrategySubscriptionDeclaration<NonConstSubscriptionDeclaration>);
    static_assert(!StrategyInputRequirementDeclaration<InvalidInputRequirementDeclaration>);
    static_assert(!StrategyEventHandler<NonVoidStrategyHandler>);

    constexpr OrderCancelRequestId cancel_request_id(
            const OrderSubmitterId submitter = {}) noexcept {
        return {.sequence = 1, .submitter = submitter};
    }
    constexpr InstrumentId stock{42};
    constexpr InstrumentId other_stock{43};
    constexpr std::array stop_input_capabilities{
            InstrumentReplayCapabilities{
                    .instrument_id = stock,
                    .mask = ReplayDataCapability::TradePrints |
                            ReplayDataCapability::TopOfBookQuotes |
                            ReplayDataCapability::CompletedBars,
            },
    };
    constexpr ReplayInputCapabilities stop_capabilities{std::span{stop_input_capabilities}};
    constexpr MarketTimestamp open_time{9h + 31min};
    constexpr auto close_time = open_time + 1min;
    constexpr auto one = must_have_value(Quantity::from_scaled_units(1));
    constexpr auto price = [](const std::int64_t units) {
        return must_have_value(Price::from_scaled_units(units));
    };
    constexpr OrderSubmissionId close_signal{.sequence = 1, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId open_signal{.sequence = 2, .submitter = OrderSubmitterId{1}};
    constexpr auto buy = must_have_value(OrderRequest::market(stock, OrderSide::Buy, one));

    [[nodiscard]] std::optional<OrderSubmissionError> ordinary_submission_error(
            const RiskSubmissionError &error) noexcept {
        if (const auto *submission = std::get_if<OrderSubmissionError>(&error)) {
            return *submission;
        }
        return std::nullopt;
    }

    struct RiskAdmissionProbe {
        std::size_t *evaluations{};
        bool *snapshot_is_valid{};

        template <typename Snapshot>
        [[nodiscard]] RiskAssessment assess(const RiskCandidate &candidate,
                                            const Snapshot &snapshot) const noexcept {
            ++*evaluations;
            *snapshot_is_valid = *snapshot_is_valid && snapshot.as_of() == open_time;
            const bool visited = snapshot.visit_live_orders(
                    [](const OrderSubmissionId &, const WorkingOrder &) noexcept {});
            *snapshot_is_valid = *snapshot_is_valid && visited;
            const auto *source = std::get_if<OrderSubmissionId>(&candidate.source);
            if (source != nullptr && source->sequence == close_signal.sequence) {
                return RiskAssessment::reject(
                        RiskDiagnostic{.constraint_id = RiskConstraintId{1},
                                       .reason_code = RiskReasonCode{1}});
            }
            return RiskAssessment::reduce_to(
                    must_have_value(Quantity::from_scaled_units(4)),
                    RiskDiagnostic{.constraint_id = RiskConstraintId{1},
                                   .reason_code = RiskReasonCode{2}});
        }
    };

    struct TargetRiskAdmissionProbe {
        const PositionTargetKey *expected_source{};
        Quantity reduced_quantity;
        std::size_t *evaluations{};
        bool *source_is_valid{};

        template <typename Snapshot>
        [[nodiscard]] RiskAssessment assess(const RiskCandidate &candidate,
                                            const Snapshot &snapshot) const noexcept {
            static_cast<void>(snapshot);
            ++*evaluations;
            const auto *source = std::get_if<PositionTargetKey>(&candidate.source);
            *source_is_valid = *source_is_valid && source != nullptr &&
                               *source == *expected_source;
            return RiskAssessment::reduce_to(
                    reduced_quantity,
                    RiskDiagnostic{.constraint_id = RiskConstraintId{1},
                                   .reason_code = RiskReasonCode{2}});
        }
    };

    struct ReservationSnapshotProbe {
        std::span<std::size_t> counts;
        std::span<std::int64_t> units;
        std::size_t *evaluations{};

        [[nodiscard]] RiskAssessment assess(const RiskCandidate &candidate,
                                            const ExecutionRiskSnapshot &snapshot) const noexcept {
            static_cast<void>(candidate);
            std::size_t count = 0;
            std::int64_t total = 0;
            static_cast<void>(snapshot.visit_reservations(
                    [&count, &total](const CapitalReservation &entry) noexcept {
                        ++count;
                        total += entry.amount.scaled_units();
                    }));
            const auto index = *evaluations;
            if (index >= counts.size() || index >= units.size()) {
                return RiskAssessment::reject(
                        RiskDiagnostic{.constraint_id = RiskConstraintId{1},
                                       .reason_code = RiskReasonCode{1}});
            }
            counts[index] = count;
            units[index] = total;
            ++*evaluations;
            return RiskAssessment::allow();
        }
    };

    struct RejectLimitValidation {
        [[nodiscard]] static Result<OrderRequest, OrderValidationError> validate(
                const OrderRequest &request,
                const InstrumentTermsRevision *instrument_terms_revision [[maybe_unused]],
                MarketTimestamp timestamp [[maybe_unused]]) noexcept {
            if (request.type() == OrderType::Limit) {
                return Result<OrderRequest, OrderValidationError>::failure(
                        OrderValidationError::PolicyRejected);
            }
            return Result<OrderRequest, OrderValidationError>::success(request);
        }
    };

    struct SelectLastIntent {
        std::size_t *calls{};

        [[nodiscard]] Result<std::vector<std::size_t>, IntentArbitrationError> resolve(
                const std::span<const RiskCandidate> candidates,
                const std::span<const IntentConflictPair> conflicts) const noexcept {
            ++*calls;
            if (candidates.size() != 2U || conflicts.size() != 1U) {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::failure(
                        IntentArbitrationError::PolicyFailure);
            }
            try {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::success({1U});
            } catch (...) {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::failure(
                        IntentArbitrationError::AllocationFailure);
            }
        }
    };

    constexpr ReplayEvent close_for(InstrumentId instrument, MarketTimestamp end,
                                    std::int64_t closing_price) {
        const auto interval = must_have_value(BarInterval::from_bounds(end - 1min, end));
        const auto value = price(closing_price);
        const auto bar = must_have_value(BarEvent::from_observation(
                instrument, interval, end,
                OhlcBar{.open = value,
                        .high = value,
                        .low = value,
                        .close = value,
                        .volume = {}}));
        return must_have_value(ReplayEvent::from_payload(bar, end));
    }

    constexpr ReplayEvent close(MarketTimestamp end, std::int64_t closing_price) {
        return close_for(stock, end, closing_price);
    }

    constexpr ReplayEvent ranged_bar(const MarketTimestamp end, const std::int64_t high,
                                     const std::int64_t low = 99) {
        const auto interval = must_have_value(BarInterval::from_bounds(end - 1min, end));
        const auto bar = must_have_value(BarEvent::from_observation(
                stock, interval, end,
                OhlcBar{.open = price(100),
                        .high = price(high),
                        .low = price(low),
                        .close = price(100),
                        .volume = {}}));
        return must_have_value(ReplayEvent::from_payload(bar, end));
    }

    constexpr ReplayEvent opening(InstrumentId instrument) {
        return must_have_value(ReplayEvent::from_payload(
                BarOpenEvent{.starts_at = open_time,
                             .price = price(102),
                             .instrument_id = instrument},
                open_time));
    }

    constexpr ReplayEvent opening_at(const MarketTimestamp starts_at, const Price open_price) {
        return must_have_value(ReplayEvent::from_payload(
                BarOpenEvent{.starts_at = starts_at,
                             .price = open_price,
                             .instrument_id = stock},
                starts_at));
    }

    constexpr ReplayEvent quote(const MarketTimestamp timestamp, const std::int64_t bid, const std::int64_t ask,
                                const std::optional<Quantity> bid_size = std::nullopt,
                                const std::optional<Quantity> ask_size = std::nullopt) {
        const auto top = TopOfBook{
                .bid = QuoteSide{.price = price(bid), .displayed_size = bid_size},
                .ask = QuoteSide{.price = price(ask), .displayed_size = ask_size},
        };
        return must_have_value(ReplayEvent::from_payload(
                QuoteEvent{.top_of_book = top,
                           .timestamp = timestamp,
                           .instrument_id = stock},
                timestamp));
    }

    constexpr ReplayEvent incomplete_quote(const MarketTimestamp timestamp) {
        const auto top = TopOfBook{
                .bid = QuoteSide{.price = price(99), .displayed_size = std::nullopt},
                .ask = std::nullopt,
        };
        return must_have_value(ReplayEvent::from_payload(
                QuoteEvent{.top_of_book = top,
                           .timestamp = timestamp,
                           .instrument_id = stock},
                timestamp));
    }

    constexpr ReplayEvent ask_quote(const MarketTimestamp observed_at, const MarketTimestamp available_at,
                                    const std::optional<Quantity> displayed_size) {
        const auto top = TopOfBook{
                .bid = QuoteSide{.price = price(99), .displayed_size = std::nullopt},
                .ask = QuoteSide{.price = price(100), .displayed_size = displayed_size},
        };
        return must_have_value(ReplayEvent::from_payload(
                QuoteEvent{.top_of_book = top,
                           .timestamp = observed_at,
                           .instrument_id = stock},
                available_at));
    }

    constexpr std::array feed{close(open_time, 101), opening(other_stock), opening(stock), close(close_time, 104)};

    enum class Delivery : std::uint8_t { Signal,
                                         OtherOpening,
                                         Opening,
                                         Fill,
                                         Close,
                                         RunEnded };

    template <typename Policy>
    bool replays_same_feed_with(Policy &&policy, const bool expect_fill) {
        std::optional<OrderId> early;
        std::optional<OrderId> late;
        std::vector<OrderId> run_ended;
        bool valid = true;
        std::vector<Delivery> deliveries;
        const auto replayed = replay_with_execution(feed, std::forward<Policy>(policy), [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                valid = valid && context.now() == event.available_at();
                if (const auto* bar = std::get_if<BarEvent>(&event.payload())) {
                    if (bar->bar().close.scaled_units() == 101) {
                        deliveries.push_back(Delivery::Signal);
                        const auto accepted = context.submit(close_signal, buy);
                        const auto retry = context.submit(close_signal, buy);
                        valid = valid && accepted && must_have_value(accepted).is_new && retry &&
                                !must_have_value(retry).is_new && must_have_value(retry).order_id == must_have_value(accepted).order_id;
                        if (accepted) {
                            early = must_have_value(accepted).order_id;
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
                        late = must_have_value(accepted).order_id;
                    }
                    valid = valid && accepted && must_have_value(accepted).is_new && late && late != early;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    deliveries.push_back(Delivery::Fill);
                    valid = valid && early && fill->order_id() == *early &&
                            fill->price().scaled_units() == 102 && fill->executed_at() == open_time &&
                            fill->quantity().scaled_units() == 1;
                } else if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                    const auto timing = context.report_delivery_timing();
                    if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    deliveries.push_back(Delivery::RunEnded);
                    valid = valid && update->status() == OrderStatus::Expired &&
                            update->closure_reason() == OrderClosureReason::RunEnded &&
                            update->effective_at() == close_time && update->open_quantity().scaled_units() == 0;
                    if (update->order_id()) {
                        run_ended.push_back(*update->order_id());
                        valid = valid && ((early && *update->order_id() == *early) ||
                                          (late && *update->order_id() == *late));
                    } else {
                        valid = false;
                    }
                } else {
                    valid = false;
                } }, 1);
        auto expected = expect_fill
                                ? std::vector{Delivery::Signal, Delivery::OtherOpening, Delivery::Fill,
                                              Delivery::Opening, Delivery::Close, Delivery::RunEnded}
                                : std::vector{Delivery::Signal, Delivery::OtherOpening, Delivery::Opening,
                                              Delivery::Close, Delivery::RunEnded, Delivery::RunEnded};
        const auto expected_orders = expect_fill
                                             ? std::vector{late.value_or(OrderId{})}
                                             : std::vector{early.value_or(OrderId{}), late.value_or(OrderId{})};
        return valid && replayed && deliveries == expected && run_ended == expected_orders;
    }

    bool custom_policy_can_leave_orders_pending() {
        std::size_t opening_calls = 0;
        bool valid = true;
        const auto hold = [&](const ReplayEvent &event, const WorkingOrder &order,
                              const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff,
                              const ExecutionId execution) -> std::optional<Fill> {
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
        constexpr auto historical_fill = must_have_value(Fill::from_execution(
                ExecutionId{1}, OrderId{27}, stock, OrderSide::Buy, price(104), one,
                historical_time));
        constexpr std::array input{
                close(open_time, 101),
                opening(stock),
                must_have_value(ReplayEvent::from_payload(historical_fill,
                                                          historical_time)),
                close(close_time, 104),
        };
        std::size_t reads = 0;
        std::size_t reports = 0;
        bool valid = true;
        const auto rows = input | std::views::transform([&](const ReplayEvent &event) -> const ReplayEvent & {
                              ++reads;
                              return event; // NOLINT(bugprone-return-const-ref-from-parameter): this view refers to stable array elements.
                          });
        const auto replayed = replay_with_execution(rows, next_bar_open_fill,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            const auto receipt = context.submit(close_signal, buy);
                                                            valid = valid && receipt && must_have_value(receipt).order_id.has_value();
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            ++reports;
                                                            valid = valid && fill->execution_id() == historical_fill.execution_id() &&
                                                                    fill->order_id() != historical_fill.order_id() &&
                                                                    fill->price().scaled_units() == 102;
                                                        }
                                                    });
        const auto *error = replayed ? nullptr : std::get_if<ExecutionReplayFailure>(&replayed.error());
        return valid && reads == 3 && reports == 1 && error != nullptr &&
               *error == ExecutionReplayFailure::HistoricalFill;
    }

    bool rejects_a_fill_that_violates_the_limit() {
        constexpr std::array input{close(open_time, 101), opening(stock), close(close_time, 104)};
        std::size_t reads = 0;
        std::size_t delivered = 0;
        bool accepted = false;
        const auto rows = input | std::views::transform([&](const ReplayEvent &event) -> const ReplayEvent & {
                              ++reads;
                              return event; // NOLINT(bugprone-return-const-ref-from-parameter): this view refers to stable array elements.
                          });
        const auto outside_limit = [](const ReplayEvent &event, const WorkingOrder &order, MarketTimestamp,
                                      OrderAcceptanceCutoff, ExecutionId execution) {
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        price(102), one, event.available_at());
        };
        const auto replayed = replay_with_execution(rows, outside_limit,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (!std::holds_alternative<BarEvent>(event.payload())) {
                                                            return;
                                                        }
                                                        ++delivered;
                                                        constexpr auto limit = must_have_value(
                                                                OrderRequest::limit(stock, OrderSide::Buy,
                                                                                    one, price(101)));
                                                        const auto receipt = context.submit(close_signal, limit);
                                                        accepted = receipt && must_have_value(receipt).order_id.has_value();
                                                    });
        return accepted && !replayed && reads == 2 && delivered == 1 &&
               std::get_if<ExecutionReplayFailure>(&replayed.error()) != nullptr &&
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
        const auto ask_policy = [&](const ReplayEvent &event, const WorkingOrder &order,
                                    const MarketTimestamp accepted_at, OrderAcceptanceCutoff,
                                    const ExecutionId execution) -> std::optional<Fill> {
            const auto *observed = std::get_if<QuoteEvent>(&event.payload());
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
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (const auto *bar = std::get_if<BarEvent>(&event.payload())) {
                                                            const auto receipt = context.submit(close_signal, buy);
                                                            valid = valid && bar->bar().close.scaled_units() == 101 && receipt &&
                                                                    must_have_value(receipt).is_new && must_have_value(receipt).order_id;
                                                            if (receipt) {
                                                                order_id = must_have_value(receipt).order_id;
                                                            }
                                                            return;
                                                        }
                                                        if (const auto *observed = std::get_if<QuoteEvent>(&event.payload())) {
                                                            strategy_crossed += observed->top_of_book.spread_state() == SpreadState::Crossed;
                                                            strategy_locked += observed->top_of_book.spread_state() == SpreadState::Locked;
                                                            strategy_incomplete += observed->top_of_book.spread_state() == SpreadState::Incomplete;
                                                            const auto order = order_id ? context.order(*order_id) : std::nullopt;
                                                            valid = valid && order && order->status() == (observed->timestamp == valid_at ? OrderStatus::Filled : OrderStatus::Working);
                                                            return;
                                                        }
                                                        if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            ++fills;
                                                            valid = valid && order_id && fill->order_id() == *order_id &&
                                                                    fill->price().scaled_units() == 100 && fill->executed_at() == valid_at;
                                                            return;
                                                        }
                                                        if (std::holds_alternative<OrderUpdate>(event.payload())) {
                                                            const auto timing = context.report_delivery_timing();
                                                            if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                                                                return;
                                                            }
                                                            valid = false;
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
        const auto policy = [&](const ReplayEvent &, const WorkingOrder &, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++policy_calls;
            return std::nullopt;
        };
        const auto replayed = replay_with_execution(
                input, policy,
                [&](const ReplayEvent &, const ExecutionReplayContext &) { ++strategy_calls; },
                0, QuoteQualityPolicy{
                           .invalid_quote_action = QuoteQualityAction::StopReplay,
                           .maximum_quote_age = std::nullopt,
                   });
        const auto *diagnostic = replayed ? nullptr : std::get_if<QuoteQualityDiagnostic>(&replayed.error());
        return diagnostic != nullptr && diagnostic->instrument_id == stock && diagnostic->observed_at == crossed_at &&
               diagnostic->available_at == crossed_at && diagnostic->spread_state == SpreadState::Crossed &&
               diagnostic->issue == QuoteQualityIssue::Crossed &&
               diagnostic->bid && diagnostic->bid->scaled_units() == 101 &&
               diagnostic->ask && diagnostic->ask->scaled_units() == 100 &&
               diagnostic->action == QuoteQualityAction::StopReplay &&
               policy_calls == 0 && strategy_calls == 0;
    }

    /** @brief Risk rejection keeps its diagnostics and consumes no submission ID. */
    bool hard_risk_rejection_is_synchronous_and_does_not_reserve_an_id() {
        constexpr std::array input{close(open_time, 101)};
        std::size_t evaluations = 0;
        bool snapshot_is_valid = true;
        const HardRiskGate gate{RiskAdmissionProbe{.evaluations = &evaluations,
                                                   .snapshot_is_valid = &snapshot_is_valid}};
        constexpr OrderSubmissionId second_signal{.sequence = 2,
                                                  .submitter = OrderSubmitterId{1}};
        const auto ten = must_have_value(Quantity::from_scaled_units(10));
        const auto larger_buy = must_have_value(OrderRequest::market(stock, OrderSide::Buy, ten));
        bool rejected_with_diagnostic = false;
        bool reduced_with_first_id = false;
        bool retry_retains_reduction = false;
        bool retry_shares_diagnostics = false;
        bool reduced_order_visible_on_ack = false;
        const RiskDiagnostic *first_diagnostic = nullptr;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Acknowledgement &&
                            update->order_id() == OrderId{1}) {
                            const auto visible = context.order(OrderId{1});
                            reduced_order_visible_on_ack =
                                    visible &&
                                    visible->request().quantity().scaled_units() == 4;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto rejected = context.submit(close_signal, buy);
                    if (!rejected) {
                        const auto *decision = std::get_if<RiskGateDecision>(&rejected.error());
                        rejected_with_diagnostic = decision != nullptr &&
                                                   decision->disposition == RiskGateDisposition::Rejected &&
                                                   decision->diagnostics.size() == 1;
                    }
                    const auto absent = context.order(OrderId{1});
                    const auto accepted = context.submit(second_signal, larger_buy);
                    const auto order = accepted && accepted.value().order_id
                                               ? context.order(*accepted.value().order_id)
                                               : std::nullopt;
                    reduced_with_first_id = !absent && accepted && accepted.value().is_new &&
                                            accepted.value().order_id == OrderId{1} && !order &&
                                            accepted.value().decision.disposition ==
                                                    RiskGateDisposition::Reduced;
                    if (accepted) {
                        first_diagnostic = accepted.value().decision.diagnostics.view().data();
                    }
                    const auto retry = context.submit(second_signal, larger_buy);
                    retry_retains_reduction = retry && !retry.value().is_new &&
                                              retry.value().order_id == OrderId{1} &&
                                              retry.value().decision.disposition ==
                                                      RiskGateDisposition::Reduced &&
                                              retry.value().decision.diagnostics.size() == 1;
                    retry_shares_diagnostics = retry && first_diagnostic != nullptr &&
                                               retry.value().decision.diagnostics.view().data() ==
                                                       first_diagnostic;
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && rejected_with_diagnostic && reduced_with_first_id &&
               retry_retains_reduction && retry_shares_diagnostics &&
               reduced_order_visible_on_ack && evaluations == 2 && snapshot_is_valid;
    }

    /** @brief Target children use normal admission, stable retries, and target-scoped risk provenance. */
    bool target_candidate_reaches_order_admission_and_execution() {
        constexpr std::array input{close(open_time, 101), opening(stock)};
        constexpr auto target_owner = must_have_value(TargetOwner::account(AccountId{7}));
        constexpr auto target_key = must_have_value(
                PositionTargetKey::make(IntentProducerId{3}, target_owner, PositionTargetId{11}));
        constexpr auto revision = must_have_value(IntentRevision::from_value(2));
        constexpr auto target_times = must_have_value(TargetIntentTiming::make(
                IntentTimes{.known_at = open_time, .effective_at = open_time}));
        constexpr auto two = must_have_value(Quantity::from_scaled_units(2));
        constexpr auto four = must_have_value(Quantity::from_scaled_units(4));
        constexpr auto desired = must_have_value(PositionTarget::make(stock, PositionSide::Long, four));
        constexpr PositionTargetIntent intent{target_key, revision, target_times, desired};
        constexpr auto profile = must_have_value(ExecutionProfileId::from_value(12));
        constexpr auto other_profile = must_have_value(ExecutionProfileId::from_value(13));
        constexpr auto order_template = must_have_value(
                MarketTargetOrderTemplate::make(OrderValidity::good_till_canceled(), profile));
        constexpr auto alternate_template = must_have_value(
                MarketTargetOrderTemplate::make(OrderValidity::good_till_canceled(), other_profile));
        constexpr OrderSubmissionId child_key{.sequence = 1, .submitter = OrderSubmitterId{9}};
        constexpr OrderSubmissionId alternate_child_key{.sequence = 2, .submitter = OrderSubmitterId{9}};

        PositionTargetRegistry registry;
        Position flat_position{stock};
        std::size_t risk_evaluations = 0;
        bool target_source_seen = true;
        const HardRiskGate gate{TargetRiskAdmissionProbe{.expected_source = &target_key,
                                                        .reduced_quantity = two,
                                                        .evaluations = &risk_evaluations,
                                                        .source_is_valid = &target_source_seen}};
        std::optional<OrderId> accepted_order;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto recorded = registry.submit(intent);
                        const auto active = registry.active_target(target_key, context.now());
                        valid = valid && recorded && active.has_value();
                        if (!recorded || !active) {
                            return;
                        }
                        const auto delta = reconcile_quantity_target(active->target, flat_position, {});
                        valid = valid && delta && delta.value().has_value();
                        if (!delta || !delta.value()) {
                            return;
                        }
                        const auto candidate_result = create_target_order_candidate(
                                order_template, *active, *delta.value());
                        valid = valid && candidate_result;
                        if (!candidate_result) {
                            return;
                        }
                        const auto &candidate = candidate_result.value();
                        const auto mismatch = context.submit_target_candidate(
                                candidate, other_profile, child_key);
                        valid = valid && !mismatch &&
                                std::get_if<TargetOrderAdmissionFailure>(&mismatch.error()) != nullptr &&
                                std::get<TargetOrderAdmissionFailure>(mismatch.error()) ==
                                        TargetOrderAdmissionFailure::ExecutionProfileMismatch;
                        const auto first = context.submit_target_candidate(candidate, profile, child_key);
                        constexpr auto other_target_key = must_have_value(
                                PositionTargetKey::make(IntentProducerId{3}, target_owner,
                                                        PositionTargetId{12}));
                        const auto other_target_candidate = TargetOrderCandidate::make(
                                candidate.request(), profile, other_target_key, revision);
                        const auto wrong_target_retry = other_target_candidate
                                                                ? context.submit_target_candidate(
                                                                          other_target_candidate.value(), profile,
                                                                          child_key)
                                                                : Result<TargetOrderAdmissionReceipt,
                                                                         TargetOrderAdmissionError>::failure(
                                                                          TargetOrderAdmissionFailure::InvalidTargetIdentity);
                        const auto alternate_candidate = create_target_order_candidate(
                                alternate_template, *active, *delta.value());
                        const auto alternate = alternate_candidate
                                                       ? context.submit_target_candidate(
                                                                 alternate_candidate.value(), other_profile,
                                                                 alternate_child_key)
                                                       : Result<TargetOrderAdmissionReceipt,
                                                                TargetOrderAdmissionError>::failure(
                                                                 TargetOrderAdmissionFailure::InvalidTargetIdentity);
                        const auto retry = context.submit_target_candidate(candidate, profile, child_key);
                        valid = valid && first && retry && first.value().admission.is_new &&
                                !retry.value().admission.is_new &&
                                first.value().child_link && retry.value().child_link &&
                                candidate.request().quantity() == four &&
                                first.value().child_link->candidate().request().quantity() == two &&
                                retry.value().child_link->candidate().request().quantity() == two &&
                                other_target_candidate && !wrong_target_retry &&
                                std::get_if<TargetOrderAdmissionFailure>(
                                        &wrong_target_retry.error()) != nullptr &&
                                std::get<TargetOrderAdmissionFailure>(wrong_target_retry.error()) ==
                                        TargetOrderAdmissionFailure::ChildSubmissionIdentityConflict &&
                                alternate_candidate && !alternate &&
                                std::get_if<TargetOrderAdmissionFailure>(&alternate.error()) != nullptr &&
                                std::get<TargetOrderAdmissionFailure>(alternate.error()) ==
                                        TargetOrderAdmissionFailure::ExecutionProfileMismatch &&
                                first.value().admission.order_id == retry.value().admission.order_id &&
                                first.value().child_link->candidate().target_key() == target_key &&
                                first.value().child_link->candidate().revision() == revision &&
                                first.value().child_link->submission_id() == child_key;
                        if (first) {
                            accepted_order = first.value().admission.order_id;
                        }
                        return;
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && accepted_order && fill->order_id() == *accepted_order &&
                                fill->quantity() == two && fill->price().scaled_units() == 102;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && valid && accepted_order == OrderId{1} && fills == 1U &&
               risk_evaluations == 1U && target_source_seen;
    }

    /** @brief Admission reserves atomically, retries do not duplicate it, and fills release it. */
    bool reserved_submission_tracks_fill_lifecycle() {
        constexpr std::array input{close(open_time, 101), opening(stock)};
        std::array<std::size_t, 4> reserve_counts{};
        std::array<std::int64_t, 4> reserve_units{};
        std::size_t evaluations = 0;
        const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                         .units = reserve_units,
                                                         .evaluations = &evaluations}};
        constexpr OrderSubmissionId second_signal{.sequence = 2,
                                                  .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId third_signal{.sequence = 3,
                                                 .submitter = OrderSubmitterId{1}};
        const auto usd = CurrencyId{1};
        const auto reserve = must_have_value(Money::from_scaled_units(usd, 5'000, 2));
        const auto invalid_reserve = must_have_value(Money::from_scaled_units(usd, -1, 2));
        bool validation_rolled_back = false;
        bool first_id_preserved = false;
        bool second_order_accepted = false;
        bool post_fill_reserve_released = false;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const std::array invalid{invalid_reserve};
                        const auto rejected = context.submit_reserved(close_signal, buy, invalid);
                        const auto *reservation_error = rejected
                                                                ? nullptr
                                                                : std::get_if<CapitalReservationError>(&rejected.error());
                        validation_rolled_back = reservation_error != nullptr &&
                                                 *reservation_error == CapitalReservationError::NegativeAmount;
                        const std::array reserves{reserve};
                        const auto accepted = context.submit_reserved(close_signal, buy, reserves);
                        first_id_preserved = accepted && accepted.value().is_new &&
                                             accepted.value().order_id == OrderId{1};
                        const auto retry = context.submit_reserved(close_signal, buy, reserves);
                        first_id_preserved = first_id_preserved && retry &&
                                             !retry.value().is_new &&
                                             retry.value().order_id == OrderId{1};
                        const auto second = context.submit(second_signal, buy);
                        second_order_accepted = second && second.value().is_new &&
                                                second.value().order_id == OrderId{2};
                    } else if (std::holds_alternative<BarOpenEvent>(event.payload())) {
                        const auto third = context.submit(third_signal, buy);
                        post_fill_reserve_released = third && third.value().is_new &&
                                                     third.value().order_id == OrderId{3};
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && validation_rolled_back && first_id_preserved &&
               second_order_accepted && post_fill_reserve_released && evaluations == 4 &&
               reserve_counts == std::array<std::size_t, 4>{0, 0, 1, 0} &&
               reserve_units == std::array<std::int64_t, 4>{0, 0, 5'000, 0};
    }

    /** @brief Partial fill reserves shrink before the next admission sees buying power. */
    bool partial_fill_reservation_updates_are_visible_and_configurable() {
        constexpr auto fill_time = open_time + 1ns;
        constexpr std::array input{close(open_time, 101), quote(fill_time, 100, 101)};
        constexpr auto ten = must_have_value(Quantity::from_scaled_units(10));
        constexpr auto five = must_have_value(Quantity::from_scaled_units(5));
        constexpr auto ten_share_buy = must_have_value(OrderRequest::market(stock, OrderSide::Buy, ten));
        constexpr OrderSubmissionId observer_key{.sequence = 44, .submitter = OrderSubmitterId{1}};
        const auto reserve = must_have_value(Money::from_scaled_units(CurrencyId{1}, 6'000, 2));
        const std::array reserve_amounts{reserve};
        const auto run = [&](const CapitalReservationRemainderPolicy remainder_policy,
                             const std::int64_t expected_reserve) {
            std::array<std::size_t, 2> reserve_counts{};
            std::array<std::int64_t, 2> reserve_units{};
            std::size_t evaluations = 0;
            const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                             .units = reserve_units,
                                                             .evaluations = &evaluations}};
            bool order_was_partial = false;
            bool observer_was_accepted = false;
            bool emitted_partial_fill = false;
            const auto partial_policy = [&](const ReplayEvent &event, const WorkingOrder &order,
                                            MarketTimestamp, OrderAcceptanceCutoff,
                                            const ExecutionId execution) -> std::optional<Fill> {
                if (!std::holds_alternative<QuoteEvent>(event.payload()) ||
                    emitted_partial_fill) {
                    return std::nullopt;
                }
                emitted_partial_fill = true;
                return must_have_value(Fill::from_execution(
                        execution, order.id(), stock, OrderSide::Buy, price(101), five,
                        event.available_at()));
            };
            const auto replayed = replay_with_execution(
                    input, partial_policy,
                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                        if (std::holds_alternative<BarEvent>(event.payload())) {
                            const auto accepted = context.submit_reserved(
                                    close_signal, ten_share_buy, reserve_amounts, remainder_policy);
                            observer_was_accepted = accepted && accepted.value().is_new &&
                                                    accepted.value().order_id == OrderId{1};
                        } else if (std::holds_alternative<Fill>(event.payload())) {
                            const auto order = context.order(OrderId{1});
                            order_was_partial = order &&
                                                order->status() == OrderStatus::PartiallyFilled &&
                                                order->open_quantity() == five;
                            const auto observer = context.submit(observer_key, buy);
                            observer_was_accepted = observer_was_accepted && observer &&
                                                    observer.value().is_new;
                        }
                    },
                    0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
            return replayed && order_was_partial && observer_was_accepted &&
                   evaluations == 2U && reserve_counts == std::array<std::size_t, 2>{0U, 1U} &&
                   reserve_units == std::array<std::int64_t, 2>{0, expected_reserve};
        };
        return run(CapitalReservationRemainderPolicy::ProportionalToOpenQuantity, 3'000) &&
               run(CapitalReservationRemainderPolicy::RetainUntilTerminal, 6'000);
    }
    /** @brief Cancellation releases its reservation atomically before the next submission. */
    bool cancellation_effectiveness_releases_reservation() {
        constexpr auto quote_time = open_time + 1ns;
        constexpr std::array input{close(open_time, 101), quote(quote_time, 100, 101)};
        std::array<std::size_t, 4> reserve_counts{};
        std::array<std::int64_t, 4> reserve_units{};
        std::size_t evaluations = 0;
        const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                         .units = reserve_units,
                                                         .evaluations = &evaluations}};
        constexpr OrderSubmissionId second_signal{.sequence = 2,
                                                  .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId third_signal{.sequence = 3,
                                                 .submitter = OrderSubmitterId{1}};
        const auto reserve = must_have_value(
                Money::from_scaled_units(CurrencyId{1}, 2'500, 2));
        const std::array reserves{reserve};
        std::optional<OrderId> reserved_order;
        bool accepted = false;
        bool cancel_requested = false;
        bool visible_before_cancel = false;
        bool released_after_cancel = false;
        const auto no_fill = [](const ReplayEvent &, const WorkingOrder &, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) noexcept
                -> std::optional<Fill> { return std::nullopt; };
        const auto replayed = replay_with_execution(
                input, no_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto result = context.submit_reserved(close_signal, buy, reserves);
                        reserved_order = result ? result.value().order_id : std::nullopt;
                        accepted = result && result.value().is_new && reserved_order;
                        const auto second = context.submit(second_signal, buy);
                        visible_before_cancel = second && reserve_counts.at(1) == 1 &&
                                                reserve_units.at(1) == 2'500;
                        const auto cancellation = reserved_order
                                                          ? context.cancel(cancel_request_id(), *reserved_order)
                                                          : Result<OrderCancelReceipt, OrderCancelError>::failure(
                                                                    OrderCancelError::UnknownOrder);
                        cancel_requested = cancellation && cancellation.value().is_new;
                        const auto third = context.submit(third_signal, buy);
                        released_after_cancel = third && reserve_counts.at(2) == 0 &&
                                                reserve_units.at(2) == 0;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && accepted && cancel_requested && visible_before_cancel &&
               released_after_cancel && evaluations == 3 &&
               reserve_counts == std::array<std::size_t, 4>{0, 1, 0, 0} &&
               reserve_units == std::array<std::int64_t, 4>{0, 2'500, 0, 0};
    }

    /** @brief Failed replacement reserve rolls back its admission; retry transfers the reserve. */
    bool replacement_reservation_failure_rolls_back() {
        constexpr std::array input{close(open_time, 101)};
        std::array<std::size_t, 4> reserve_counts{};
        std::array<std::int64_t, 4> reserve_units{};
        std::size_t evaluations = 0;
        const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                         .units = reserve_units,
                                                         .evaluations = &evaluations}};
        constexpr OrderSubmissionId replacement_signal{.sequence = 2,
                                                       .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId observer_signal{.sequence = 3,
                                                    .submitter = OrderSubmitterId{1}};
        const auto old_reserve = must_have_value(
                Money::from_scaled_units(CurrencyId{1}, 2'500, 2));
        const auto new_reserve = must_have_value(
                Money::from_scaled_units(CurrencyId{1}, 5'000, 2));
        const auto invalid_reserve = must_have_value(
                Money::from_scaled_units(CurrencyId{1}, -1, 2));
        const std::array old_amounts{old_reserve};
        const std::array invalid_amounts{invalid_reserve};
        const std::array new_amounts{new_reserve};
        bool original_admitted = false;
        bool replacement_rolled_back = false;
        bool replacement_retried = false;
        bool reservation_transferred = false;
        bool old_cancel_report_visible = false;
        bool replacement_ack_visible = false;
        std::optional<OrderId> original_order_id;
        std::optional<OrderId> replacement_order_id;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && update->order_id() == original_order_id &&
                            timing->kind == OrderReportKind::OrderState &&
                            update->status() == OrderStatus::Canceled) {
                            const auto visible = context.order(*original_order_id);
                            old_cancel_report_visible = visible &&
                                                        visible->status() == OrderStatus::Canceled;
                        } else if (timing && update->order_id() == replacement_order_id &&
                                   timing->kind == OrderReportKind::Acknowledgement) {
                            const auto visible = context.order(*replacement_order_id);
                            replacement_ack_visible = visible &&
                                                      visible->status() == OrderStatus::Working;
                        }
                        return;
                    }
                    if (const auto *cancel = std::get_if<OrderCancelReport>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Cancellation &&
                            original_order_id && cancel->order_id() == *original_order_id) {
                            const auto visible = context.order(*original_order_id);
                            old_cancel_report_visible = visible &&
                                                        visible->status() == OrderStatus::Canceled;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto original = context.submit_reserved(close_signal, buy, old_amounts);
                    const auto old_id = original ? original.value().order_id : std::nullopt;
                    original_order_id = old_id;
                    original_admitted = original && original.value().is_new &&
                                        old_id == OrderId{1};
                    if (!old_id) {
                        return;
                    }
                    const auto failed = context.replace_reserved(
                            cancel_request_id(OrderSubmitterId{1}), replacement_signal,
                            *old_id, buy, invalid_amounts);
                    const auto old_after_failure = context.order(*old_id);
                    const auto *reserve_error = failed
                                                        ? nullptr
                                                        : std::get_if<CapitalReservationError>(&failed.error());
                    replacement_rolled_back = reserve_error != nullptr &&
                                              *reserve_error == CapitalReservationError::NegativeAmount &&
                                              !old_after_failure;
                    const auto cancel_retry = context.cancel(
                            cancel_request_id(OrderSubmitterId{1}), *old_id);
                    replacement_rolled_back = replacement_rolled_back && cancel_retry &&
                                              !cancel_retry.value().is_new &&
                                              cancel_retry.value().result == OrderCancelResult::Canceled;

                    const auto replaced = context.replace_reserved(
                            cancel_request_id(OrderSubmitterId{1}), replacement_signal,
                            *old_id, buy, new_amounts);
                    replacement_retried = replaced && replaced.value().replacement &&
                                          replaced.value().replacement->is_new &&
                                          replaced.value().replacement->order_id == OrderId{2} &&
                                          !replaced.value().cancellation.is_new;
                    if (replacement_retried) {
                        replacement_order_id = replaced.value().replacement->order_id;
                    }
                    const auto observer = context.submit(observer_signal, buy);
                    reservation_transferred = observer &&
                                              reserve_counts.at(3) == 1 && reserve_units.at(3) == 5'000 &&
                                              replacement_order_id == OrderId{2};
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && original_admitted && replacement_rolled_back &&
               replacement_retried && reservation_transferred && old_cancel_report_visible &&
               replacement_ack_visible && evaluations == 4 &&
               reserve_counts == std::array<std::size_t, 4>{0, 0, 0, 1} &&
               reserve_units == std::array<std::int64_t, 4>{0, 0, 0, 5'000};
    }

    /** @brief Expiration releases a held reserve before the event at the cutoff is observed. */
    bool expiry_releases_order_reservation() {
        constexpr auto expires_at = open_time + 2ns;
        constexpr std::array input{close(open_time, 101),
                                   quote(open_time + 1ns, 100, 101),
                                   quote(expires_at, 100, 101)};
        std::array<std::size_t, 4> reserve_counts{};
        std::array<std::int64_t, 4> reserve_units{};
        std::size_t evaluations = 0;
        const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                         .units = reserve_units,
                                                         .evaluations = &evaluations}};
        constexpr OrderSubmissionId second_signal{.sequence = 2,
                                                  .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId third_signal{.sequence = 3,
                                                 .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId fourth_signal{.sequence = 4,
                                                  .submitter = OrderSubmitterId{1}};
        const auto reserve = must_have_value(
                Money::from_scaled_units(CurrencyId{1}, 3'500, 2));
        const std::array reserves{reserve};
        const auto expiring_request = must_have_value(OrderRequest::market(
                stock, OrderSide::Buy, one, OrderValidity::good_till_date(expires_at)));
        std::optional<OrderId> expiring_order;
        bool held_before_cutoff = false;
        bool released_at_cutoff = false;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto admitted = context.submit_reserved(
                                close_signal, expiring_request, reserves);
                        expiring_order = admitted ? admitted.value().order_id : std::nullopt;
                        const auto second = context.submit(second_signal, buy);
                        held_before_cutoff = admitted && second && reserve_counts.at(1) == 1 &&
                                             reserve_units.at(1) == 3'500;
                    } else if (const auto *quote_event =
                                       std::get_if<QuoteEvent>(&event.payload())) {
                        if (quote_event->timestamp < expires_at) {
                            const auto third = context.submit(third_signal, buy);
                            held_before_cutoff = held_before_cutoff && third &&
                                                 reserve_counts.at(2) == 1 &&
                                                 reserve_units.at(2) == 3'500;
                        }
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update && update->order_id() == expiring_order &&
                               update->status() == OrderStatus::Expired) {
                        const auto fourth = context.submit(fourth_signal, buy);
                        released_at_cutoff = fourth && reserve_counts.at(3) == 0 &&
                                             reserve_units.at(3) == 0;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && held_before_cutoff && released_at_cutoff && evaluations == 4 &&
               reserve_counts == std::array<std::size_t, 4>{0, 1, 1, 0} &&
               reserve_units == std::array<std::int64_t, 4>{0, 3'500, 3'500, 0};
    }

    bool explicit_allow_mode_passes_locked_quotes_to_execution_policy() {
        constexpr auto locked_at = open_time + 1ns;
        constexpr std::array input{close(open_time, 101), quote(locked_at, 100, 100)};
        std::optional<OrderId> order_id;
        std::size_t calls = 0;
        bool valid = true;
        const auto policy = [&](const ReplayEvent &event, const WorkingOrder &order,
                                MarketTimestamp, OrderAcceptanceCutoff, ExecutionId execution)
                -> std::optional<Fill> {
            const auto *observed = std::get_if<QuoteEvent>(&event.payload());
            if (!observed) {
                return std::nullopt;
            }
            ++calls;
            valid = valid && observed->top_of_book.spread_state() == SpreadState::Locked;
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        observed->top_of_book.ask->price, order.open_quantity(),
                                        event.available_at());
        };
        const auto replayed = replay_with_execution(input, policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    if (receipt) {
                        order_id = must_have_value(receipt).order_id;
                    }
                    valid = valid && receipt && must_have_value(receipt).is_new && order_id;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    valid = valid && order_id && fill->order_id() == *order_id &&
                            fill->price().scaled_units() == 100 && fill->executed_at() == locked_at;
                } }, 0, QuoteQualityPolicy{
                                                                                                                                                        .invalid_quote_action = QuoteQualityAction::AllowForExecution,
                                                                                                                                                        .maximum_quote_age = std::nullopt,
                                                                                                                                                });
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
                                                        [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                            if (std::holds_alternative<BarEvent>(event.payload())) {
                                                                const auto receipt = context.submit(close_signal, buy);
                                                                valid = valid && receipt && must_have_value(receipt).is_new && must_have_value(receipt).order_id;
                                                                if (receipt) {
                                                                    order_id = must_have_value(receipt).order_id;
                                                                }
                                                            } else if (const auto *quote = std::get_if<QuoteEvent>(&event.payload())) {
                                                                const auto order = order_id ? context.order(*order_id) : std::nullopt;
                                                                valid = valid && order && order->status() == (expect_fill ? OrderStatus::Filled : OrderStatus::Working) &&
                                                                        quote->top_of_book.ask &&
                                                                        quote->top_of_book.ask->displayed_size.has_value() == size.has_value() &&
                                                                        (!size || quote->top_of_book.ask->displayed_size->scaled_units() ==
                                                                                          size->scaled_units());
                                                            } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                                ++fills;
                                                                valid = valid && order_id && fill->order_id() == *order_id &&
                                                                        fill->price().scaled_units() == 100 &&
                                                                        fill->quantity().scaled_units() == 1;
                                                            }
                                                        });
            return replayed && valid && fills == (expect_fill ? 1U : 0U);
        };
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): fixed-underlying enums may hold invalid values for validation tests.
        const auto invalid_rule = static_cast<UnknownQuoteSizeRule>(255);
        return !NextQuoteAtTouchPolicy::create(invalid_rule) &&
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
        const auto replayed = replay_with_execution(input, *policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, buy);
                    if (receipt) {
                        order_id = must_have_value(receipt).order_id;
                    }
                } else if (std::holds_alternative<QuoteEvent>(event.payload()) && order_id) {
                    const auto order = context.order(*order_id);
                    working = order && order->status() == OrderStatus::Working;
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fills;
                } }, 0, QuoteQualityPolicy{.maximum_quote_age = 1ns});
        return replayed && working && fills == 0;
    }

    bool stale_quote_stops_with_a_distinct_diagnostic() {
        constexpr auto observed_at = open_time + 1ns;
        constexpr auto available_at = open_time + 3ns;
        constexpr std::array input{ask_quote(observed_at, available_at, std::nullopt)};
        std::size_t policy_calls = 0;
        std::size_t strategy_calls = 0;
        const auto policy = [&](const ReplayEvent &, const WorkingOrder &, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++policy_calls;
            return std::nullopt;
        };
        const auto replayed = replay_with_execution(input, policy, [&](const ReplayEvent &, const ExecutionReplayContext &) { ++strategy_calls; }, 0, QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::StopReplay, .maximum_quote_age = 1ns});
        const auto *diagnostic = replayed ? nullptr : std::get_if<QuoteQualityDiagnostic>(&replayed.error());
        return diagnostic != nullptr && diagnostic->issue == QuoteQualityIssue::Stale &&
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
        const auto boundary = replay_with_execution(input, *policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    static_cast<void>(context.submit(close_signal, buy));
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fills;
                } }, 0, QuoteQualityPolicy{.maximum_quote_age = 2ns});
        if (!boundary || fills != 1) {
            return false;
        }

        std::size_t custom_calls = 0;
        const auto custom = [&](const ReplayEvent &, const WorkingOrder &, MarketTimestamp,
                                OrderAcceptanceCutoff, ExecutionId) -> std::optional<Fill> {
            ++custom_calls;
            return std::nullopt;
        };
        const auto allowed = replay_with_execution(input, custom, [](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    static_cast<void>(context.submit(close_signal, buy));
                } }, 0, QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::AllowForExecution, .maximum_quote_age = 1ns});
        constexpr std::array<ReplayEvent, 0> no_events{};
        const auto invalid = replay_with_execution(no_events, custom, [](const ReplayEvent &, const ExecutionReplayContext &) {}, 0, QuoteQualityPolicy{.maximum_quote_age = -1ns});
        return allowed && custom_calls == 1 && !invalid &&
               std::get_if<ExecutionReplayFailure>(&invalid.error()) != nullptr &&
               std::get<ExecutionReplayFailure>(invalid.error()) ==
                       ExecutionReplayFailure::InvalidQuoteQualityPolicy;
    }

    bool sell_orders_execute_at_the_bid() {
        constexpr auto quote_at = open_time + 1ns;
        constexpr std::array input{
                close(open_time, 101),
                ask_quote(quote_at, quote_at, must_have_value(Quantity::from_scaled_units(1))),
        };
        constexpr auto sell = must_have_value(
                OrderRequest::market(stock, OrderSide::Sell, one));
        auto policy = NextQuoteAtTouchPolicy::create(UnknownQuoteSizeRule::AssumeFullRemainder);
        if (!policy) {
            return false;
        }
        std::optional<OrderId> order_id;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, *policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            const auto receipt = context.submit(close_signal, sell);
                                                            if (receipt) {
                                                                order_id = must_have_value(receipt).order_id;
                                                            }
                                                            valid = valid && receipt && must_have_value(receipt).is_new && order_id;
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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
        constexpr auto two_shares = must_have_value(Quantity::from_scaled_units(2));
        constexpr auto two_share_buy = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, two_shares));
        constexpr OrderSubmissionId second_signal{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr std::array input{
                close(open_time, 101),
                ask_quote(first_quote_at, first_quote_at, must_have_value(Quantity::from_scaled_units(3))),
                ask_quote(second_quote_at, second_quote_at, must_have_value(Quantity::from_scaled_units(1))),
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
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            const auto first = context.submit(open_signal, two_share_buy);
                                                            const auto second = context.submit(second_signal, two_share_buy);
                                                            valid = valid && first && second && must_have_value(first).is_new && must_have_value(second).is_new;
                                                            if (first) {
                                                                first_order = must_have_value(first).order_id;
                                                            }
                                                            if (second) {
                                                                second_order = must_have_value(second).order_id;
                                                            }
                                                        } else if (const auto *quote = std::get_if<QuoteEvent>(&event.payload())) {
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
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            valid = valid && fill_count < fill_orders.size() &&
                                                                    fill->execution_id() == ExecutionId{fill_count + 1};
                                                            const auto first_state = first_order ? context.order(*first_order) : std::nullopt;
                                                            const auto second_state = second_order ? context.order(*second_order) : std::nullopt;
                                                            auto expected_second_status = OrderStatus::Filled;
                                                            if (fill_count == 0) {
                                                                expected_second_status = OrderStatus::Working;
                                                            } else if (fill_count == 1) {
                                                                expected_second_status = OrderStatus::PartiallyFilled;
                                                            }
                                                            valid = valid && first_state && first_state->status() == OrderStatus::Filled && second_state &&
                                                                    second_state->status() == expected_second_status;
                                                            if (fill_count < fill_orders.size()) {
                                                                fill_orders.at(fill_count) = fill->order_id();
                                                                fill_sizes.at(fill_count) = fill->quantity().scaled_units();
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
        constexpr auto policy = must_have_value(FreshStandingQuotePolicy::create(
                2ns, UnknownQuoteSizeRule::AssumeFullRemainder));
        constexpr auto two = must_have_value(Quantity::from_scaled_units(2));
        constexpr auto large = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, two));
        constexpr std::array input{
                close(open_time, 101),                      // No quote yet.
                ask_quote(open_time, open_time + 2ns, one), // Age at the bound.
                close(open_time + 2ns, 101),                // Displayed size used up.
                quote(open_time + 2ns, 100, 101),           // New quote at the same time.
                quote(open_time + 3ns, 103, 102),           // Clears the cached quote.
                close(open_time + 3ns, 101),
                ask_quote(open_time + 4ns, open_time + 4ns, std::nullopt),
                close(open_time + 7ns, 101), // Standing quote has aged out.
        };
        std::size_t rows = 0;
        std::size_t fills = 0;
        std::size_t run_end_reports = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            ++fills;
                                                            const auto order = context.order(fill->order_id());
                                                            valid = valid && rows == 2 && fill->order_id() == OrderId{2} &&
                                                                    fill->price().scaled_units() == 100 && fill->quantity().scaled_units() == 1 &&
                                                                    fill->executed_at() == open_time + 2ns && order &&
                                                                    order->status() == OrderStatus::PartiallyFilled;
                                                            return;
                                                        }
                                                        if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                                                            const auto timing = context.report_delivery_timing();
                                                            if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                                                                return;
                                                            }
                                                            ++run_end_reports;
                                                            const auto order = update->order_id() ? context.order(*update->order_id()) : std::nullopt;
                                                            valid = valid && update->status() == OrderStatus::Expired &&
                                                                    update->closure_reason() == OrderClosureReason::RunEnded && order &&
                                                                    order->status() == OrderStatus::Expired;
                                                            return;
                                                        }
                                                        ++rows;
                                                        if (rows == 4) {
                                                            const auto retry = context.submit(
                                                                    OrderSubmissionId{.sequence = 2,
                                                                                      .submitter = OrderSubmitterId{1}},
                                                                    large);
                                                            valid = valid && retry && !must_have_value(retry).is_new;
                                                        } else if (rows != 5 && rows != 7) {
                                                            const auto receipt = context.submit(
                                                                    OrderSubmissionId{.sequence = rows,
                                                                                      .submitter = OrderSubmitterId{1}},
                                                                    large);
                                                            valid = valid && receipt && must_have_value(receipt).is_new && must_have_value(receipt).order_id;
                                                        }
                                                    });
        return replayed && valid && rows == input.size() && fills == 1 && run_end_reports == 5;
    }

    constexpr auto quantity = [](const std::uint64_t units) { return must_have_value(Quantity::from_scaled_units(units)); };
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
            std::int64_t bid{};
            std::int64_t ask{};
            std::int64_t tick{};
            MidpointPriceRounding rounding{};
            std::optional<std::int64_t> expected;
        };
        using Rounding = MidpointPriceRounding;
        constexpr auto min_price = std::numeric_limits<std::int64_t>::min();
        constexpr auto max_price = std::numeric_limits<std::int64_t>::max();
        constexpr std::array cases{
                Case{.bid = 10'000, .ask = 10'001, .tick = 1, .rounding = Rounding::HalfUp, .expected = 10'001},
                Case{.bid = 10'000, .ask = 10'001, .tick = 1, .rounding = Rounding::HalfEven, .expected = 10'000},
                Case{.bid = 10'005, .ask = 10'010, .tick = 5, .rounding = Rounding::HalfEven, .expected = 10'010},
                Case{.bid = 10'000, .ask = 10'005, .tick = 5, .rounding = Rounding::HalfUp, .expected = 10'005},
                Case{.bid = -10'005, .ask = -10'000, .tick = 5, .rounding = Rounding::HalfUp, .expected = -10'000},
                Case{.bid = min_price, .ask = max_price, .tick = 1, .rounding = Rounding::HalfEven, .expected = 0},
                Case{.bid = max_price - 1, .ask = max_price, .tick = 1, .rounding = Rounding::HalfUp, .expected = max_price},
                Case{.bid = 10'001, .ask = 10'005, .tick = 5, .rounding = Rounding::HalfUp, .expected = std::nullopt},
                Case{.bid = 10'000, .ask = 10'005, .tick = 0, .rounding = Rounding::HalfUp, .expected = std::nullopt},
        };
        for (const auto &[bid, ask, tick, rounding, expected] : cases) {
            const std::array input{close(open_time, 101), quote(open_time + 1ns, bid, ask, one, one)};
            NextQuoteMidpointPolicy policy{
                    [&](InstrumentId id) noexcept {
                        return id == stock ? TickSize::from_increment(price(tick)) : std::nullopt;
                    },
                    rounding, example_size};
            std::optional<std::int64_t> actual;
            std::size_t fills = 0;
            bool submitted = false;
            const auto replayed = replay_with_execution(input, policy,
                                                        [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                            if (std::holds_alternative<BarEvent>(event.payload())) {
                                                                submitted = context.submit(close_signal, buy).has_value();
                                                            } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                                actual = fill->price().scaled_units();
                                                                ++fills;
                                                            }
                                                        });
            if (!replayed || !submitted || actual != expected || fills != (expected.has_value() ? 1U : 0U)) {
                return false;
            }
        }
        return true;
    }

    bool midpoint_shares_its_budget_and_replenishes_on_the_next_quote() {
        constexpr auto first_quote_at = open_time + 2ns;
        constexpr auto second_quote_at = open_time + 3ns;
        constexpr auto large_buy = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(35)));
        constexpr auto sell = must_have_value(OrderRequest::market(stock, OrderSide::Sell, quantity(2)));
        constexpr auto below_midpoint = must_have_value(OrderRequest::limit(stock, OrderSide::Buy, one, price(10'000)));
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
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            valid = context.submit(limit_signal, below_midpoint) &&
                                                                    context.submit(close_signal, large_buy) && context.submit(open_signal, sell);
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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
        auto size = [&](const auto &, const auto &) noexcept -> std::optional<Quantity> {
            attempt_nested();
            return quantity(2);
        };
        NextQuoteMidpointPolicy<decltype(lookup) &, decltype(size) &> policy{
                lookup, MidpointPriceRounding::HalfUp, size};
        std::size_t rejected = 0;
        std::size_t nested_deliveries = 0;
        attempt_nested = [&] {
            const auto nested = replay_with_execution(nested_input, policy,
                                                      [&](const ReplayEvent &, const ExecutionReplayContext &) { ++nested_deliveries; });
            const auto *error = nested ? nullptr : std::get_if<ExecutionReplayFailure>(&nested.error());
            rejected += error != nullptr && *error == ExecutionReplayFailure::PolicyInUse;
        };

        struct Stop {};
        bool interrupted_run_threw = false;
        try {
            static_cast<void>(replay_with_execution(input, policy,
                                                    [](const ReplayEvent &, const ExecutionReplayContext &) { throw Stop{}; }));
            return false;
        } catch (const Stop &) {
            // The same instance must still accept a later run.
            interrupted_run_threw = true;
        }
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            valid = context.submit(close_signal, buy) && context.submit(open_signal, buy);
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            ++fills;
                                                            valid = valid && fill->order_id() == OrderId{fills} &&
                                                                    fill->quantity().scaled_units() == 1 && fill->price().scaled_units() == 101;
                                                        }
                                                    });
        return interrupted_run_threw && replayed && valid && fills == 2 && rejected == 2 &&
               nested_deliveries == 0;
    }

    constexpr ReplayEvent trade_print(const MarketTimestamp timestamp, const MarketTimestamp available_at,
                                      const std::int64_t units, const std::optional<Quantity> size,
                                      const InstrumentId instrument = stock) {
        return must_have_value(ReplayEvent::from_payload(
                TradePrintEvent{
                        .trade = Trade{.price = price(units), .size = size},
                        .timestamp = timestamp,
                        .instrument_id = instrument,
                },
                available_at));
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
            const auto request = must_have_value(OrderRequest::limit(stock, side, one, price(limit)));
            for (const auto rule : {TradePrintLimitRule::TouchOrBetter, TradePrintLimitRule::TradeThrough}) {
                auto policy = must_have_value(NextTradePrintPolicy::create(
                        rule, UnknownTradeSizeRule::WaitForKnownSize));
                const bool touches = rule == TradePrintLimitRule::TouchOrBetter;
                bool valid = true;
                std::size_t fills = 0;
                const auto replayed = replay_with_execution(input, policy,
                                                            [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                                if (std::holds_alternative<BarEvent>(event.payload())) {
                                                                    valid = context.submit(close_signal, request).has_value();
                                                                } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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

    /// @brief Verifies a trigger print cannot fill its stop-limit order and later fills obey its limit.
    bool stop_orders_activate_causally_before_execution() {
        constexpr auto first = open_time + 1ns;
        constexpr auto trigger_at = open_time + 2ns;
        constexpr auto missed_at = open_time + 3ns;
        constexpr auto fill_at = open_time + 4ns;
        constexpr std::array input{
                close(open_time, 100),
                trade_print(first, first, 100, one),
                trade_print(trigger_at, trigger_at, 102, one),
                trade_print(missed_at, missed_at, 103, one),
                trade_print(fill_at, fill_at, 101, one),
        };
        auto policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        const auto limit = must_have_value(OrderRequest::stop_limit(
                stock, OrderSide::Buy, one, price(102), price(101),
                StopTriggerSource::TradePrice));
        std::optional<OrderId> accepted;
        std::size_t trigger_observations = 0;
        std::size_t trigger_reports = 0;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, limit);
                    accepted = receipt ? must_have_value(receipt).order_id : std::nullopt;
                    valid = valid && receipt && accepted.has_value();
                } else if (const auto* print = std::get_if<TradePrintEvent>(&event.payload())) {
                    const auto order = accepted ? context.order(*accepted) : std::nullopt;
                    if (print->timestamp == trigger_at) {
                        ++trigger_observations;
                        const auto evidence = order ? order->trigger_evidence() : std::nullopt;
                        valid = valid && order && order->status() == OrderStatus::Triggered &&
                                evidence && evidence->source == StopTriggerSource::TradePrice &&
                                evidence->observed_price == price(102) && evidence->triggered_at == trigger_at &&
                                trigger_reports == 1;
                    }
                    if (print->timestamp == missed_at) {
                        valid = valid && order && order->is_triggered() &&
                                order->status() == OrderStatus::Triggered;
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && accepted && fill->order_id() == *accepted &&
                            fill->price() == price(101) && fill->executed_at() == fill_at &&
                            fill->quantity() == one;
                } else if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                    const auto timing = context.report_delivery_timing();
                    if (timing && timing->kind == OrderReportKind::OrderState &&
                        update->is_triggered()) {
                        ++trigger_reports;
                        valid = valid && accepted && update->order_id() == accepted &&
                                update->status() == OrderStatus::Triggered &&
                                update->effective_at() == trigger_at;
                    }
                } }, 0, {}, stop_capabilities);
        return replayed && valid && accepted && trigger_observations == 1 && trigger_reports == 1 && fills == 1;
    }

    /// @brief Verifies sell high-water and buy low-water trails trigger only on later observations.
    bool trailing_stops_follow_favorable_extremes_without_lookahead() {
        const auto verify = [](const OrderSide side, const std::array<std::int64_t, 5> observed,
                               const std::int64_t trigger_level) {
            const auto seed_at = open_time + 1ns;
            const auto extreme_at = open_time + 2ns;
            const auto near_at = open_time + 3ns;
            const auto trigger_at = open_time + 4ns;
            const auto fill_at = open_time + 5ns;
            const std::array input{
                    close(open_time, static_cast<int>(observed[0])),
                    trade_print(seed_at, seed_at, observed[0], one),
                    trade_print(extreme_at, extreme_at, observed[1], one),
                    trade_print(near_at, near_at, observed[2], one),
                    trade_print(trigger_at, trigger_at, observed[3], one),
                    trade_print(fill_at, fill_at, observed[4], one),
            };
            const auto offset = must_have_value(TrailingStopOffset::absolute(price(5)));
            const auto request = must_have_value(OrderRequest::trailing_stop_market(
                    stock, side, one, StopTriggerSource::TradePrice, offset));
            auto policy = must_have_value(NextTradePrintPolicy::create(
                    TradePrintLimitRule::TouchOrBetter,
                    UnknownTradeSizeRule::WaitForKnownSize));
            std::optional<OrderId> accepted;
            std::size_t trigger_reports = 0;
            std::size_t fills = 0;
            bool valid = true;
            const auto replayed = replay_with_execution(input, policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload())) {
                        const auto receipt = context.submit(close_signal, request);
                        accepted = receipt ? must_have_value(receipt).order_id : std::nullopt;
                        valid = valid && receipt && accepted.has_value();
                    } else if (const auto* print = std::get_if<TradePrintEvent>(&event.payload())) {
                        const auto order = accepted ? context.order(*accepted) : std::nullopt;
                        if (print->timestamp == seed_at || print->timestamp == extreme_at ||
                            print->timestamp == near_at) {
                            valid = valid && order && order->status() == OrderStatus::Working &&
                                    !order->trigger_evidence();
                            const auto expected_reference = print->timestamp == seed_at
                                ? observed[0] : observed[1];
                            valid = valid && order && order->trailing_reference_price() == price(expected_reference);
                        } else if (print->timestamp == trigger_at) {
                            const auto evidence = order ? order->trigger_evidence() : std::nullopt;
                            valid = valid && order && order->status() == OrderStatus::Triggered && evidence &&
                                    evidence->triggered_at == trigger_at &&
                                    evidence->observed_price == price(observed[3]) &&
                                    evidence->trigger_level == price(trigger_level) && trigger_reports == 1;
                        }
                    } else if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::OrderState &&
                            update->is_triggered()) {
                            ++trigger_reports;
                            valid = valid && update->status() == OrderStatus::Triggered &&
                                    update->effective_at() == trigger_at;
                        }
                    } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && accepted && fill->order_id() == *accepted &&
                                fill->executed_at() == fill_at && fill->price() == price(observed[4]);
                    } }, 0, {}, stop_capabilities);
            return replayed && valid && accepted && trigger_reports == 1 && fills == 1;
        };

        return verify(OrderSide::Sell, {100, 110, 106, 105, 104}, 105) &&
               verify(OrderSide::Buy, {100, 90, 94, 95, 96}, 95);
    }

    /// @brief Resolves DAY against the supplied instrument session and rejects unresolved or invalid TIFs.
    bool order_validity_requires_a_resolved_live_expiry() {
        struct SessionCalendar {
            MarketTimestamp opens_at;
            MarketTimestamp closes_at;

            [[nodiscard]] std::optional<TradingSessionWindow> session_at(
                    [[maybe_unused]] const InstrumentId instrument,
                    [[maybe_unused]] const MarketTimestamp at) const {
                return TradingSessionWindow{
                        .opens_at = opens_at,
                        .closes_at = closes_at,
                        .session_key = 7,
                };
            }
        };
        constexpr std::array input{close(open_time, 100)};
        auto policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        const auto day_order = must_have_value(OrderRequest::market(stock, OrderSide::Buy, one, OrderValidity::day()));
        const auto gtd_order = must_have_value(OrderRequest::market(
                stock, OrderSide::Buy, one,
                OrderValidity::good_till_date(open_time)));
        const auto unresolved_order = must_have_value(OrderRequest::market(
                stock, OrderSide::Buy, one, OrderValidity::unresolved()));

        std::optional<OrderId> accepted;
        const SessionCalendar active{.opens_at = open_time - 1min, .closes_at = close_time};
        bool active_valid = true;
        const auto active_replay = replay_with_execution(input, policy, [&](const ReplayEvent &, const ExecutionReplayContext &context) {
                const auto receipt = context.submit(close_signal, day_order);
                accepted = receipt ? must_have_value(receipt).order_id : std::nullopt;
                const auto order = accepted ? context.order(*accepted) : std::nullopt;
                active_valid = receipt && accepted && order && order->request().expires_at() == close_time; }, 0, {}, {}, OrderSessionCalendar::borrow(active));

        auto absent_calendar_policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        std::optional<OrderSubmissionError> missing_calendar;
        const auto no_calendar = replay_with_execution(input, absent_calendar_policy,
                                                       [&](const ReplayEvent &, const ExecutionReplayContext &context) {
                                                           const auto receipt = context.submit(close_signal, day_order);
                                                           if (!receipt) {
                                                               missing_calendar = ordinary_submission_error(receipt.error());
                                                           }
                                                       });

        auto invalid_policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        std::optional<OrderSubmissionError> invalid_expiry;
        std::optional<OrderSubmissionError> unresolved;
        const auto invalid_replay = replay_with_execution(input, invalid_policy,
                                                          [&](const ReplayEvent &, const ExecutionReplayContext &context) {
                                                              const auto gtd = context.submit(close_signal, gtd_order);
                                                              const auto unspecified = context.submit(open_signal, unresolved_order);
                                                              if (!gtd) {
                                                                  invalid_expiry = ordinary_submission_error(gtd.error());
                                                              }
                                                              if (!unspecified) {
                                                                  unresolved = ordinary_submission_error(unspecified.error());
                                                              }
                                                          });
        return active_replay && active_valid && no_calendar &&
               missing_calendar == OrderSubmissionError::MissingSessionCalendar && invalid_replay &&
               invalid_expiry == OrderSubmissionError::InvalidExpiry &&
               unresolved == OrderSubmissionError::UnresolvedTimeInForce;
    }

    /// @brief Verifies quote-side and completed-bar trigger sources use delivered observations.
    bool stop_trigger_sources_are_explicit_and_causal() {
        constexpr auto observed_at = open_time + 1ns;
        constexpr auto fill_at = open_time + 2ns;
        const std::array quote_input{
                close(open_time, 100),
                quote(observed_at, 101, 102),
                trade_print(fill_at, fill_at, 100, one),
        };
        const std::array bar_input{
                close(open_time, 100),
                ranged_bar(observed_at, 103),
                trade_print(fill_at, fill_at, 100, one),
        };
        const auto verify = [&](const auto &input, const StopTriggerSource source,
                                const Price expected_trigger, const bool trigger_on_quote) {
            auto policy = must_have_value(NextTradePrintPolicy::create(
                    TradePrintLimitRule::TouchOrBetter,
                    UnknownTradeSizeRule::WaitForKnownSize));
            const auto request = must_have_value(OrderRequest::stop_market(
                    stock, OrderSide::Buy, one, price(102), source));
            std::optional<OrderId> order_id;
            bool saw_trigger = false;
            std::size_t fills = 0;
            bool valid = true;
            const auto replayed = replay_with_execution(input, policy, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<BarEvent>(event.payload()) && !order_id) {
                        const auto receipt = context.submit(close_signal, request);
                        order_id = receipt ? must_have_value(receipt).order_id : std::nullopt;
                        valid = valid && receipt && order_id.has_value();
                        return;
                    }
                    const auto trigger_event = trigger_on_quote
                        ? std::holds_alternative<QuoteEvent>(event.payload())
                        : (std::holds_alternative<BarEvent>(event.payload()) &&
                           std::get<BarEvent>(event.payload()).available_at() == observed_at);
                    if (trigger_event) {
                        const auto order = order_id ? context.order(*order_id) : std::nullopt;
                        const auto evidence = order ? order->trigger_evidence() : std::nullopt;
                        saw_trigger = true;
                        valid = valid && order && order->status() == OrderStatus::Triggered && evidence &&
                                evidence->source == source && evidence->observed_price == expected_trigger &&
                                evidence->triggered_at == observed_at;
                    } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        valid = valid && order_id && fill->order_id() == *order_id &&
                                fill->executed_at() == fill_at && fill->price() == price(100);
                    } }, 0, {}, stop_capabilities);
            return replayed && valid && order_id && saw_trigger && fills == 1;
        };

        return verify(quote_input, StopTriggerSource::ExecutableQuote, price(102), true) &&
               verify(bar_input, StopTriggerSource::CompletedBarRange, price(103), false);
    }

    /// @brief Verifies a bar-triggered stop-market waits for and then fills at the next bar open.
    bool triggered_stop_market_can_use_next_bar_open() {
        constexpr std::array input{
                close(open_time, 100),
                ranged_bar(close_time, 103),
                opening_at(close_time, price(105)),
        };
        constexpr auto request = must_have_value(OrderRequest::stop_market(
                stock, OrderSide::Buy, one, price(102),
                StopTriggerSource::CompletedBarRange));
        std::optional<OrderId> accepted;
        bool saw_trigger = false;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, next_bar_open_fill, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (const auto* bar = std::get_if<BarEvent>(&event.payload())) {
                    if (!accepted) {
                        const auto receipt = context.submit(close_signal, request);
                        accepted = receipt ? must_have_value(receipt).order_id : std::nullopt;
                        valid = valid && receipt && accepted.has_value();
                    } else if (bar->available_at() == close_time) {
                        const auto order = context.order(*accepted);
                        saw_trigger = order && order->status() == OrderStatus::Triggered;
                        valid = valid && saw_trigger;
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && accepted && fill->order_id() == *accepted &&
                            fill->price() == price(105) && fill->executed_at() == close_time;
                } }, 0, {}, stop_capabilities);
        return replayed && valid && accepted && saw_trigger && fills == 1;
    }

    struct ArrivalOnlyPolicy {
        static std::optional<Fill> on_order_arrival(
                [[maybe_unused]] const QuoteEvent &quote,
                [[maybe_unused]] const WorkingOrder &order,
                [[maybe_unused]] const MarketTimestamp now,
                [[maybe_unused]] const ExecutionId execution) noexcept {
            return std::nullopt;
        }
    };

    struct MarketEventFillPolicy {
        [[nodiscard]] static bool supports_time_in_force(
                [[maybe_unused]] const OrderRequest &request) noexcept {
            return true;
        }

        [[nodiscard]] static std::optional<Fill> operator()(
                const ReplayEvent &event, const WorkingOrder &order,
                [[maybe_unused]] const MarketTimestamp effective_at,
                const OrderAcceptanceCutoff cutoff, const ExecutionId execution) noexcept {
            const auto *market = std::get_if<MarketEvent>(&event.payload());
            if (market == nullptr || !cutoff.includes(order.id())) {
                return std::nullopt;
            }
            return Fill::from_execution(execution, order.id(), market->instrument_id,
                                        order.request().side(), market->price,
                                        order.open_quantity(), event.available_at());
        }
    };

    /** @brief A delayed order cannot reuse its designated opening or retry implicitly.
     * The first matching open is at 1 ns, before the order becomes effective at
     * 5 ns. The later 6 ns open is not a second opportunity for this order.
     */
    bool delayed_next_bar_open_does_not_retry_after_its_opening() {
        constexpr MarketTimestamp decision_time{0ns};
        constexpr MarketTimestamp first_open{1ns};
        constexpr MarketTimestamp later_open{6ns};
        const auto decision_event = must_have_value(ReplayEvent::from_payload(
                MarketEvent{.timestamp = decision_time,
                            .price = price(100),
                            .instrument_id = stock},
                decision_time));
        const std::array input{decision_event,
                               opening_at(first_open, price(101)),
                               opening_at(later_open, price(102))};
        const FixedLatencyOrderEligibility eligibility{LatencyStageDurations{
                .outbound_route = must_have_value(LatencyDuration::from_nanoseconds(5)),
        }};
        std::optional<OrderId> accepted;
        std::size_t fills = 0;
        const auto replayed = replay_with_execution(
                input, NextBarOpenPolicy{},
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    const auto *market = std::get_if<MarketEvent>(&event.payload());
                    if (market != nullptr && market->timestamp == decision_time) {
                        const auto submitted = context.submit(close_signal, buy);
                        accepted = submitted ? must_have_value(submitted).order_id : std::nullopt;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fills;
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, eligibility);
        return replayed && accepted == OrderId{1} && fills == 0;
    }

    /** @brief Prevents a delayed feed delivery from reviving a pre-effective print.
     * The source-time 3 ns event is delivered at 10 ns, after the order becomes
     * effective at 5 ns, but it remains ineligible; the 6 ns event may fill.
     */
    bool delayed_orders_require_post_effective_observations() {
        constexpr MarketTimestamp decision_time{0ns};
        constexpr MarketTimestamp stale_source{3ns};
        constexpr MarketTimestamp eligible_source{6ns};
        constexpr MarketTimestamp delivery_time{10ns};
        const auto event = [](const MarketTimestamp source,
                              const MarketTimestamp available) {
            return must_have_value(ReplayEvent::from_payload(
                    MarketEvent{.timestamp = source, .price = price(101),
                                .instrument_id = stock},
                    available));
        };
        const std::array input{event(decision_time, decision_time),
                               event(stale_source, delivery_time),
                               event(eligible_source, delivery_time)};
        const FixedLatencyOrderEligibility eligibility{LatencyStageDurations{
                .outbound_route = must_have_value(LatencyDuration::from_nanoseconds(5)),
        }};
        std::optional<OrderId> accepted;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(
                input, MarketEventFillPolicy{},
                [&](const ReplayEvent &delivered, const ExecutionReplayContext &context) {
                    if (const auto *market = std::get_if<MarketEvent>(&delivered.payload());
                        market != nullptr && market->timestamp == decision_time) {
                        const auto submitted = context.submit(close_signal, buy);
                        accepted = submitted ? must_have_value(submitted).order_id : std::nullopt;
                        valid = valid && submitted && accepted.has_value();
                    } else if (const auto *fill = std::get_if<Fill>(&delivered.payload())) {
                        ++fills;
                        valid = valid && accepted && fill->order_id() == *accepted &&
                                fill->executed_at() == delivery_time;
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, eligibility);
        return replayed && valid && accepted && fills == 1;
    }

    struct StandingArrivalProbe {
        MarketTimestamp *arrival_at{};
        MarketTimestamp *quote_at{};

        [[nodiscard]] static bool supports_time_in_force(
                [[maybe_unused]] const OrderRequest &request) noexcept {
            return true;
        }

        [[nodiscard]] std::optional<Fill> on_order_arrival(
                const QuoteEvent &quote_event, const WorkingOrder &order,
                const MarketTimestamp now, const ExecutionId execution) const noexcept {
            *arrival_at = now;
            *quote_at = quote_event.timestamp;
            if (!quote_event.top_of_book.ask) {
                return std::nullopt;
            }
            return Fill::from_execution(execution, order.id(), quote_event.instrument_id,
                                        order.request().side(),
                                        quote_event.top_of_book.ask->price,
                                        order.open_quantity(), now);
        }
    };

    /** @brief A delayed L1 arrival wakes at its exact effective time without look-ahead.
     * The order becomes effective at 5 ns. A quote sourced at 3 ns is not delivered
     * until 10 ns, so the arrival at 5 ns uses the standing quote from 0 ns.
     */
    bool delayed_arrivals_wake_at_effective_time_on_preexisting_quote_state() {
        constexpr MarketTimestamp decision_time{0ns};
        constexpr MarketTimestamp next_source{3ns};
        constexpr MarketTimestamp later_delivery{10ns};
        const std::array input{ask_quote(decision_time, decision_time, std::nullopt),
                               ask_quote(next_source, later_delivery, std::nullopt)};
        const FixedLatencyOrderEligibility eligibility{LatencyStageDurations{
                .outbound_route = must_have_value(LatencyDuration::from_nanoseconds(5)),
        }};
        MarketTimestamp arrival_at{};
        MarketTimestamp quote_at{};
        std::optional<OrderId> accepted;
        std::size_t fills = 0;
        bool control_exposed = false;
        StandingArrivalProbe policy{.arrival_at = &arrival_at, .quote_at = &quote_at};
        const auto replayed = replay_with_execution(
                input, policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    control_exposed = control_exposed ||
                                      std::holds_alternative<ReplayControlEvent>(event.payload());
                    const auto *observed = std::get_if<QuoteEvent>(&event.payload());
                    if (observed != nullptr && observed->timestamp == decision_time) {
                        const auto submitted = context.submit(close_signal, buy);
                        accepted = submitted ? must_have_value(submitted).order_id : std::nullopt;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fills;
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, eligibility);
        return replayed && accepted && fills == 1 && arrival_at == MarketTimestamp{5ns} &&
               quote_at == decision_time && !control_exposed;
    }

    /**
     * @brief Rejects stop requests before assigning IDs when an arrival-only profile cannot trigger them.
     *
     * The subsequent supported market order receives ID 1, proving that the
     * rejected request did not reserve or publish an order identity.
     */
    bool arrival_only_profiles_reject_unimplemented_stop_orders() {
        constexpr std::array input{close(open_time, 100)};
        constexpr auto stop = must_have_value(OrderRequest::stop_market(
                stock, OrderSide::Buy, one, price(102),
                StopTriggerSource::TradePrice));
        std::optional<OrderSubmissionError> rejection;
        std::optional<OrderId> supported_id;
        const auto replayed = replay_with_execution(input, ArrivalOnlyPolicy{}, [&](const ReplayEvent &, const ExecutionReplayContext &context) {
                const auto unsupported = context.submit(close_signal, stop);
                if (!unsupported) {
                    rejection = ordinary_submission_error(unsupported.error());
                }
                const auto supported = context.submit(open_signal, buy);
                if (supported) {
                    supported_id = must_have_value(supported).order_id;
                } }, 0, {}, stop_capabilities);
        return replayed && rejection == OrderSubmissionError::UnsupportedOrderType &&
               supported_id == OrderId{1};
    }

    /**
     * @brief Rejects a stop whose declared source lacks its selected input capability.
     *
     * A supported market order then receives ID 1, verifying that the failed
     * preflight neither accepts the stop nor consumes an order identity.
     */
    bool missing_stop_trigger_capability_rejects_before_id_assignment() {
        constexpr std::array input{close(open_time, 100)};
        constexpr auto stop = must_have_value(OrderRequest::stop_market(
                stock, OrderSide::Buy, one, price(102),
                StopTriggerSource::TradePrice));
        std::optional<OrderSubmissionError> rejection;
        std::optional<OrderSubmissionError> retry_rejection;
        std::optional<OrderSubmissionError> conflicting_retry;
        std::optional<OrderId> market_id;
        const auto replayed = replay_with_execution(input, next_bar_open_fill,
                                                    [&](const ReplayEvent &, const ExecutionReplayContext &context) {
                                                        const auto unsupported = context.submit(close_signal, stop);
                                                        if (!unsupported) {
                                                            rejection = ordinary_submission_error(unsupported.error());
                                                        }
                                                        const auto retried = context.submit(close_signal, stop);
                                                        if (!retried) {
                                                            retry_rejection = ordinary_submission_error(retried.error());
                                                        }
                                                        const auto conflicting = context.submit(close_signal, buy);
                                                        if (!conflicting) {
                                                            conflicting_retry = ordinary_submission_error(conflicting.error());
                                                        }
                                                        const auto accepted = context.submit(open_signal, buy);
                                                        if (accepted) {
                                                            market_id = must_have_value(accepted).order_id;
                                                        }
                                                    });
        return replayed && rejection == OrderSubmissionError::MissingTriggerCapability &&
               retry_rejection == OrderSubmissionError::MissingTriggerCapability &&
               conflicting_retry == OrderSubmissionError::ConflictingRequest &&
               market_id == OrderId{1};
    }

    struct TwoPrintConfirmationPolicy {
        struct Proposal {
            std::uint8_t next_count{};
            StopTriggerDecision next_decision{};

            [[nodiscard]] StopTriggerDecision decision() const noexcept { return next_decision; }
        };

        [[nodiscard]] static ReplayDataCapability required_capabilities(
                [[maybe_unused]] const OrderRequest &request) noexcept {
            return ReplayDataCapability::TradePrints;
        }

        [[nodiscard]] Result<Proposal, StopTriggerPolicyFailure> prepare(
                const WorkingOrder &order, const ReplayEvent &event,
                [[maybe_unused]] const ReplayDispatchMetadata &dispatch_metadata) const noexcept {
            const auto *print = std::get_if<TradePrintEvent>(&event.payload());
            if (print == nullptr || print->instrument_id != order.request().instrument_id()) {
                return Result<Proposal, StopTriggerPolicyFailure>::success({consecutive_, {}});
            }
            const auto threshold = must_have_value(order.request().stop_price()).scaled_units();
            const auto value = print->trade.price.scaled_units();
            const bool crossed = order.request().side() == OrderSide::Buy
                                         ? value >= threshold
                                         : value <= threshold;
            const auto next = static_cast<std::uint8_t>(crossed ? consecutive_ + 1U : 0U);
            const auto decision = next >= 2
                                          ? StopTriggerDecision::triggered_by(
                                                    print->trade.price,
                                                    must_have_value(
                                                            order.request().stop_price()))
                                          : StopTriggerDecision::no_trigger();
            return Result<Proposal, StopTriggerPolicyFailure>::success(
                    {.next_count = next, .next_decision = decision});
        }

        void commit(const Proposal &proposal) noexcept { consecutive_ = proposal.next_count; }
        void forget_order([[maybe_unused]] const OrderId order_id) noexcept {
            consecutive_ = 0;
            forgotten_ = true;
        }

        [[nodiscard]] bool forgot_triggered_order() const noexcept { return forgotten_; }

    private:
        std::uint8_t consecutive_{};
        bool forgotten_{};
    };

    /** @brief Confirms a custom two-print trigger and fills only on a later print. */
    bool custom_trigger_policy_stages_state_and_fills_later() {
        constexpr auto first = open_time + 1ns;
        constexpr auto trigger_at = open_time + 2ns;
        constexpr auto fill_at = open_time + 3ns;
        constexpr std::array input{
                close(open_time, 100),
                trade_print(first, first, 102, one),
                trade_print(trigger_at, trigger_at, 102, one),
                trade_print(fill_at, fill_at, 103, one),
        };
        constexpr auto stop = must_have_value(OrderRequest::stop_market(
                stock, OrderSide::Buy, one, price(102), StopTriggerSource::Custom));
        auto execution = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        TwoPrintConfirmationPolicy trigger;
        auto policies = with_stop_trigger_policy(execution, trigger);
        std::optional<OrderId> order_id;
        std::size_t trigger_reports = 0;
        std::size_t fills = 0;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policies, [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (std::holds_alternative<BarEvent>(event.payload())) {
                    const auto receipt = context.submit(close_signal, stop);
                    order_id = receipt ? must_have_value(receipt).order_id : std::nullopt;
                    valid = valid && receipt && order_id.has_value();
                } else if (const auto* print = std::get_if<TradePrintEvent>(&event.payload())) {
                    const auto order = order_id ? context.order(*order_id) : std::nullopt;
                    if (print->timestamp == first) {
                        valid = valid && order && order->status() == OrderStatus::Working && trigger_reports == 0;
                    } else if (print->timestamp == trigger_at) {
                        const auto evidence = order ? order->trigger_evidence() : std::nullopt;
                        valid = valid && order && order->status() == OrderStatus::Triggered && evidence &&
                                evidence->source == StopTriggerSource::Custom &&
                                evidence->triggered_at == trigger_at && trigger_reports == 1;
                    }
                } else if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                    const auto timing = context.report_delivery_timing();
                    if (timing && timing->kind == OrderReportKind::OrderState &&
                        update->is_triggered()) {
                        ++trigger_reports;
                        valid = valid && update->status() == OrderStatus::Triggered &&
                                update->effective_at() == trigger_at;
                    }
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++fills;
                    valid = valid && order_id && fill->order_id() == *order_id &&
                            fill->executed_at() == fill_at && fill->price() == price(103);
                } }, 0, {}, stop_capabilities);
        return replayed && valid && order_id && trigger.forgot_triggered_order() &&
               trigger_reports == 1 && fills == 1;
    }

    bool trade_print_shares_size_and_preserves_causality() {
        constexpr auto source_at = open_time + 1ns;
        constexpr auto signal_at = open_time + 2ns;
        constexpr auto report_at = open_time + 3ns;
        constexpr auto next_at = open_time + 4ns;
        constexpr auto last_report_at = open_time + 5ns;
        constexpr auto large_buy = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(35)));
        constexpr auto sell = must_have_value(OrderRequest::market(stock, OrderSide::Sell, quantity(10)));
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
        auto policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TradeThrough,
                UnknownTradeSizeRule::WaitForKnownSize));
        std::vector<Fill> fills;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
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
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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
        auto policy = must_have_value(NextTradePrintPolicy::create(
                TradePrintLimitRule::TouchOrBetter,
                UnknownTradeSizeRule::WaitForKnownSize));
        bool submitted = false;
        bool valid = true;
        std::size_t prints = 0;
        std::size_t fills = 0;
        const auto replayed = replay_with_execution(input, policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<TradePrintEvent>(event.payload()) && ++prints == 1) {
                                                            submitted = context.submit(close_signal, buy).has_value();
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                                                            ++fills;
                                                            valid = valid && prints == 1 && fill->price().scaled_units() == 10'005 &&
                                                                    fill->executed_at() == open_time;
                                                        }
                                                    });
        return replayed && submitted && valid && prints == 2 && fills == 1;
    }

    static_assert(ReplayExecutionPolicy<NextTradePrintPolicy &>);
    static_assert(!ReplayExecutionPolicy<const NextTradePrintPolicy &>);

    struct CountedTradePrintPolicy : NextTradePrintPolicy {
        std::size_t proposals{};
        std::optional<NextTradePrintPolicy> copy;

        std::optional<Fill> operator()(auto &&...inputs) noexcept {
            ++proposals;
            return NextTradePrintPolicy::operator()(std::forward<decltype(inputs)>(inputs)...);
        }

        void on_fill_applied(const Fill &fill) noexcept {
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
        constexpr auto limited = must_have_value(OrderRequest::limit(stock, OrderSide::Buy, one, price(95)));
        constexpr std::array input{
                close(open_time, 101),
                trade_print(first, first, 100, one),
                trade_print(second, second, 95, quantity(2)),
                trade_print(third, third, 90, one),
        };
        CountedTradePrintPolicy policy{
                must_have_value(NextTradePrintPolicy::create(
                        TradePrintLimitRule::TouchOrBetter,
                        UnknownTradeSizeRule::WaitForKnownSize)),
                0, std::nullopt};
        std::vector<OrderId> fills;
        bool valid = true;
        const auto replayed = replay_with_execution(input, policy,
                                                    [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                        if (std::holds_alternative<BarEvent>(event.payload())) {
                                                            for (std::uint64_t id = 1; id <= 4; ++id) {
                                                                valid = valid &&
                                                                        context.submit(
                                                                                       OrderSubmissionId{
                                                                                               .sequence = id,
                                                                                               .submitter = OrderSubmitterId{1}},
                                                                                       id == 1 ? limited : buy)
                                                                                .has_value();
                                                            }
                                                        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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
                                                  [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                      if (std::holds_alternative<BarEvent>(event.payload())) {
                                                          valid = context.submit(close_signal, limited).has_value();
                                                      } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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
            auto policy = must_have_value(NextTradePrintPolicy::create(
                    TradePrintLimitRule::TouchOrBetter, rule));
            bool valid = true;
            std::size_t fills = 0;
            const auto expected = rule == UnknownTradeSizeRule::WaitForKnownSize ? known_at : unknown_at;
            const auto replayed = replay_with_execution(input, policy,
                                                        [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                                                            if (std::holds_alternative<BarEvent>(event.payload())) {
                                                                valid = context.submit(close_signal, buy).has_value();
                                                            } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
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

    /** @brief Verifies validation errors and custom arbitration through replay. */
    bool callback_intent_batch_coalesces_arbitrates_and_rechecks_risk() {
        constexpr OrderSubmissionId equivalent_one{.sequence = 101, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId equivalent_two{.sequence = 102, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId conflict_one{.sequence = 103, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId conflict_two{.sequence = 104, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId independent{.sequence = 105, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId invalid{.sequence = 106, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId custom_one{.sequence = 107, .submitter = OrderSubmitterId{7}};
        constexpr OrderSubmissionId custom_two{.sequence = 108, .submitter = OrderSubmitterId{7}};
        constexpr IntentTimes timing{.known_at = open_time, .effective_at = open_time};
        const auto ten = must_have_value(Quantity::from_scaled_units(10));
        const auto request = must_have_value(OrderRequest::market(stock, OrderSide::Buy, ten));
        const auto invalid_request = must_have_value(
                OrderRequest::limit(stock, OrderSide::Buy, ten, price(100)));
        const std::array intents{
                DirectOrderIntent{.submission_id = equivalent_one, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = equivalent_two, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = conflict_one, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = conflict_two, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = close_signal, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = independent, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = invalid, .timing = timing, .request = invalid_request},
        };
        const std::array custom_intents{
                DirectOrderIntent{.submission_id = custom_one, .timing = timing, .request = request},
                DirectOrderIntent{.submission_id = custom_two, .timing = timing, .request = request},
        };
        constexpr std::array equivalent_indices{std::size_t{0}, std::size_t{1}};
        const std::array equivalent_groups{
                IntentEquivalentCandidateGroup{.candidate_indices = equivalent_indices},
        };
        constexpr std::array conflicts{
                IntentConflictPair{.first = 2, .second = 3},
                IntentConflictPair{.first = 4, .second = 5},
        };
        constexpr std::array custom_conflict{IntentConflictPair{.first = 0, .second = 1}};
        std::size_t evaluations{};
        bool snapshot_is_valid = true;
        const HardRiskGate gate{RiskAdmissionProbe{.evaluations = &evaluations,
                                                   .snapshot_is_valid = &snapshot_is_valid}};

        bool valid = true;
        bool called{};
        const auto replayed = replay_with_execution(
                feed, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    const auto *bar = std::get_if<BarEvent>(&event.payload());
                    if (called || bar == nullptr || bar->bar().close.scaled_units() != 101) {
                        return;
                    }
                    called = true;
                    const auto batch = context.submit_intent_batch(intents, equivalent_groups, conflicts);
                    if (!batch) {
                        valid = false;
                        return;
                    }
                    const auto &receipt = batch.value();
                    const auto *validation = receipt.submissions.size() > 2U
                                                     ? &receipt.submissions.at(2).result
                                                     : nullptr;
                    const auto *validation_error = validation != nullptr && !*validation
                                                           ? std::get_if<OrderSubmissionError>(
                                                                     &validation->error())
                                                           : nullptr;
                    const auto *risk_rejection = receipt.preflight_rejections.size() > 1U
                                                         ? std::get_if<RiskGateDecision>(
                                                                   &receipt.preflight_rejections
                                                                            .at(1)
                                                                            .reason)
                                                         : nullptr;
                    valid = receipt.submissions.size() == 3U &&
                            receipt.submissions.at(0).representative_index == 0U &&
                            receipt.submissions.at(0).result &&
                            receipt.submissions.at(0).provenance.provenance_index_count() == 2U &&
                            receipt.submissions.at(1).representative_index == 5U &&
                            receipt.submissions.at(2).representative_index == 6U &&
                            validation_error != nullptr &&
                            *validation_error == OrderSubmissionError::OrderValidationRejected &&
                            receipt.submissions.at(0).result.value().decision.disposition ==
                                    RiskGateDisposition::Reduced &&
                            receipt.submissions.at(0).result.value().decision.maximum_quantity &&
                            receipt.submissions.at(0)
                                            .result.value()
                                            .decision.maximum_quantity->scaled_units() == 4 &&
                            risk_rejection != nullptr &&
                            risk_rejection->disposition == RiskGateDisposition::Rejected &&
                            receipt.preflight_rejections.size() == 2U &&
                            receipt.coalesced_representatives.size() == 4U &&
                            receipt.arbitration.selected_indices.size() == 2U &&
                            receipt.arbitration.diagnostics.size() == 2U;
                    std::size_t arbitrator_calls{};
                    const SelectLastIntent arbitrator{.calls = &arbitrator_calls};
                    const auto custom_batch = context.submit_intent_batch(
                            custom_intents, {}, custom_conflict, arbitrator);
                    valid = valid && custom_batch && arbitrator_calls == 1U &&
                            custom_batch.value().arbitration.selected_indices ==
                                    std::vector<std::size_t>{1U} &&
                            custom_batch.value().submissions.size() == 1U &&
                            custom_batch.value().submissions.at(0).representative_index == 1U;
                    const std::array alias_only{intents.at(1)};
                    const auto alias_retry = context.submit_intent_batch(alias_only, {}, {});
                    valid = valid && alias_retry && alias_retry.value().submissions.size() == 1U &&
                            !alias_retry.value().submissions.at(0).result.value().is_new &&
                            alias_retry.value().submissions.at(0).result.value().order_id ==
                                    receipt.submissions.at(0).result.value().order_id;
                    valid = valid && evaluations == 11U && snapshot_is_valid;
                },
                0, {}, {}, {}, nullptr, RejectLimitValidation{}, gate);
        return replayed.has_value() && called && valid;
    }

    struct BarSubscriptionStrategy {
        void on_start(const StrategyLifecycleContext &) noexcept { started = true; }

        [[nodiscard]] StrategySubscriptions subscriptions() const {
            ++subscription_queries;
            if (!started) {
                return StrategySubscriptions::none();
            }
            return StrategySubscriptions::only(
                    {StrategyEventSubscription{StrategyEventKind::BarEvent, stock}});
        }

        void operator()(const ReplayEvent &event, const ExecutionReplayContext &context) {
            ++callback_count;
            const auto *bar = std::get_if<BarEvent>(&event.payload());
            if (bar == nullptr || bar->instrument_id() != stock) {
                valid = false;
                return;
            }
            if (!order_id) {
                const auto submitted = context.submit(close_signal, buy);
                if (!submitted || !submitted.value().order_id) {
                    valid = false;
                    return;
                }
                order_id = submitted.value().order_id;
                return;
            }
            const auto order = context.order(*order_id);
            valid = valid && order && order->status() == OrderStatus::Filled;
        }

        std::optional<OrderId> order_id;
        std::size_t callback_count{};
        mutable std::size_t subscription_queries{};
        bool started{};
        bool valid{true};
    };

    struct ObservedReplayEvents {
        std::span<const ReplayEvent> events;
        std::size_t *begin_calls{};

        [[nodiscard]] auto begin() const noexcept {
            ++*begin_calls;
            return events.begin();
        }

        [[nodiscard]] auto end() const noexcept { return events.end(); }
    };

    struct RequiredInputStrategy {
        [[nodiscard]] int required_input_capabilities() {
            ++nonconst_requirement_queries;
            return 0;
        }

        [[nodiscard]] StrategyInputRequirements required_input_capabilities() const {
            ++requirement_queries;
            return StrategyInputRequirements::for_instruments({
                    InstrumentReplayCapabilities{
                            .instrument_id = stock,
                            .mask = ReplayDataCapability::CompletedBars |
                                    ReplayDataCapability::TradePrints,
                    },
                    InstrumentReplayCapabilities{
                            .instrument_id = other_stock,
                            .mask = ReplayDataCapability::DepthBooks,
                    },
            });
        }

        void on_start(const StrategyLifecycleContext &) noexcept { started = true; }
        void on_finish(const StrategyLifecycleContext &) noexcept { finished = true; }

        void operator()(const ReplayEvent &, const ExecutionReplayContext &) noexcept {
            ++callbacks;
        }

        mutable std::size_t requirement_queries{};
        std::size_t nonconst_requirement_queries{};
        std::size_t callbacks{};
        bool started{};
        bool finished{};
    };

    static_assert(StrategyInputRequirementDeclaration<RequiredInputStrategy>);

    /** @brief Checks input capabilities before feed traversal and lifecycle hooks. */
    bool strategy_input_requirements_are_preflighted() {
        const std::array available_inputs{
                InstrumentReplayCapabilities{
                        .instrument_id = stock,
                        .mask = ReplayDataCapability::CompletedBars |
                                ReplayDataCapability::TradePrints,
                },
                InstrumentReplayCapabilities{
                        .instrument_id = other_stock,
                        .mask = ReplayDataCapability::CompletedBars,
                },
        };
        const ReplayInputCapabilities available{std::span{available_inputs}};

        std::size_t missing_feed_begin_calls{};
        RequiredInputStrategy missing_strategy;
        const ObservedReplayEvents missing_feed{
                .events = std::span<const ReplayEvent>{},
                .begin_calls = &missing_feed_begin_calls,
        };
        const auto rejected = replay_with_execution(
                missing_feed, next_bar_open_fill, missing_strategy, 0, {}, available);
        const auto *diagnostic = rejected
                                         ? nullptr
                                         : std::get_if<StrategyInputRequirementDiagnostic>(
                                                   &rejected.error());
        const bool missing_was_preflighted =
                diagnostic != nullptr && diagnostic->required.instrument_id == other_stock &&
                diagnostic->required.includes(ReplayDataCapability::DepthBooks) &&
                missing_strategy.requirement_queries == 1U &&
                missing_strategy.nonconst_requirement_queries == 0U &&
                missing_feed_begin_calls == 0U &&
                !missing_strategy.started && !missing_strategy.finished &&
                missing_strategy.callbacks == 0U;

        const std::array complete_inputs{
                InstrumentReplayCapabilities{
                        .instrument_id = stock,
                        .mask = ReplayDataCapability::CompletedBars |
                                ReplayDataCapability::TradePrints,
                },
                InstrumentReplayCapabilities{
                        .instrument_id = other_stock,
                        .mask = ReplayDataCapability::DepthBooks,
                },
        };
        const ReplayInputCapabilities complete{std::span{complete_inputs}};
        std::size_t empty_feed_begin_calls{};
        RequiredInputStrategy available_strategy;
        const ObservedReplayEvents empty_feed{
                .events = std::span<const ReplayEvent>{},
                .begin_calls = &empty_feed_begin_calls,
        };
        const auto accepted = replay_with_execution(
                empty_feed, next_bar_open_fill, available_strategy, 0, {}, complete);
        return missing_was_preflighted && accepted &&
               available_strategy.requirement_queries == 1U && empty_feed_begin_calls == 1U &&
               available_strategy.nonconst_requirement_queries == 0U &&
               available_strategy.started && available_strategy.finished &&
               available_strategy.callbacks == 0U;
    }

    /** @brief Filters strategy callbacks while hidden events still update order state. */
    bool subscriptions_filter_callbacks_without_filtering_execution() {
        const std::array input{
                close_for(stock, open_time, 101),
                close_for(other_stock, open_time + 10s, 102),
                opening_at(close_time, price(103)),
                close_for(stock, close_time + 1min, 104),
        };
        BarSubscriptionStrategy strategy;
        const auto replayed = replay_with_execution(input, next_bar_open_fill, strategy);
        return replayed && strategy.valid && strategy.order_id &&
               strategy.callback_count == 2U && strategy.subscription_queries == 1U;
    }

    /** @brief Keeps direct and grouped order commands synchronous and ordered. */
    bool direct_commands_and_batches_follow_callback_call_order() {
        constexpr OrderSubmissionId direct_key{.sequence = 301,
                                               .submitter = OrderSubmitterId{9}};
        constexpr OrderSubmissionId batch_first{.sequence = 302,
                                                .submitter = OrderSubmitterId{9}};
        constexpr OrderSubmissionId batch_second{.sequence = 303,
                                                 .submitter = OrderSubmitterId{9}};
        constexpr IntentTimes timing{.known_at = open_time, .effective_at = open_time};
        const std::array input{close(open_time, 101)};
        const std::array intents{
                DirectOrderIntent{.submission_id = batch_first,
                                  .timing = timing,
                                  .request = buy},
                DirectOrderIntent{.submission_id = batch_second,
                                  .timing = timing,
                                  .request = buy},
        };
        bool called = false;
        bool valid = true;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (called || !std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    called = true;
                    const auto direct = context.submit(direct_key, buy);
                    const auto batch = context.submit_intent_batch(intents, {}, {});
                    valid = direct && direct.value().order_id == OrderId{1} && batch &&
                            batch.value().submissions.size() == 2U &&
                            batch.value().submissions.at(0).result &&
                            batch.value().submissions.at(0).result.value().order_id ==
                                    OrderId{2} &&
                            batch.value().submissions.at(1).result &&
                            batch.value().submissions.at(1).result.value().order_id ==
                                    OrderId{3};
                });
        return replayed && called && valid;
    }

    /** @brief Coalesced generated orders retain proposals and OCO admission attaches its reserve. */
    bool generated_order_paths_commit_reservations() {
        constexpr OrderSubmissionId alias_one{.sequence = 201, .submitter = OrderSubmitterId{9}};
        constexpr OrderSubmissionId alias_two{.sequence = 202, .submitter = OrderSubmitterId{9}};
        constexpr OrderSubmissionId observer_key{.sequence = 203, .submitter = OrderSubmitterId{9}};
        constexpr std::array input{close(open_time, 101)};
        constexpr IntentTimes timing{.known_at = open_time, .effective_at = open_time};
        const auto reserve = must_have_value(Money::from_scaled_units(CurrencyId{1}, 1'250, 2));
        const auto other_reserve = must_have_value(Money::from_scaled_units(CurrencyId{1}, 2'500, 2));
        const std::array amounts{reserve};
        const std::array mismatched_amounts{other_reserve};
        const std::array intents{
                DirectOrderIntent{.submission_id = alias_one, .timing = timing, .request = buy},
                DirectOrderIntent{.submission_id = alias_two, .timing = timing, .request = buy},
        };
        constexpr std::array equivalent_indices{std::size_t{0}, std::size_t{1}};
        const std::array equivalent_groups{
                IntentEquivalentCandidateGroup{.candidate_indices = equivalent_indices},
        };
        const std::array mismatched_proposals{
                OrderCapitalReservationProposal{.submission_id = alias_one, .amounts = amounts},
                OrderCapitalReservationProposal{.submission_id = alias_two,
                                                .amounts = mismatched_amounts},
        };
        const std::array matching_proposals{
                OrderCapitalReservationProposal{.submission_id = alias_one, .amounts = amounts},
                OrderCapitalReservationProposal{.submission_id = alias_two, .amounts = amounts},
        };
        std::array<std::size_t, 8> reserve_counts{};
        std::array<std::int64_t, 8> reserve_units{};
        std::size_t evaluations = 0;
        const HardRiskGate gate{ReservationSnapshotProbe{.counts = reserve_counts,
                                                         .units = reserve_units,
                                                         .evaluations = &evaluations}};
        bool batch_valid = false;
        bool oco_valid = false;
        const auto replayed = replay_with_execution(
                input, next_bar_open_fill,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto rejected = context.submit_intent_batch_reserved(
                            intents, mismatched_proposals, equivalent_groups, {});
                    const auto *batch_error = rejected
                                                      ? nullptr
                                                      : std::get_if<IntentBatchReplayFailure>(&rejected.error());
                    const auto accepted = context.submit_intent_batch_reserved(
                            intents, matching_proposals, equivalent_groups, {});
                    batch_valid = batch_error != nullptr &&
                                  *batch_error == IntentBatchReplayFailure::InvalidReservationProposal &&
                                  accepted && accepted.value().submissions.size() == 1U &&
                                  accepted.value().submissions.at(0).result &&
                                  accepted.value().submissions.at(0).result.value().order_id == OrderId{1} &&
                                  accepted.value().submissions.at(0).provenance.provenance_index_count() == 2U;

                    constexpr OrderGroupId group_id{71};
                    constexpr auto ten = must_have_value(Quantity::from_scaled_units(10));
                    const auto group = context.create_oco_group(OcoGroupDefinition{
                            .id = group_id, .instrument_id = stock, .side = OrderSide::Buy, .maximum_fill = ten, .reduce_only = false, .deferred_activation = false});
                    const auto member = group
                                                ? context.submit_oco_member_reserved(group_id, close_signal, buy, amounts)
                                                : RiskSubmissionResult::failure(OrderSubmissionError::UnknownOrderGroup);
                    const auto observer = context.submit(observer_key, buy);
                    oco_valid = group && member && member.value().is_new &&
                                member.value().order_id == OrderId{2} && observer &&
                                reserve_counts.at(6) == 2U && reserve_units.at(6) == 2'500;
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && batch_valid && oco_valid && evaluations == 7U &&
               reserve_counts == std::array<std::size_t, 8>{0, 0, 0, 0, 0, 1, 2, 0} &&
               reserve_units == std::array<std::int64_t, 8>{0, 0, 0, 0, 0, 1'250, 2'500, 0};
    }

} // namespace

int main() try {
    if (!stop_orders_activate_causally_before_execution()) {
        std::fputs("Stop-order trigger timing or stop-limit pricing failed\n", stderr);
        return 1;
    }
    if (!trailing_stops_follow_favorable_extremes_without_lookahead()) {
        std::fputs("Trailing-stop watermark, trigger timing, or later fill failed\n", stderr);
        return 1;
    }
    if (!order_validity_requires_a_resolved_live_expiry()) {
        std::fputs("Order time-in-force validation or DAY session resolution failed\n", stderr);
        return 1;
    }
    if (!stop_trigger_sources_are_explicit_and_causal()) {
        std::fputs("Stop trigger source selection or event timing failed\n", stderr);
        return 1;
    }
    if (!triggered_stop_market_can_use_next_bar_open()) {
        std::fputs("Triggered stop-market next-bar-open execution failed\n", stderr);
        return 1;
    }
    if (!arrival_only_profiles_reject_unimplemented_stop_orders()) {
        std::fputs("Arrival-only stop compatibility check failed\n", stderr);
        return 1;
    }
    if (!missing_stop_trigger_capability_rejects_before_id_assignment()) {
        std::fputs("Stop trigger capability preflight failed\n", stderr);
        return 1;
    }
    if (!custom_trigger_policy_stages_state_and_fills_later()) {
        std::fputs("Custom stop-trigger proposal or later execution failed\n", stderr);
        return 1;
    }
    bool passed = true;
    const auto check = [&passed](const char *name, const bool result) {
        if (!result) {
            std::println(stderr, "Execution replay case failed: {}", name);
            passed = false;
        }
    };
    check("next-bar-open replay", replays_same_feed_with(next_bar_open_fill, true));
    check("delayed next-bar-open opportunity", delayed_next_bar_open_does_not_retry_after_its_opening());
    check("delayed order eligibility", delayed_orders_require_post_effective_observations());
    check("delayed arrival wakes at exact time",
          delayed_arrivals_wake_at_effective_time_on_preexisting_quote_state());
    check("custom pending order", custom_policy_can_leave_orders_pending());
    check("historical execution ID collision", rejects_a_colliding_historical_fill());
    check("limit-price validation", rejects_a_fill_that_violates_the_limit());
    check("invalid quote visibility", quote_events_reach_policy_with_invalid_quotes_preserved());
    check("strict quote-quality diagnostic", strict_quote_quality_returns_diagnostic_without_waiting_orders());
    check("hard-risk admission", hard_risk_rejection_is_synchronous_and_does_not_reserve_an_id());
    check("target candidate admission", target_candidate_reaches_order_admission_and_execution());
    check("capital reservation lifecycle", reserved_submission_tracks_fill_lifecycle());
    check("partial-fill reserve update", partial_fill_reservation_updates_are_visible_and_configurable());
    check("capital reservation cancellation", cancellation_effectiveness_releases_reservation());
    check("reserved replacement rollback", replacement_reservation_failure_rolls_back());
    check("reservation release on expiry", expiry_releases_order_reservation());
    check("stale quote diagnostic", stale_quote_stops_with_a_distinct_diagnostic());
    check("quote-age boundary", stale_quote_policy_obeys_age_boundary_and_allow_action());
    check("allowed locked quote", explicit_allow_mode_passes_locked_quotes_to_execution_policy());
    check("unknown-size assumption", unknown_size_rule_requires_an_explicit_assumption());
    check("stale quote trigger", stale_quote_does_not_trigger_execution());
    check("sell at bid", sell_orders_execute_at_the_bid());
    check("shared displayed size", displayed_size_is_shared_and_partial_fills_reuse_the_order_id());
    check("standing-quote arrival", standing_quote_matches_once_at_arrival());
    check("midpoint price scale", midpoint_rounds_to_the_instrument_grid());
    check("midpoint liquidity budget", midpoint_shares_its_budget_and_replenishes_on_the_next_quote());
    check("midpoint reentry guard", midpoint_rejects_reentry_and_releases_the_policy());
    check("trade-print limit rules", trade_print_limit_rules_apply_to_both_sides());
    check("trade-print causality", trade_print_shares_size_and_preserves_causality());
    check("trade-print source order", trade_print_preserves_source_order_for_equal_times());
    check("trade-print capacity and priority", trade_print_stops_at_capacity_and_keeps_order_priority());
    check("trade-print size states", trade_print_distinguishes_zero_from_unknown());
    check("callback intent batch arbitration", callback_intent_batch_coalesces_arbitrates_and_rechecks_risk());
    check("callback subscriptions", subscriptions_filter_callbacks_without_filtering_execution());
    check("strategy required input capabilities", strategy_input_requirements_are_preflighted());
    check("direct and batch call order", direct_commands_and_batches_follow_callback_call_order());
    check("generated-order capital reservations", generated_order_paths_commit_reservations());
    return passed ? 0 : 1;
} catch (...) {
    std::fputs("Execution replay test threw unexpectedly\n", stderr);
    return 2;
}
