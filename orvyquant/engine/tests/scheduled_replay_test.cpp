#include "orvyquant/engine/headers/engine.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <utility>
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

    /** @brief Reports one boundary around each complete same-time delivery group. */
    bool reports_complete_time_groups_around_same_time_followups() {
        constexpr std::array feed{
                observation(opened, 100),
                observation(opened, 102),
                observation(opened + 1ms, 103),
        };
        std::vector<int> trace;
        const auto prepare = [](const ReplayEvent &, const ReplayContext &) {
            return Result<void, ReplayScheduleError>::success();
        };
        const auto notify = [&](const ReplayEvent &event, const ReplayContext &context) {
            const auto price = static_cast<int>(
                    std::get<MarketEvent>(event.payload()).price.scaled_units());
            trace.push_back(price);
            if (price == 100) {
                return context.schedule(observation(opened, 101));
            }
            return Result<void, ReplayScheduleError>::success();
        };
        const auto validate = [](const ReplayEvent &) {
            return Result<void, ReplayScheduleError>::success();
        };
        const auto boundary = [&](const detail::ReplayTimeGroupPhase phase,
                                  const MarketTimestamp effective_at) {
            const bool before = phase == detail::ReplayTimeGroupPhase::Before;
            if (effective_at == opened) {
                trace.push_back(before ? -1 : -2);
            } else {
                trace.push_back(before ? -3 : -4);
            }
            return Result<void, ReplayScheduleError>::success();
        };

        const auto result = detail::run_scheduled_replay<ReplayScheduleError>(
                feed, prepare, notify, validate, 3, true, nullptr, nullptr, boundary);
        return result && trace == std::vector{-1, 100, 101, 102, -2, -3, 103, -4};
    }

    /** @brief Stops before event delivery when opening a capture boundary fails. */
    bool stops_when_time_group_boundary_fails() {
        constexpr std::array feed{observation(opened, 100)};
        std::size_t callbacks = 0;
        const auto prepare = [](const ReplayEvent &, const ReplayContext &) {
            return Result<void, ReplayScheduleError>::success();
        };
        const auto notify = [&](const ReplayEvent &, const ReplayContext &) {
            ++callbacks;
            return Result<void, ReplayScheduleError>::success();
        };
        const auto validate = [](const ReplayEvent &) {
            return Result<void, ReplayScheduleError>::success();
        };
        const auto boundary = [](const detail::ReplayTimeGroupPhase phase,
                                 const MarketTimestamp) {
            return phase == detail::ReplayTimeGroupPhase::Before
                           ? Result<void, ReplayScheduleError>::failure(
                                     ReplayScheduleError::FeedMergeFailed)
                           : Result<void, ReplayScheduleError>::success();
        };
        const auto result = detail::run_scheduled_replay<ReplayScheduleError>(
                feed, prepare, notify, validate, 0, true, nullptr, nullptr, boundary);
        return !result && result.error() == ReplayScheduleError::FeedMergeFailed && callbacks == 0;
    }

    /** @brief Captures exact interval checkpoints around replay time groups. */
    bool captures_interval_checkpoints_during_scheduled_replay() {
        constexpr auto cadence = 5ns;
        constexpr auto end = opened + 20ns;
        constexpr auto usd = static_cast<CurrencyId>(1);
        const auto schedule = IntervalObservationSchedule::from_interval(cadence, opened);
        if (!schedule) {
            return false;
        }
        const RunMetadata metadata{
                .schema_version = 1,
                .run_id = "capture-interval",
                .engine_version = "test",
                .simulation_start = opened,
                .simulation_end = end,
                .reporting_currency = usd,
                .strategy = {.name = "test-strategy", .version = "1", .configuration = ""},
                .observation_schedule = schedule->descriptor(),
                .policies = {},
                .inputs = {},
        };
        constexpr std::array feed{
                observation(opened + 8ns, 100),
                observation(opened + 13ns, 101),
        };
        std::size_t processed_events = 0;
        std::vector<std::pair<MarketTimestamp, std::size_t>> observed_at;
        struct Provider {
            std::vector<std::pair<MarketTimestamp, std::size_t>> *observed_at;
            const std::size_t *processed_events;

            [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
                observed_at->emplace_back(effective_at, *processed_events);
                return {.effective_at = effective_at,
                        .status = EquityObservationStatus::Incomplete,
                        .reporting_equity = std::nullopt,
                        .components = {{.kind = EquityComponentKind::Cash,
                                        .instrument_id = std::nullopt,
                                        .source_currency = usd,
                                        .source_value = std::nullopt,
                                        .reporting_value = std::nullopt,
                                        .mark = std::nullopt,
                                        .conversion = std::nullopt,
                                        .diagnostic = "no cash snapshot"}}};
            }
        };
        std::size_t callbacks = 0;
        auto captured = replay_scheduled_with_result_capture(
                feed,
                [&](const ReplayEvent &, const ReplayContext &) {
                    ++callbacks;
                    ++processed_events;
                },
                metadata, *schedule,
                Provider{.observed_at = &observed_at, .processed_events = &processed_events}, 2);
        const std::array expected{
                std::pair{opened, std::size_t{0}},
                std::pair{opened, std::size_t{0}},
                std::pair{opened + 5ns, std::size_t{0}},
                std::pair{opened + 10ns, std::size_t{1}},
                std::pair{opened + 15ns, std::size_t{2}},
                std::pair{opened + 20ns, std::size_t{2}},
        };
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        if (outcome.result.completion != SimulationCompletion::Completed ||
            outcome.replay_failure || callbacks != feed.size() ||
            !outcome.result.initial_equity.has_value() ||
            observed_at != std::vector(expected.begin(), expected.end())) {
            return false;
        }
        return outcome.result.observations.size() == expected.size() - 1 &&
               outcome.result.observations.at(2).effective_at == opened + 10ns;
    }

    /** @brief An invalid opening valuation disables all later observation calls. */
    bool stops_observation_scheduling_after_opening_capture_failure() {
        constexpr auto usd = static_cast<CurrencyId>(1);
        constexpr auto end = opened + 10ns;
        const auto schedule = IntervalObservationSchedule::from_interval(1ns, opened);
        if (!schedule) {
            return false;
        }
        const RunMetadata metadata{
                .schema_version = 1,
                .run_id = "capture-invalid-opening",
                .engine_version = "test",
                .simulation_start = opened,
                .simulation_end = end,
                .reporting_currency = usd,
                .strategy = {.name = "test-strategy", .version = "1", .configuration = ""},
                .observation_schedule = schedule->descriptor(),
                .policies = {},
                .inputs = {},
        };
        constexpr std::array feed{observation(opened + 5ns, 100)};
        struct Provider {
            std::size_t *calls;

            [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
                ++*calls;
                const auto returned_at = *calls == 1 ? effective_at + 1ns : effective_at;
                return {.effective_at = returned_at,
                        .status = EquityObservationStatus::Incomplete,
                        .reporting_equity = std::nullopt,
                        .components = {{.kind = EquityComponentKind::Cash,
                                        .instrument_id = std::nullopt,
                                        .source_currency = usd,
                                        .source_value = std::nullopt,
                                        .reporting_value = std::nullopt,
                                        .mark = std::nullopt,
                                        .conversion = std::nullopt,
                                        .diagnostic = "unavailable account snapshot"}}};
            }
        };
        std::size_t calls = 0;
        std::size_t callbacks = 0;
        const auto captured = replay_scheduled_with_result_capture(
                feed, [&](const ReplayEvent &, const ReplayContext &) { ++callbacks; }, metadata,
                *schedule, Provider{.calls = &calls});
        if (!captured) {
            return false;
        }
        const auto &result = captured.value().result;
        return callbacks == feed.size() && calls == 1 &&
               result.capture_status == RunCaptureStatus::Incomplete &&
               result.capture_issue == RunCaptureIssue::InvalidObservation &&
               !result.initial_equity && result.observations.empty();
    }

    /** @brief Aborts before delivering a historical event beyond run end. */
    bool stops_result_capture_at_the_run_end() {
        constexpr auto usd = static_cast<CurrencyId>(1);
        constexpr auto end = opened + 10ns;
        constexpr auto after_end = end + 1ns;
        const EveryEffectiveTimestampObservationSchedule schedule;
        const RunMetadata metadata{
                .schema_version = 1,
                .run_id = "capture-run-end-boundary",
                .engine_version = "test",
                .simulation_start = opened,
                .simulation_end = end,
                .reporting_currency = usd,
                .strategy = {.name = "test-strategy", .version = "1", .configuration = ""},
                .observation_schedule = EveryEffectiveTimestampObservationSchedule::descriptor(),
                .policies = {},
                .inputs = {},
        };
        constexpr std::array feed{observation(opened + 5ns, 100),
                                  observation(after_end, 101)};
        struct Provider {
            CurrencyId currency;

            [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
                return {.effective_at = effective_at,
                        .status = EquityObservationStatus::Incomplete,
                        .reporting_equity = std::nullopt,
                        .components = {{.kind = EquityComponentKind::Cash,
                                        .instrument_id = std::nullopt,
                                        .source_currency = currency,
                                        .source_value = std::nullopt,
                                        .reporting_value = std::nullopt,
                                        .mark = std::nullopt,
                                        .conversion = std::nullopt,
                                        .diagnostic = "no account snapshot"}}};
            }
        };
        std::size_t callbacks = 0;
        const auto captured = replay_scheduled_with_result_capture(
                feed, [&](const ReplayEvent &, const ReplayContext &) { ++callbacks; }, metadata,
                schedule, Provider{usd});
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        const auto *const failure = outcome.replay_failure.has_value()
                                            ? std::get_if<ReplayScheduleError>(
                                                      &*outcome.replay_failure)
                                            : nullptr;
        return callbacks == 1 && failure != nullptr &&
               *failure == ReplayScheduleError::OutsideRunInterval &&
               outcome.result.completion == SimulationCompletion::Aborted &&
               outcome.result.failure && outcome.result.failure->effective_at == after_end &&
               outcome.result.observations.size() == 1 &&
               outcome.result.observations.at(0).effective_at == opened + 5ns;
    }

    /** @brief A callback exception returns an aborted result with prior samples. */
    bool preserves_observation_prefix_when_callback_throws() {
        constexpr auto usd = static_cast<CurrencyId>(1);
        constexpr auto end = opened + 10ns;
        const EveryEffectiveTimestampObservationSchedule schedule;
        const RunMetadata metadata{
                .schema_version = 1,
                .run_id = "capture-aborted-prefix",
                .engine_version = "test",
                .simulation_start = opened,
                .simulation_end = end,
                .reporting_currency = usd,
                .strategy = {.name = "test-strategy", .version = "1", .configuration = ""},
                .observation_schedule = EveryEffectiveTimestampObservationSchedule::descriptor(),
                .policies = {},
                .inputs = {},
        };
        constexpr std::array feed{observation(opened, 100), observation(end, 101)};
        std::vector<MarketTimestamp> observed_at;
        struct Provider {
            std::vector<MarketTimestamp> *observed_at;

            [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
                observed_at->push_back(effective_at);
                return {.effective_at = effective_at,
                        .status = EquityObservationStatus::Incomplete,
                        .reporting_equity = std::nullopt,
                        .components = {{.kind = EquityComponentKind::Cash,
                                        .instrument_id = std::nullopt,
                                        .source_currency = usd,
                                        .source_value = std::nullopt,
                                        .reporting_value = std::nullopt,
                                        .mark = std::nullopt,
                                        .conversion = std::nullopt,
                                        .diagnostic = "no cash snapshot"}}};
            }
        };
        std::size_t callbacks = 0;
        const auto captured = replay_scheduled_with_result_capture(
                feed,
                [&](const ReplayEvent &, const ReplayContext &) {
                    if (++callbacks == 2) {
                        throw std::runtime_error("strategy failed");
                    }
                },
                metadata, schedule, Provider{.observed_at = &observed_at});
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        return outcome.result.completion == SimulationCompletion::Aborted &&
               outcome.result.has_consistent_completion() && !outcome.replay_failure &&
               outcome.result.failure.has_value() &&
               outcome.result.failure->effective_at == end &&
               outcome.result.failure->callback == "event callback" &&
               outcome.result.observations.size() == 1 &&
               outcome.result.observations.at(0).effective_at == opened &&
               outcome.result.initial_equity.has_value() &&
               observed_at == std::vector<MarketTimestamp>{opened, opened};
    }

    /** @brief An out-of-order row is recorded as the aborted run's failure point. */
    bool reports_the_rejected_historical_event_location() {
        constexpr auto usd = static_cast<CurrencyId>(1);
        constexpr auto end = opened + 20ns;
        const FinalOnlyObservationSchedule schedule;
        const RunMetadata metadata{
                .schema_version = 1,
                .run_id = "capture-out-of-order-feed",
                .engine_version = "test",
                .simulation_start = opened,
                .simulation_end = end,
                .reporting_currency = usd,
                .strategy = {.name = "test-strategy", .version = "1", .configuration = ""},
                .observation_schedule = FinalOnlyObservationSchedule::descriptor(),
                .policies = {},
                .inputs = {},
        };
        constexpr auto later = opened + 10ns;
        constexpr auto earlier = opened + 9ns;
        constexpr std::array feed{observation(later, 100), observation(earlier, 99)};
        struct Provider {
            CurrencyId currency;

            [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
                return {.effective_at = effective_at,
                        .status = EquityObservationStatus::Incomplete,
                        .reporting_equity = std::nullopt,
                        .components = {{.kind = EquityComponentKind::Cash,
                                        .instrument_id = std::nullopt,
                                        .source_currency = currency,
                                        .source_value = std::nullopt,
                                        .reporting_value = std::nullopt,
                                        .mark = std::nullopt,
                                        .conversion = std::nullopt,
                                        .diagnostic = "no cash snapshot"}}};
            }
        };
        std::size_t callbacks = 0;
        const auto captured = replay_scheduled_with_result_capture(
                feed, [&](const ReplayEvent &, const ReplayContext &) { ++callbacks; }, metadata,
                schedule, Provider{.currency = usd});
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        const auto *const failure = outcome.replay_failure.has_value()
                                            ? std::get_if<ReplayScheduleError>(
                                                      &*outcome.replay_failure)
                                            : nullptr;
        return callbacks == 1 && failure != nullptr &&
               *failure == ReplayScheduleError::BeforeCurrentTime &&
               outcome.result.completion == SimulationCompletion::Aborted &&
               outcome.result.failure.has_value() &&
               outcome.result.failure->event_index == 1 &&
               outcome.result.failure->effective_at == earlier &&
               outcome.result.failure->callback == "scheduled replay" &&
               outcome.result.has_consistent_completion();
    }

    bool fills_at_adjacent_open(const bool include_opening) {
        constexpr auto boundary = opened + 1min;
        constexpr auto close = boundary + 1min;
        constexpr auto previous_interval = BarInterval::from_bounds(opened, boundary).value();
        constexpr auto next_interval = BarInterval::from_bounds(boundary, close).value();
        constexpr auto price = [](int units) { return Price::from_scaled_units(units).value(); };
        constexpr OhlcBar previous_bar{
            .open = price(100), .high = price(103), .low = price(99), .close = price(101), .volume = {},
        };
        constexpr OhlcBar next_bar{
            .open = price(102), .high = price(105), .low = price(98), .close = price(104), .volume = {},
        };
        constexpr auto previous = BarEvent::from_observation(
            instrument, previous_interval, boundary, previous_bar).value();
        constexpr BarOpenEvent opening{.starts_at = boundary, .price = price(102), .instrument_id = instrument};
        constexpr BarOpenEvent other_opening{
            .starts_at = boundary, .price = price(999), .instrument_id = InstrumentId{43},
        };
        constexpr auto completed = BarEvent::from_observation(instrument, next_interval, close, next_bar).value();
        static_assert(!ReplayEvent::from_payload(completed, boundary));

        std::vector feed{
            ReplayEvent::from_payload(previous, boundary).value(),
            ReplayEvent::from_payload(other_opening, boundary).value(),
        };
        if (include_opening) {
            feed.push_back(ReplayEvent::from_payload(opening, boundary).value());
        }
        feed.push_back(ReplayEvent::from_payload(completed, close).value());

        constexpr OrderSubmissionId key{.sequence = 1, .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId opening_key{.sequence = 2, .submitter = OrderSubmitterId{1}};
        constexpr auto request = OrderRequest::market(
            instrument, OrderSide::Buy, Quantity::from_scaled_units(1).value()).value();
        OrderSubmissions orders;
        std::optional<OrderId> accepted_order;
        std::optional<OrderId> opening_order;
        std::vector<int> trace;
        bool valid = true;

        const auto result = replay_scheduled(feed, [&](const ReplayEvent& event, const ReplayContext& context) {
            if (const auto* bar = std::get_if<BarEvent>(&event.payload())) {
                if (bar->interval().end() == boundary) {
                    trace.push_back(1);
                    const auto receipt = orders.submit(key, request, [](const OrderRequest&) { return true; });
                    const auto update = orders.order_update(key, boundary);
                    if (receipt) {
                        accepted_order = receipt.value().order_id;
                    }
                    valid = valid && event.available_at() == boundary &&
                            bar->bar().close.scaled_units() == 101 &&
                            accepted_order && update &&
                            context.schedule(ReplayEvent::from_payload(*update, boundary).value()).has_value();
                } else {
                    trace.push_back(6);
                    valid = valid && event.available_at() == close &&
                            bar->bar().high.scaled_units() == 105 &&
                            bar->bar().low.scaled_units() == 98 &&
                            bar->bar().close.scaled_units() == 104;
                }
            } else if (const auto* update = std::get_if<OrderUpdate>(&event.payload())) {
                trace.push_back(2);
                valid = valid && event.available_at() == boundary &&
                        update->effective_at() == boundary && update->order_id() == accepted_order;
            } else if (const auto* open = std::get_if<BarOpenEvent>(&event.payload())) {
                const auto cutoff = orders.acceptance_cutoff();
                const auto order = accepted_order ? orders.find(*accepted_order) : std::nullopt;
                if (!order) {
                    valid = false;
                    return;
                }
                const auto fill = next_bar_open_fill(event, *order, boundary, cutoff, ExecutionId{1});
                if (open->instrument_id != instrument) {
                    trace.push_back(3);
                    valid = valid && !fill && order->open_quantity().scaled_units() == 1;
                    return;
                }

                trace.push_back(4);
                if (!fill) {
                    valid = false;
                    return;
                }
                const auto applied = orders.apply_fill(*fill);
                valid = valid && applied && applied.value() == FillApplication::Applied &&
                        context.schedule(ReplayEvent::from_payload(*fill, boundary).value()).has_value();

                // Simulate a strategy submitting another market order after seeing the opening price.
                if (open->price.scaled_units() == 102) {
                    const auto receipt = orders.submit(opening_key, request, [](const OrderRequest&) { return true; });
                    if (receipt) {
                        opening_order = receipt.value().order_id;
                    }
                }
                const auto late = opening_order ? orders.find(*opening_order) : std::nullopt;
                valid = valid && late &&
                        !next_bar_open_fill(event, *late, boundary, cutoff, ExecutionId{2});
            } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                trace.push_back(5);
                valid = valid && event.available_at() == boundary && fill->executed_at() == boundary &&
                        fill->instrument_id() == instrument && fill->side() == OrderSide::Buy &&
                        fill->price().scaled_units() == 102 && fill->quantity().scaled_units() == 1;
            } else {
                valid = false;
            }
        }, 1);
        const auto order = accepted_order ? orders.find(*accepted_order) : std::nullopt;
        const auto expected_trace = include_opening ? std::vector{1, 2, 3, 4, 5, 6} : std::vector{1, 2, 3, 6};
        const auto expected_status = include_opening ? OrderStatus::Filled : OrderStatus::Working;
        const auto late = opening_order ? orders.find(*opening_order) : std::nullopt;
        return valid && result && order && order->status() == expected_status && trace == expected_trace &&
               (late ? include_opening && late->open_quantity().scaled_units() == 1 : !include_opening);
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

    /**
     * @brief Equal-time feed heads follow the declared priority while each feed retains row order.
     */
    bool merges_feeds_by_availability_and_declared_priority() {
        const std::array first{observation(opened, 100), observation(opened + 1ms, 101)};
        const std::array second{observation(opened, 200), observation(opened + 1ms, 201)};
        auto merged = merge_replay_feeds(first, second);
        static_assert(ReplayEventRange<decltype(merged)>);
        static_assert(std::ranges::input_range<decltype(merged)>);
        static_assert(!std::ranges::forward_range<decltype(merged)>);

        std::vector<int> prices;
        std::vector<ReplayFeedPosition> sources;
        std::vector<std::uint64_t> sequences;
        bool valid = true;
        const auto result = replay_scheduled(merged, [&](const ReplayEvent& event, const ReplayContext& context) {
            const auto& metadata = context.metadata();
            valid = valid && metadata.declared_feed_order.size() == 2 &&
                    metadata.declared_feed_order[0] == ReplayFeedId{0} &&
                    metadata.declared_feed_order[1] == ReplayFeedId{1} && metadata.source.has_value();
            const auto& market = std::get<MarketEvent>(event.payload());
            prices.push_back(static_cast<int>(market.price.scaled_units()));
            sources.push_back(*metadata.source);
            sequences.push_back(metadata.processing_sequence);
        });
        return valid && result && prices == std::vector{100, 200, 101, 201} &&
               sources == std::vector{ReplayFeedPosition{ReplayFeedId{0}, 0},
                                      ReplayFeedPosition{ReplayFeedId{1}, 0},
                                      ReplayFeedPosition{ReplayFeedId{0}, 1},
                                      ReplayFeedPosition{ReplayFeedId{1}, 1}} &&
               sequences == std::vector<std::uint64_t>{0, 1, 2, 3} && !merged.merge_error();
    }

    /**
     * @brief Strict and custom policies report unresolved ties or choose only a tied feed.
     */
    bool handles_ambiguous_and_custom_feed_ordering() {
        const std::array first{observation(opened, 100)};
        const std::array second{observation(opened, 200)};
        auto strict = merge_replay_feeds(RejectAmbiguousReplayFeedOrder{}, first, second);
        std::size_t strict_callbacks = 0;
        const auto rejected = replay_scheduled(strict, [&](const ReplayEvent&, const ReplayContext&) {
            ++strict_callbacks;
        });
        if (rejected || rejected.error() != ReplayScheduleError::FeedMergeFailed || strict_callbacks != 0 ||
            !strict.merge_error() || strict.merge_error()->issue != ReplayFeedMergeIssue::AmbiguousTie ||
            strict.merge_error()->competing_feeds != 2) {
            return false;
        }

        const auto prefer_last = [](const std::span<const ReplayFeedHead> heads) noexcept
            -> std::optional<ReplayFeedId> {
            return heads.empty() ? std::nullopt : std::optional{heads.back().position.feed};
        };
        auto custom = merge_replay_feeds(prefer_last, first, second);
        std::vector<int> prices;
        const auto selected = replay_scheduled(custom, [&](const ReplayEvent& event, const ReplayContext&) {
            prices.push_back(static_cast<int>(std::get<MarketEvent>(event.payload()).price.scaled_units()));
        });
        if (!selected || prices != std::vector{200, 100}) {
            return false;
        }

        const auto invalid_choice = [](std::span<const ReplayFeedHead>) noexcept
            -> std::optional<ReplayFeedId> { return ReplayFeedId{77}; };
        auto invalid = merge_replay_feeds(invalid_choice, first, second);
        const auto invalid_result = replay_scheduled(invalid, [](const ReplayEvent&, const ReplayContext&) {});
        return !invalid_result && invalid_result.error() == ReplayScheduleError::FeedMergeFailed &&
               invalid.merge_error() &&
               invalid.merge_error()->issue == ReplayFeedMergeIssue::InvalidPolicyChoice;
    }

    /**
     * @brief A feed regression stops before the regressing row reaches replay callbacks.
     */
    bool rejects_a_feed_availability_regression() {
        const std::array feed{observation(opened + 1ms, 101), observation(opened, 100)};
        auto merged = merge_replay_feeds(feed);
        std::vector<int> prices;
        const auto result = replay_scheduled(merged, [&](const ReplayEvent& event, const ReplayContext&) {
            prices.push_back(static_cast<int>(std::get<MarketEvent>(event.payload()).price.scaled_units()));
        });
        return !result && result.error() == ReplayScheduleError::FeedMergeFailed &&
               prices == std::vector{101} && merged.merge_error() &&
               merged.merge_error()->issue == ReplayFeedMergeIssue::AvailabilityRegression &&
               merged.merge_error()->source == ReplayFeedPosition{ReplayFeedId{0}, 1};
    }

    /**
     * @brief A zero-latency fill report reaches strategy before the tied market callback.
     */
    bool delivers_fill_report_before_the_matching_market_callback() {
        const std::array first{observation(opened, 100)};
        const std::array second{observation(opened, 101)};
        auto merged = merge_replay_feeds(first, second);
        constexpr OrderSubmissionId key{.sequence = 1, .submitter = OrderSubmitterId{1}};
        constexpr auto request = OrderRequest::market(
            instrument, OrderSide::Buy, Quantity::from_scaled_units(1).value()).value();
        OrderSubmissions orders;
        std::vector<char> callbacks;
        bool valid = true;
        const auto fill_at_observation = [](const ReplayEvent& event, const WorkingOrder& order,
                                             MarketTimestamp, OrderAcceptanceCutoff, ExecutionId execution) {
            const auto* market = std::get_if<MarketEvent>(&event.payload());
            if (!market) {
                return std::optional<Fill>{};
            }
            return Fill::from_execution(execution, order.id(), market->instrument_id, order.request().side(),
                                        market->price, order.open_quantity(), event.available_at());
        };

        const auto result = replay_with_execution(merged, fill_at_observation,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                const auto timing = context.report_delivery_timing();
                if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                    return;
                }
                const auto& metadata = context.metadata();
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    callbacks.push_back('F');
                    const auto order = context.order(fill->order_id());
                    valid = valid && !metadata.source && order && order->status() == OrderStatus::Filled;
                    return;
                }
                const auto source = metadata.source;
                const auto price = std::get<MarketEvent>(event.payload()).price.scaled_units();
                if (price == 100) {
                    callbacks.push_back('A');
                    valid = valid && source == ReplayFeedPosition{ReplayFeedId{0}, 0} &&
                            context.submit(key, request).has_value();
                } else {
                    callbacks.push_back('B');
                    valid = valid && source == ReplayFeedPosition{ReplayFeedId{1}, 0};
                }
            });
        return result && valid && callbacks == std::vector{'A', 'F', 'B'};
    }

}  // namespace

int main() {
    if (!interleaves_followups_and_preserves_ties()) {
        std::fputs("Scheduled replay broke generated-event ordering\n", stderr);
        return 1;
    }
    if (!reports_complete_time_groups_around_same_time_followups() ||
        !stops_when_time_group_boundary_fails()) {
        std::fputs("Scheduled replay broke complete time-group boundaries\n", stderr);
        return 1;
    }
    if (!captures_interval_checkpoints_during_scheduled_replay() ||
        !stops_observation_scheduling_after_opening_capture_failure() ||
        !stops_result_capture_at_the_run_end() ||
        !preserves_observation_prefix_when_callback_throws() ||
        !reports_the_rejected_historical_event_location()) {
        std::fputs("Scheduled replay broke result capture boundaries\n", stderr);
        return 1;
    }
    if (!fills_at_adjacent_open(true) || !fills_at_adjacent_open(false)) {
        std::fputs("Scheduled replay broke adjacent-bar opening order\n", stderr);
        return 1;
    }
    if (!delivers_same_time_followup_before_reading_the_next_row()) {
        std::fputs("Scheduled replay read ahead before a same-time follow-up\n", stderr);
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
    if (!merges_feeds_by_availability_and_declared_priority() ||
        !handles_ambiguous_and_custom_feed_ordering() || !rejects_a_feed_availability_regression()) {
        std::fputs("Scheduled replay broke multi-feed ordering or metadata\n", stderr);
        return 1;
    }
    if (!delivers_fill_report_before_the_matching_market_callback()) {
        std::fputs("Execution replay delivered a same-time fill after its market callback\n", stderr);
        return 1;
    }
}
