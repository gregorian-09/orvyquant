#ifndef ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP
#define ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/capital_reservation_book.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/execution/execution_policy_bundle.hpp"
#include "orvyquant/domain/headers/market_data/depth_book.hpp"
#include "orvyquant/domain/headers/market_data/depth_frame.hpp"
#include "orvyquant/domain/headers/market_data/quote_quality.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_group.hpp"
#include "orvyquant/domain/headers/orders/intent_arbitration.hpp"
#include "orvyquant/domain/headers/orders/intent_coalescing.hpp"
#include "orvyquant/domain/headers/orders/order_replacement.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/orders/order_validation.hpp"
#include "orvyquant/domain/headers/orders/target_child_replacement.hpp"
#include "orvyquant/domain/headers/replay/replay_capabilities.hpp"
#include "orvyquant/domain/headers/replay/replay_feed_merge.hpp"
#include "orvyquant/domain/headers/replay/report_delivery.hpp"
#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"
#include "orvyquant/domain/headers/results/run_result_capture.hpp"
#include "orvyquant/domain/headers/results/run_result_sink.hpp"
#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"
#include "orvyquant/engine/headers/instrument_lifecycle_replay.hpp"
#include "orvyquant/engine/headers/risk_admission.hpp"
#include "orvyquant/engine/headers/strategy/strategy_input_requirements.hpp"
#include "orvyquant/engine/headers/strategy/strategy_subscriptions.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Dispatches events in caller-supplied order. The caller schedules their
    /// delivery.
    template <std::ranges::input_range Events, typename Handler>
        requires std::invocable<Handler &, std::ranges::range_reference_t<Events>>
    void replay(Events &&events,       // NOLINT(cppcoreguidelines-missing-std-forward):
                                       // range is traversed in place.
                Handler &&handle_event // NOLINT(cppcoreguidelines-missing-std-forward):
                                       // range and callback are reused as lvalues.
    ) {
        for (auto &&event : events) {
            std::invoke(handle_event, std::forward<decltype(event)>(event));
        }
    }

    /// Lets a replay handler schedule follow-up events on the same simulation
    /// clock.
    class ReplayContext {
    public:
        /// Borrows the scheduler for the lifetime of this context.
        explicit ReplayContext(ReplayScheduler &scheduler,
                               const ReplayDispatchMetadata &metadata = {}) noexcept
            : metadata_{metadata}, scheduler_{scheduler} {}
        ReplayContext(const ReplayContext &) = delete;
        ReplayContext &operator=(const ReplayContext &) = delete;
        ReplayContext(ReplayContext &&) = delete;
        ReplayContext &operator=(ReplayContext &&) = delete;
        ~ReplayContext() = default;

        /**
         * @brief Returns the feed order, source row, and run-local sequence metadata.
         * @return A borrowed view valid for the current replay call.
         */
        [[nodiscard]] const ReplayDispatchMetadata &metadata() const noexcept {
            return metadata_;
        }

        /// Returns the availability time of the event currently being processed.
        [[nodiscard]] std::optional<MarketTimestamp> current_time() const noexcept {
            return scheduler_.now();
        }

        /**
         * @brief Schedules a follow-up at its availability time.
         * @param event Event to copy. Keep it alive and unchanged until the call
         * returns. Arrays borrowed by a `DepthFrame` must stay valid and unchanged
         *              through the scheduled delivery.
         * @return Success or the scheduler's rejection. The handler decides how to
         * respond.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If pending storage cannot grow beyond its limit.
         */
        [[nodiscard]] Result<void, ReplayScheduleError>
        schedule(const ReplayEvent &event) const {
            return scheduler_.schedule(event);
        }

        /// Reserves queue space so a later no-throw transaction finalizer can
        /// schedule events.
        [[nodiscard]] Result<void, ReplayScheduleError>
        reserve_pending_additional(const std::size_t additional) const {
            return scheduler_.reserve_pending_additional(additional);
        }

        /**
         * @brief Removes events queued by a transaction that later rolled back.
         * @param predicate Nonthrowing event selector.
         * @return Number removed, or a scheduler mutation error.
         */
        template <typename Predicate>
            requires std::is_nothrow_invocable_r_v<bool, const Predicate &, const ReplayEvent &>
        [[nodiscard]] Result<std::size_t, ReplayScheduleError>
        remove_pending_if(Predicate &&predicate) const {
            return scheduler_.remove_pending_if(std::forward<Predicate>(predicate));
        }

    private:
        ReplayDispatchMetadata metadata_;
        ReplayScheduler &scheduler_;
    };

    namespace detail {

        /// Sets a boolean guard for a scope and clears it when the scope ends.
        class BooleanFlagReset {
        public:
            explicit BooleanFlagReset(bool &active) noexcept : active_{&active} {
                *active_ = true;
            }
            BooleanFlagReset(const BooleanFlagReset &) = delete;
            BooleanFlagReset &operator=(const BooleanFlagReset &) = delete;
            BooleanFlagReset(BooleanFlagReset &&) = delete;
            BooleanFlagReset &operator=(BooleanFlagReset &&) = delete;
            ~BooleanFlagReset() noexcept { *active_ = false; }

        private:
            bool *active_;
        };

        /// Phase reported when replay enters or leaves one complete event-time group.
        enum class ReplayTimeGroupPhase : std::uint8_t { Before,
                                                         After };

        template <typename Error, ReplayEventRange Events, typename Prepare,
                  typename Notify, typename ValidateHistorical,
                  typename Finish = std::nullptr_t, typename Start = std::nullptr_t,
                  typename Boundary = std::nullptr_t,
                  typename HistoricalInputObserver = std::nullptr_t>
        [[nodiscard]] Result<void, Error> run_scheduled_replay(
                Events &&events,         // NOLINT(cppcoreguidelines-missing-std-forward):
                                         // range is traversed in place.
                Prepare &&prepare_event, // NOLINT(cppcoreguidelines-missing-std-forward):
                                         // callback is reused for each event.
                Notify &&
                        notify_event,                     // NOLINT(cppcoreguidelines-missing-std-forward):
                                                          // run-scoped inputs and callbacks are reused as lvalues.
                ValidateHistorical &&validate_historical, // NOLINT(cppcoreguidelines-missing-std-forward):
                                                          // historical validator is reused
                                                          // for every source event.
                const std::size_t pending_capacity,
                const bool defer_observation_callbacks = true,
                Finish &&finish = // NOLINT(cppcoreguidelines-missing-std-forward):
                                  // finalizer is borrowed until replay completes.
                nullptr,
                Start &&start = // NOLINT(cppcoreguidelines-missing-std-forward):
                                // start hook is invoked once after scheduler setup.
                nullptr,
                Boundary &&boundary = // NOLINT(cppcoreguidelines-missing-std-forward):
                                      // boundary observer is reused for each time group.
                nullptr,
                HistoricalInputObserver &&historical_input_observer = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                                      // observer is reused for each input row.
                nullptr) {
            using Outcome = Result<void, Error>;
            ReplayScheduler scheduler;
            if (const auto reserved = scheduler.reserve_pending(pending_capacity);
                !reserved) {
                return Outcome::failure(Error{reserved.error()});
            }

            static constexpr std::array single_feed_order{ReplayFeedId{0}};
            const std::span<const ReplayFeedId> feed_order = [&] {
                if constexpr (ReplayFeedMergeRange<std::remove_reference_t<Events>>) {
                    return events.declared_feed_order();
                } else {
                    return std::span<const ReplayFeedId>{single_feed_order};
                }
            }();

            struct DeferredCallback {
                ScheduledReplayEvent scheduled;
                ReplayDispatchMetadata metadata;
            };
            std::vector<DeferredCallback> deferred_callbacks;
            deferred_callbacks.reserve(pending_capacity);
            std::uint64_t next_processing_sequence = 0;
            bool processing_sequence_exhausted = false;
            std::optional<MarketTimestamp> open_time_group;

            const auto feed_error =
                    [](const ReplayFeedMergeDiagnostic &diagnostic) -> Outcome {
                if constexpr (std::constructible_from<Error, ReplayFeedMergeDiagnostic>) {
                    return Outcome::failure(Error{diagnostic});
                } else {
                    return Outcome::failure(Error{ReplayScheduleError::FeedMergeFailed});
                }
            };

            const auto make_metadata =
                    [&](const std::optional<ReplayFeedPosition> &source)
                    -> std::optional<ReplayDispatchMetadata> {
                if (processing_sequence_exhausted) {
                    return std::nullopt;
                }
                const auto sequence = next_processing_sequence;
                if (next_processing_sequence == std::numeric_limits<std::uint64_t>::max()) {
                    processing_sequence_exhausted = true;
                } else {
                    ++next_processing_sequence;
                }
                return ReplayDispatchMetadata{.declared_feed_order = feed_order,
                                              .source = source,
                                              .processing_sequence = sequence};
            };

            const auto notify_boundary = [&](const ReplayTimeGroupPhase phase,
                                             const MarketTimestamp effective_at) -> Outcome {
                if constexpr (std::same_as<std::remove_cvref_t<Boundary>, std::nullptr_t>) {
                    static_cast<void>(phase);
                    static_cast<void>(effective_at);
                    return Outcome::success();
                } else {
                    return std::invoke(boundary, phase, effective_at);
                }
            };
            const auto notify_historical_input = [&](const ReplayEvent &event) -> Outcome {
                if constexpr (std::same_as<std::remove_cvref_t<HistoricalInputObserver>,
                                           std::nullptr_t>) {
                    static_cast<void>(event);
                    return Outcome::success();
                } else {
                    return std::invoke(historical_input_observer, event);
                }
            };

            const auto deliver_chain = [&](const ScheduledReplayEvent &first) -> Outcome {
                const auto effective_at = first.event.available_at();
                if (open_time_group && *open_time_group != effective_at) {
                    if (const auto ended = notify_boundary(ReplayTimeGroupPhase::After,
                                                           *open_time_group);
                        !ended) {
                        return ended;
                    }
                    open_time_group.reset();
                }
                if (!open_time_group) {
                    if (const auto started = notify_boundary(ReplayTimeGroupPhase::Before,
                                                             effective_at);
                        !started) {
                        return started;
                    }
                    open_time_group = effective_at;
                }
                deferred_callbacks.clear();
                std::size_t next_callback = 0;
                const auto callback_limit = first.event.available_at();
                const auto is_observation = [](const ReplayEvent &event) noexcept {
                    const auto &payload = event.payload();
                    return std::holds_alternative<MarketEvent>(payload) ||
                           std::holds_alternative<BarEvent>(payload) ||
                           std::holds_alternative<BarOpenEvent>(payload) ||
                           std::holds_alternative<QuoteEvent>(payload) ||
                           std::holds_alternative<TradePrintEvent>(payload) ||
                           std::holds_alternative<DepthFrame>(payload);
                };

                const auto prepare_one =
                        [&](const ScheduledReplayEvent &scheduled) -> Outcome {
                    const auto metadata = make_metadata(scheduled.source);
                    if (!metadata) {
                        return feed_error(ReplayFeedMergeDiagnostic{
                                .issue = ReplayFeedMergeIssue::ProcessingSequenceExhausted,
                                .available_at = scheduled.event.available_at(),
                                .source = scheduled.source,
                                .competing_feeds = 0});
                    }
                    const ReplayContext context{scheduler, *metadata};
                    const bool defer_callback =
                            defer_observation_callbacks && is_observation(scheduled.event);
                    if (defer_callback) {
                        // Allocate notification storage before preparation can commit state.
                        deferred_callbacks.push_back(DeferredCallback{scheduled, *metadata});
                    }
                    if (const auto prepared =
                                std::invoke(prepare_event, scheduled.event, context);
                        !prepared) {
                        return prepared;
                    }
                    if (defer_callback) {
                        return Outcome::success();
                    }
                    return std::invoke(notify_event, scheduled.event, context);
                };

                if (const auto prepared = prepare_one(first); !prepared) {
                    return prepared;
                }

                while (true) {
                    const auto next_time = scheduler.next_available_at();
                    if (next_time && *next_time <= callback_limit) {
                        if (const auto next = scheduler.pop_next_with_source()) {
                            if (const auto prepared = prepare_one(*next); !prepared) {
                                return prepared;
                            }
                            continue;
                        }
                    }

                    if (next_callback == deferred_callbacks.size()) {
                        break;
                    }
                    const auto frame = deferred_callbacks[next_callback++];
                    const ReplayContext context{scheduler, frame.metadata};
                    if (const auto notified =
                                std::invoke(notify_event, frame.scheduled.event, context);
                        !notified) {
                        return notified;
                    }
                }
                return Outcome::success();
            };

            std::deque<ScheduledReplayEvent> deferred_cancellations;
            const auto deliver_through = [&](const MarketTimestamp limit,
                                             const bool defer_cancellation_at_limit = false)
                    -> Outcome {
                while (true) {
                    const auto next_time = scheduler.next_available_at();
                    const auto deferred_time = deferred_cancellations.empty()
                                                       ? std::optional<MarketTimestamp>{}
                                                       : std::optional<MarketTimestamp>{
                                                                 deferred_cancellations.at(0)
                                                                         .event.available_at()};
                    if (open_time_group &&
                        (!next_time || *next_time != *open_time_group) &&
                        (!deferred_time || *deferred_time != *open_time_group) &&
                        !(defer_cancellation_at_limit && *open_time_group == limit)) {
                        if (const auto ended = notify_boundary(ReplayTimeGroupPhase::After,
                                                               *open_time_group);
                            !ended) {
                            return ended;
                        }
                        open_time_group.reset();
                        continue;
                    }
                    const bool deferred_is_due =
                            deferred_time &&
                            (*deferred_time < limit ||
                             (*deferred_time == limit && !defer_cancellation_at_limit));
                    if (!deferred_cancellations.empty() &&
                        (!next_time ||
                         *deferred_time < *next_time) &&
                        deferred_is_due) {
                        if (const auto delivered =
                                    deliver_chain(deferred_cancellations.at(0));
                            !delivered) {
                            return delivered;
                        }
                        deferred_cancellations.pop_front();
                        continue;
                    }
                    if (!next_time || *next_time > limit) {
                        break;
                    }
                    const auto next = scheduler.pop_next_with_source();
                    if (!next) {
                        break;
                    }
                    const auto *control =
                            std::get_if<ReplayControlEvent>(&next->event.payload());
                    if (control != nullptr &&
                        control->kind() == ReplayControlKind::CancellationEffectiveness) {
                        deferred_cancellations.push_back(*next);
                        continue;
                    }
                    if (const auto delivered = deliver_chain(*next); !delivered) {
                        return delivered;
                    }
                }
                return Outcome::success();
            };

            if constexpr (!std::same_as<std::remove_cvref_t<Start>, std::nullptr_t>) {
                std::invoke(start);
            }

            auto row = std::ranges::begin(events);
            const auto end = std::ranges::end(events);
            std::uint64_t historical_row = 0;
            bool historical_row_exhausted = false;
            std::optional<MarketTimestamp> previous_historical_time;
            for (; row != end; ++row) {
                // A temporary feed proxy may own the event it exposes.
                auto &&entry = *row;
                ReplayFeedPosition source{.feed = ReplayFeedId{0}, .row = historical_row};
                bool row_sequence_exhausted = false;
                if constexpr (requires {
                                  {
                                      entry.source_position()
                                  } -> std::same_as<ReplayFeedPosition>;
                              }) {
                    source = entry.source_position();
                } else {
                    row_sequence_exhausted = historical_row_exhausted;
                }
                const ReplayEvent &historical = std::forward<decltype(entry)>(entry);
                const auto historical_time = historical.available_at();
                if (auto observed = notify_historical_input(historical); !observed) {
                    if constexpr (!std::same_as<std::remove_cvref_t<HistoricalInputObserver>,
                                                std::nullptr_t>) {
                        if (previous_historical_time) {
                            if (const auto completed =
                                        deliver_through(*previous_historical_time);
                                !completed) {
                                return completed;
                            }
                        }
                        return notify_historical_input(historical);
                    }
                    return observed;
                }
                if (auto valid = std::invoke(validate_historical, historical);
                    !valid) {
                    if constexpr (!std::same_as<std::remove_cvref_t<HistoricalInputObserver>,
                                                std::nullptr_t>) {
                        if (previous_historical_time) {
                            if (const auto completed =
                                        deliver_through(*previous_historical_time);
                                !completed) {
                                return completed;
                            }
                        }
                        if (const auto restored = notify_historical_input(historical); !restored) {
                            return restored;
                        }
                    }
                    return valid;
                }
                if (const auto now = scheduler.now(); now && historical_time < *now) {
                    return Outcome::failure(Error{ReplayScheduleError::BeforeCurrentTime});
                }
                if (previous_historical_time &&
                    historical_time > *previous_historical_time) {
                    if (const auto delivered = deliver_through(*previous_historical_time);
                        !delivered) {
                        return delivered;
                    }
                }
                if (const auto delivered = deliver_through(historical_time, true); !delivered) {
                    return delivered;
                }
                if (row_sequence_exhausted) {
                    return feed_error(ReplayFeedMergeDiagnostic{
                            .issue = ReplayFeedMergeIssue::RowSequenceExhausted,
                            .available_at = historical_time,
                            .source = source,
                            .competing_feeds = 0});
                }
                if (const auto queued = scheduler.schedule(historical, source); !queued) {
                    return Outcome::failure(Error{queued.error()});
                }
                if (const auto delivered = deliver_through(historical_time, true); !delivered) {
                    return delivered;
                }
                previous_historical_time = historical_time;
                if constexpr (!requires {
                                  {
                                      entry.source_position()
                                  } -> std::same_as<ReplayFeedPosition>;
                              }) {
                    if (historical_row == std::numeric_limits<std::uint64_t>::max()) {
                        historical_row_exhausted = true;
                    } else {
                        ++historical_row;
                    }
                }
            }

            if constexpr (ReplayFeedMergeRange<std::remove_reference_t<Events>>) {
                if (const auto &error = events.merge_error(); error) {
                    return feed_error(*error);
                }
            }

            if (previous_historical_time) {
                if (const auto delivered = deliver_through(*previous_historical_time);
                    !delivered) {
                    return delivered;
                }
            }

            while (const auto next_time = scheduler.next_available_at()) {
                if (const auto delivered = deliver_through(*next_time); !delivered) {
                    return delivered;
                }
            }

            if constexpr (!std::same_as<std::remove_cvref_t<Finish>, std::nullptr_t>) {
                const auto metadata = make_metadata(std::nullopt);
                if (!metadata) {
                    return feed_error(ReplayFeedMergeDiagnostic{
                            .issue = ReplayFeedMergeIssue::ProcessingSequenceExhausted,
                            .available_at = scheduler.now().value_or(MarketTimestamp{}),
                            .source = std::nullopt,
                            .competing_feeds = 0});
                }
                const ReplayContext context{scheduler, *metadata};
                if (const auto finished = std::invoke(finish, scheduler.now(), context);
                    !finished) {
                    return finished;
                }
                while (const auto next_time = scheduler.next_available_at()) {
                    if (const auto delivered = deliver_through(*next_time); !delivered) {
                        return delivered;
                    }
                }
            }
            return Outcome::success();
        }

        template <typename Error, ReplayEventRange Events, typename Handler,
                  typename ValidateHistorical>
        [[nodiscard]] Result<void, Error>
        run_scheduled_replay(Events &&events, Handler &&handle_event,
                             ValidateHistorical &&validate_historical,
                             const std::size_t pending_capacity) {
            return run_scheduled_replay<Error>(
                    std::forward<Events>(events),
                    [](const ReplayEvent &, const ReplayContext &) {
                        return Result<void, Error>::success();
                    },
                    std::forward<Handler>(handle_event),
                    std::forward<ValidateHistorical>(validate_historical), pending_capacity,
                    false);
        }

    } // namespace detail

    /**
     * @brief Delivers one feed or a merged feed set with generated events in
     * availability order.
     * @param events Single-pass feed in nondecreasing availability order, or a lazy
     *               `merge_replay_feeds()` result. Keep each feed valid and
     * unchanged during replay.
     * @param handle_event Called with the delivered event and a scheduling context.
     *                     Both references are borrowed for that callback only.
     * @param pending_capacity Initial reservation for pending events.
     * @return Success after the input and queue are exhausted, or a scheduler
     * error. A failed merge returns `FeedMergeFailed`; inspect
     * `events.merge_error()` for details.
     *
     * Already-queued follow-ups win ties with historical events. Merged feeds
     * use their selected tie policy and retain each feed's row order.
     * `ReplayContext::metadata()` exposes declared feed order, source row, and
     * run-local processing sequence. Follow-ups created for the current time are
     * delivered before advancing the input. After the input ends, queued
     * follow-ups still run. Input, allocation, and handler exceptions
     * propagate. Callbacks run serially on the owner thread. A same-time report
     * produced while processing an observation is delivered before that
     * observation's strategy callback. On failure, earlier handler effects remain.
     */
    template <ReplayEventRange Events, typename Handler>
        requires std::invocable<Handler &, const ReplayEvent &, const ReplayContext &>
    [[nodiscard]] Result<void, ReplayScheduleError> replay_scheduled(
            Events &&events,
            Handler &&handle_event, // NOLINT(cppcoreguidelines-missing-std-forward):
                                    // callback is invoked repeatedly as an lvalue.
            const std::size_t pending_capacity = 0) {
        return detail::run_scheduled_replay<ReplayScheduleError>(
                std::forward<Events>(events),
                [&](const ReplayEvent &event, const ReplayContext &context) {
                    std::invoke(handle_event, event, context);
                    return Result<void, ReplayScheduleError>::success();
                },
                [](const ReplayEvent &) {
                    return Result<void, ReplayScheduleError>::success();
                },
                pending_capacity);
    }

    /// Typed scheduling or merged-feed failure that stopped a captured replay.
    using ReplayCaptureRunFailure =
            std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic>;

    /// Captured simulation facts and an optional typed replay failure.
    struct ReplayCaptureOutcome {
        RunResult<> result;                                    ///< Completed or aborted run with its captured observations.
        std::optional<ReplayCaptureRunFailure> replay_failure; ///< Set for a typed replay stop.
    };

    /** @brief Replays events while recording scheduled equity observations.
     * @tparam Events Single-pass, nondecreasing replay feed.
     * @tparam Handler Strategy or caller callback invoked for each delivered event.
     * @tparam Schedule Built-in or custom observation schedule.
     * @tparam Provider Read-only source of observations at requested checkpoints.
     * @param events Historical feed, unchanged during replay.
     * @param handle_event Callback invoked serially on the replay owner thread.
     * @param metadata Run identity whose interval and schedule descriptor match the inputs.
     * @param schedule Owned observation schedule.
     * @param provider Owned observation provider.
     * @param pending_capacity Initial scheduler reservation.
     * @return Captured completed or aborted run, or a capture validation error.
     *
     * Synthetic checkpoints before a replay timestamp are observed before that
     * time group. Event-time observations are captured only after every event,
     * same-time follow-up, and cancellation effect in the group has completed.
     * Handler exceptions stop replay and return an aborted result with the
     * committed observation prefix. Provider exceptions propagate, matching the
     * `RunResultCapture` contract.
     */
    template <ReplayEventRange Events, typename Handler, EquityObservationSchedule Schedule,
              EquityObservationProvider Provider>
        requires std::invocable<Handler &, const ReplayEvent &, const ReplayContext &> &&
                 std::move_constructible<Schedule> && std::move_constructible<Provider>
    [[nodiscard]] Result<ReplayCaptureOutcome, RunResultCaptureError>
    replay_scheduled_with_result_capture(Events &&events,
                                         Handler &&handle_event, // NOLINT(cppcoreguidelines-missing-std-forward):
                                                                 // handler is invoked repeatedly as an lvalue.
                                         RunMetadata metadata,
                                         Schedule schedule,
                                         Provider provider,
                                         const std::size_t pending_capacity = 0) {
        using Capture = RunResultCapture<Schedule, Provider>;
        using InternalError =
                std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic,
                             RunResultCaptureError, RunFailure>;
        using InternalOutcome = Result<void, InternalError>;
        using Outcome = Result<ReplayCaptureOutcome, RunResultCaptureError>;

        const auto run_start = metadata.simulation_start;
        const auto run_end = metadata.simulation_end;
        auto created = Capture::create(std::move(metadata), std::move(schedule),
                                       std::move(provider));
        if (!created) {
            return Outcome::failure(created.error());
        }
        auto capture = std::move(created).value();
        std::uint64_t next_event_index = 0;
        std::uint64_t current_event_index = 0;
        auto current_effective_at = run_start;

        const auto boundary = [&](const detail::ReplayTimeGroupPhase phase,
                                  const MarketTimestamp effective_at) -> InternalOutcome {
            current_effective_at = effective_at;
            if (phase == detail::ReplayTimeGroupPhase::Before && effective_at > run_end) {
                return InternalOutcome::failure(
                        InternalError{ReplayScheduleError::OutsideRunInterval});
            }
            const auto observed = phase == detail::ReplayTimeGroupPhase::Before
                                          ? capture.before_effective_time(effective_at)
                                          : capture.after_effective_time(effective_at);
            if (!observed) {
                capture.stop_after_capture_error(observed.error(), effective_at);
            }
            return InternalOutcome::success();
        };
        const auto historical_input = [&](const ReplayEvent &event) -> InternalOutcome {
            current_effective_at = event.available_at();
            current_event_index = next_event_index;
            if (event.available_at() > run_end) {
                return InternalOutcome::failure(
                        InternalError{ReplayScheduleError::OutsideRunInterval});
            }
            return InternalOutcome::success();
        };
        const auto notify = [&](const ReplayEvent &event,
                                const ReplayContext &context) -> InternalOutcome {
            current_effective_at = event.available_at();
            current_event_index = next_event_index;
            if (next_event_index != std::numeric_limits<std::uint64_t>::max()) {
                ++next_event_index;
            }
            try {
                std::invoke(handle_event, event, context);
            } catch (const std::exception &error) {
                return InternalOutcome::failure(InternalError{RunFailure{
                        .event_index = current_event_index,
                        .effective_at = current_effective_at,
                        .callback = "event callback",
                        .diagnostic = error.what()}});
            } catch (...) {
                return InternalOutcome::failure(InternalError{RunFailure{
                        .event_index = current_event_index,
                        .effective_at = current_effective_at,
                        .callback = "event callback",
                        .diagnostic = "callback threw a non-standard exception"}});
            }
            return InternalOutcome::success();
        };
        const auto prepare = [](const ReplayEvent &, const ReplayContext &) {
            return InternalOutcome::success();
        };
        const auto validate = [&](const ReplayEvent &event) {
            current_effective_at = event.available_at();
            current_event_index = next_event_index;
            return InternalOutcome::success();
        };

        const auto replayed = detail::run_scheduled_replay<InternalError>(
                std::forward<Events>(events), prepare, notify, validate, pending_capacity, true,
                nullptr, nullptr, boundary, historical_input);
        if (!replayed) {
            const auto &error = replayed.error();
            if (const auto *capture_error = std::get_if<RunResultCaptureError>(&error)) {
                return Outcome::failure(*capture_error);
            }
            if (const auto *callback_failure = std::get_if<RunFailure>(&error)) {
                if (const auto aborted =
                            capture.abort(*callback_failure, callback_failure->effective_at);
                    !aborted) {
                    return Outcome::failure(aborted.error());
                }
                auto released = std::move(capture).release();
                if (!released) {
                    return Outcome::failure(released.error());
                }
                return Outcome::success(
                        ReplayCaptureOutcome{.result = std::move(released).value(),
                                             .replay_failure = std::nullopt});
            }

            ReplayCaptureRunFailure replay_failure = ReplayScheduleError::FeedMergeFailed;
            if (const auto *schedule_error = std::get_if<ReplayScheduleError>(&error)) {
                replay_failure = *schedule_error;
            } else if (const auto *feed_error = std::get_if<ReplayFeedMergeDiagnostic>(&error)) {
                replay_failure = *feed_error;
                current_effective_at = feed_error->available_at;
            }
            const auto *const diagnostic =
                    std::holds_alternative<ReplayScheduleError>(replay_failure)
                            ? "scheduled replay stopped on a scheduler error"
                            : "scheduled replay stopped on a feed merge error";
            if (const auto aborted = capture.abort(RunFailure{
                        .event_index = current_event_index,
                        .effective_at = current_effective_at,
                        .callback = "scheduled replay",
                        .diagnostic = diagnostic});
                !aborted) {
                return Outcome::failure(aborted.error());
            }
            auto released = std::move(capture).release();
            if (!released) {
                return Outcome::failure(released.error());
            }
            return Outcome::success(ReplayCaptureOutcome{.result = std::move(released).value(),
                                                         .replay_failure = replay_failure});
        }

        if (const auto finished = capture.finish(); !finished) {
            capture.stop_after_capture_error(finished.error(), run_end);
            if (const auto finalized = capture.finish(); !finalized) {
                return Outcome::failure(finalized.error());
            }
        }
        auto released = std::move(capture).release();
        if (!released) {
            return Outcome::failure(released.error());
        }
        return Outcome::success(ReplayCaptureOutcome{.result = std::move(released).value(),
                                                     .replay_failure = std::nullopt});
    }

    /// The frame's book has yet to publish a starting snapshot.
    enum class DepthReplayFailure : std::uint8_t { MissingSnapshot };

    /// Identifies the rejected frame and why its book was left unchanged.
    struct DepthReplayDiagnostic {
        MarketTimestamp available_at; ///< Delivery time in Unix epoch nanoseconds.
        DepthBookKey book;            ///< Instrument and book that rejected this frame.
        std::variant<DepthSnapshotError, DepthUpdateError, DepthReplayFailure> issue;
    };

    using DepthReplayError =
            std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic,
                         DepthReplayDiagnostic>;

    namespace detail {
        class DepthReplayState;
    }

    /// Read-only access to observed depth for the duration of one replay callback.
    class DepthBooksView {
    public:
        DepthBooksView(const DepthBooksView &) = delete;
        DepthBooksView &operator=(const DepthBooksView &) = delete;
        DepthBooksView(DepthBooksView &&) = delete;
        DepthBooksView &operator=(DepthBooksView &&) = delete;
        ~DepthBooksView() = default;

        /**
         * @brief Borrows the latest fully delivered levels for a book.
         * @param key Instrument and book identity.
         * @return The book's levels, including empty sides, or `std::nullopt`
         *         until its first snapshot. Any returned spans expire when the
         * callback ends.
         */
        [[nodiscard]] std::optional<DepthSnapshotView> find(DepthBookKey key) const;

    private:
        friend class detail::DepthReplayState;

        explicit DepthBooksView(
                const std::map<DepthBookKey, DepthBook> &books) noexcept
            : books_{books} {}

        const std::map<DepthBookKey, DepthBook> &books_;
    };

    namespace detail {
        class DepthReplayState {
        public:
            [[nodiscard]] Result<void, DepthReplayError>
            deliver(const ReplayEvent &event);
            [[nodiscard]] DepthBooksView view() const noexcept {
                return DepthBooksView{books_};
            }

        private:
            std::map<DepthBookKey, DepthBook> books_;
        };
    } // namespace detail

    /**
     * @brief Reconstructs multiple historical books during scheduled replay.
     * @param events Single-pass feed in nondecreasing availability order, or a
     *               `merge_replay_feeds()` result. Keep each frame's arrays
     *               valid and unchanged through delivery.
     * @param handle_event Called after each event is delivered, with the event,
     *                     scheduling context and observed books borrowed for the
     * callback.
     * @param pending_capacity Initial reservation for pending events.
     * @return Success, a scheduler error, or a diagnostic for the first rejected
     * frame.
     *
     * All changes in a valid frame are visible together before its callback.
     * Each book starts with a snapshot. Rejected frames stop replay before their
     * callback. Historical ties retain input order. Queued follow-ups win ties with
     * historical events. Input, allocation, and handler exceptions propagate with
     * earlier effects preserved.
     */
    template <ReplayEventRange Events, typename Handler>
        requires std::invocable<Handler &, const ReplayEvent &, const ReplayContext &,
                                const DepthBooksView &>
    [[nodiscard]] Result<void, DepthReplayError>
    replay_with_depth(Events &&events,
                      Handler &&handle_event, // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // the strategy callback is reused for
                                              // each delivered event.
                      const std::size_t pending_capacity = 0) {
        using Outcome = Result<void, DepthReplayError>;
        detail::DepthReplayState state;
        return detail::run_scheduled_replay<DepthReplayError>(
                std::forward<Events>(events),
                [&](const ReplayEvent &event, const ReplayContext &context) -> Outcome {
                    if (const auto delivered = state.deliver(event); !delivered) {
                        return delivered;
                    }
                    const auto books = state.view();
                    std::invoke(handle_event, event, context, books);
                    return Outcome::success();
                },
                [](const ReplayEvent &) { return Outcome::success(); }, pending_capacity);
    }

    /**
     * @brief Replays lifecycle announcements and effective postings on the run
     * scheduler.
     * @param events Historical market and compact lifecycle events in availability
     * order, or a `merge_replay_feeds()` result.
     * @param event_store Run-owned store containing every referenced lifecycle
     * payload.
     * @param terms Point-in-time instrument terms catalog.
     * @param model Selected built-in or user lifecycle model.
     * @param ledger Portfolio ledger that commits lifecycle postings.
     * @param orders Working-order registry for lifecycle cancellation effects.
     * @param observe Called once when a source lifecycle announcement becomes
     * visible.
     * @param handle_event Called after lifecycle state is applied for this event,
     * if applicable.
     * @param pending_capacity Initial reservation for effective transitions and
     * other follow-ups.
     * @return Success or the first scheduler, event, terms, or accounting error.
     *
     * An early announcement is observed at its known time and schedules its
     * effective transition. The transition commits before `handle_event` sees
     * it. A late-known event applies at its knowledge time without rewriting
     * earlier replay state. Other event processing remains caller-defined.
     */
    template <ReplayEventRange Events, InstrumentLifecycleModel Model,
              typename Observer, typename Handler>
        requires std::invocable<Observer &, const InstrumentLifecycleEvent &> &&
                 std::invocable<Handler &, const ReplayEvent &, const ReplayContext &>
    [[nodiscard]] Result<void, LifecycleReplayError>
    replay_with_instrument_lifecycle(
            Events &&events, InstrumentLifecycleEventStore &event_store,
            const InstrumentTermsCatalog &terms, Model &model, PortfolioLedger &ledger,
            OrderSubmissions &orders, Observer &&observe, // NOLINT(cppcoreguidelines-missing-std-forward):
                                                          // observer is borrowed throughout replay.
            Handler
                    &&handle_event, // NOLINT(cppcoreguidelines-missing-std-forward):
                                    // callbacks are borrowed and reused throughout replay.
            const std::size_t pending_capacity = 0) {
        using Outcome = Result<void, LifecycleReplayError>;
        return detail::run_scheduled_replay<LifecycleReplayError>(
                std::forward<Events>(events),
                [&](const ReplayEvent &event, const ReplayContext &context) -> Outcome {
                    if (const auto *lifecycle =
                                std::get_if<LifecycleReplayEvent>(&event.payload())) {
                        const auto applied = dispatch_instrument_lifecycle(
                                *lifecycle, event_store, terms, model, ledger, orders, context,
                                observe);
                        if (!applied) {
                            return Outcome::failure(std::move(applied).error());
                        }
                    }
                    std::invoke(handle_event, event, context);
                    return Outcome::success();
                },
                [](const ReplayEvent &) { return Outcome::success(); }, pending_capacity);
    }

    /// Engine failures while replaying with a selected execution policy.
    enum class ExecutionReplayFailure : std::uint8_t {
        InvalidFill,
        ExecutionIdsExhausted,
        HistoricalFill,             ///< The input supplied a fill in the engine's execution ID
                                    ///< space.
        InvalidQuoteQualityPolicy,  ///< The configured maximum quote age is negative.
        PolicyInUse,                ///< The policy could not acquire exclusive use for this run.
        StopTriggerPolicyFailed,    ///< A custom stop-trigger model rejected an
                                    ///< observation.
        InvalidStopTriggerDecision, ///< A custom model returned inconsistent trigger
                                    ///< evidence.
        InvalidTrailingCalculation, ///< A trailing threshold could not be represented
                                    ///< exactly.
        CapitalReservationFailed,   ///< A reservation lifecycle transition could not be staged.
        ReportDeliveryTimeOverflow, ///< Report delay or stream queueing exceeds timestamp range.
        ReportDeliverySequenceExhausted, ///< Ordered stream or order-state revision cannot advance.
    };

    using ExecutionReplayError =
            std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic, ApplyFillError,
                         ExecutionReplayFailure, QuoteQualityDiagnostic,
                         StopTriggerPolicyDiagnostic, ReportDeliveryDiagnostic,
                         StrategyInputRequirementDiagnostic>;

    /// Failure while committing an execution and its cash and fee effects.
    using AccountingReplayError =
            std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic, ApplyFillError,
                         ExecutionReplayFailure, TradePostingError,
                         QuoteQualityDiagnostic, LifecycleReplayError,
                         StopTriggerPolicyDiagnostic, CapitalPolicyDiagnostic,
                         ReportDeliveryDiagnostic, StrategyInputRequirementDiagnostic>;
    using OrderBracketError =
            std::variant<OrderBracketIssue, OrderGroupError, OrderSubmissionError,
                         HardRiskGateError, RiskGateDecision, CapitalReservationError>;
    using RiskAwareOrderReplaceError =
            std::variant<OrderReplaceFailure, OrderCancelError, OrderSubmissionError,
                         HardRiskGateError, RiskGateDecision, CapitalReservationError>;

    /// Invalid batch input before any order is admitted.
    enum class IntentBatchReplayFailure : std::uint8_t {
        IntentNotYetAvailable,      ///< An intent is not known or effective at callback time.
        DuplicateSubmissionId,      ///< A batch repeats a direct-order identity.
        BatchTooLarge,              ///< A source index cannot be represented by range difference type.
        InProgress,                 ///< Another submission or callback batch is evaluating mutable state.
        InvalidReservationProposal, ///< Proposal identities or coalesced amounts conflict.
    };

    /// Structural failures while preparing a callback's direct-order batch.
    using IntentBatchReplayError =
            std::variant<IntentBatchReplayFailure, IntentCoalescingError,
                         IntentArbitrationError, HardRiskGateError>;

    /// One candidate rejected before arbitration by validation or hard risk.
    struct IntentBatchPreflightRejection {
        std::size_t candidate_index; ///< Source position in the callback batch.
        RiskSubmissionError reason;  ///< Validation or hard-risk diagnostic.
    };

    /// One representative's submission outcome and original source provenance.
    struct IntentBatchOrderResult {
        std::size_t representative_index;    ///< Index of the direct intent that supplies the order key.
        CoalescedIntentCandidate provenance; ///< All equivalent source indices for this submission.
        RiskSubmissionResult result;         ///< Successful admission or its typed rejection.
    };

    /// Outcomes from one callback's coalescing, arbitration, and order admission.
    struct IntentBatchReplayReceipt {
        std::vector<IntentBatchOrderResult> submissions;                 ///< Representative and exact-retry outcomes.
        std::vector<IntentBatchPreflightRejection> preflight_rejections; ///< Validation/risk exclusions.
        std::vector<std::size_t> coalesced_representatives;              ///< Source index for each arbitration index.
        IntentArbitrationDecision arbitration;                           ///< Selected and excluded coalesced candidates.
    };

    /// Failures while binding target-child identity and profile before or after admission.
    enum class TargetOrderAdmissionFailure : std::uint8_t {
        InvalidTargetIdentity,      ///< The candidate has a zero target producer, owner, ID, or revision.
        InvalidChildSubmissionId,   ///< The stable child submission key has a zero field.
        ExecutionProfileMismatch,   ///< The candidate profile differs from the run's selected profile.
        ChildSubmissionIdentityConflict, ///< A child submission key is already bound to another target revision.
        AllocationFailure,                ///< Target provenance could not be staged before order admission.
        InvalidAcceptedQuantity,          ///< The accepted risk-reduced quantity could not form a target child.
    };

    /// Target-admission failures include preflight errors or the normal risk/order rejection.
    using TargetOrderAdmissionError =
            std::variant<TargetOrderAdmissionFailure, RiskSubmissionError>;

    /// Target-derived order admission result and accepted target-child association.
    struct TargetOrderAdmissionReceipt {
        RiskSubmissionReceipt admission;                 ///< Normal validation, risk, and order receipt.
        std::optional<TargetChildOrderLink> child_link; ///< Present only when an order was accepted.
    };

    namespace detail {
        struct BuiltinTriggerOnly {};
        struct NoHardRiskGate {};
        class ExecutionReplayState;
        class DepthAccountingReplay;
    } // namespace detail

    template <typename Gate>
    concept ReplayHardRiskGate =
            std::same_as<std::remove_cvref_t<Gate>, detail::NoHardRiskGate> ||
            requires(const std::remove_cvref_t<Gate> &gate, const RiskCandidate &candidate,
                     const ExecutionRiskSnapshot &snapshot) {
                { gate.evaluate(candidate, snapshot) } -> std::same_as<Result<RiskGateDecision, HardRiskGateError>>;
            };

    /**
     * @brief Strategy access to committed, report-visible state during one
     * callback.
     *
     * Callbacks are serialized. Same-time reports produced while preparing a
     * market observation are delivered before its strategy callback, so the
     * snapshots exposed here do not include an unreported fill. Current replay
     * APIs expose report-effective time in the payload and actual visibility
     * timing here. Execution and accounting commit before report delivery.
     */
    class ExecutionReplayContext {
    public:
        ExecutionReplayContext(const ExecutionReplayContext &) = delete;
        ExecutionReplayContext &operator=(const ExecutionReplayContext &) = delete;
        ExecutionReplayContext(ExecutionReplayContext &&) = delete;
        ExecutionReplayContext &operator=(ExecutionReplayContext &&) = delete;
        ~ExecutionReplayContext() = default;

        /// Returns the current event's delivery time in Unix-epoch nanoseconds.
        [[nodiscard]] MarketTimestamp now() const noexcept { return now_; }

        /// Returns immutable feed-order and run-local dispatch metadata for this
        /// callback.
        [[nodiscard]] const ReplayDispatchMetadata &metadata() const noexcept {
            return metadata_;
        }

        /// Returns creation, modeled, and actual strategy-visible timing for a
        /// generated report callback. Historical events have no report timing.
        [[nodiscard]] std::optional<ReportDeliveryTiming> report_delivery_timing() const noexcept {
            return report_timing_;
        }

        /**
         * @brief Submits an order at the current time.
         * @param key Caller-assigned submission key, reused on exact retries.
         * @param request Instructions to submit. Keep them unchanged and alive
         *                through the call, including during allocation callbacks.
         * @return The admission receipt or submission error.
         * @throws std::bad_alloc If order or tracking storage cannot be allocated.
         * @note When accounting uses a fee model implementing
         *       `FeeReserveEstimateModel`, its nonnegative fee estimate is
         *       reserved atomically with admission.
         *       The command completes before the callback resumes; a later
         *       command in the same callback observes the updated admission state.
         */
        [[nodiscard]] RiskSubmissionResult
        submit(OrderSubmissionId key, const OrderRequest &request) const;

        /**
         * @brief Submits an order while atomically holding capital and fee reserves.
         * @param key Caller-assigned submission identity used for idempotent retries.
         * @param request Order instructions to validate and admit.
         * @param reserve_amounts Caller-proposed nonnegative capital reserves;
         *        an accounting fee model's estimate is added separately.
         * @param remainder_policy Proportional open-quantity scaling or retention until terminal.
         * @return The admission receipt or a typed order/reservation error.
         * @note Empty input means no caller-proposed capital is reserved. Fee
         *       estimates are obtained from the active accounting model.
         *       Estimating capital reserves and enforcing affordability remain
         *       caller responsibilities at this stage.
         *       On an exact retry, the original admission and reserve proposal win;
         *       retry arguments do not replace committed state.
         */
        [[nodiscard]] RiskSubmissionResult submit_reserved(
                OrderSubmissionId key, const OrderRequest &request,
                std::span<const Money> reserve_amounts,
                CapitalReservationRemainderPolicy remainder_policy =
                        CapitalReservationRemainderPolicy::ProportionalToOpenQuantity) const;

        /**
         * @brief Admits a validated target child through the ordinary order flow.
         * @param candidate Order request, target identity/revision, and selected profile.
         * @param run_profile The single execution profile selected for this run. The first
         *        matching target candidate pins it for subsequent target submissions.
         * @param child_submission_id Stable idempotency key for this target revision's child;
         *        reuse it on exact retries and use a new key for a distinct child.
         * @param reserve_amounts Optional caller-proposed capital reserve; fee estimates are added.
         * @param remainder_policy How the capital component changes after partial fills.
         * @return Normal risk/order admission and, when accepted, a link retaining target provenance.
         * @note Target registry updates, target reconciliation, and candidate creation remain
         *       caller-policy operations. This method enforces profile matching and routes the
         *       candidate through request validation, hard risk, fee estimation, and reservations.
         *       All target candidates in a run must use the same profile; a mismatch is rejected.
         */
        [[nodiscard]] Result<TargetOrderAdmissionReceipt, TargetOrderAdmissionError>
        submit_target_candidate(
                const TargetOrderCandidate &candidate, ExecutionProfileId run_profile,
                OrderSubmissionId child_submission_id,
                std::span<const Money> reserve_amounts = {},
                CapitalReservationRemainderPolicy remainder_policy =
                        CapitalReservationRemainderPolicy::ProportionalToOpenQuantity) const;

        /**
         * @brief Coalesces and arbitrates one callback's direct-order intents.
         * @tparam Arbitrator User policy selecting mutually compatible candidates.
         * @param intents Direct order intents in callback-emission order.
         * @param equivalent_groups Producer-classified equivalent request groups.
         * @param conflicts Producer-classified conflicts between source candidates.
         * @param arbitrator Conflict-resolution policy.
         * @note Input identities must be unique; use `IntentBatch` to collapse exact duplicates.
         * @return Per-selected-candidate admission results and arbitration diagnostics.
         * @throws std::bad_alloc If temporary or retained batch storage cannot be allocated.
         * Preflight uses one risk snapshot; reductions precede coalescing and
         * arbitration. Timing and identities are validated before mutation;
         * conflicts are remapped after coalescing, and selected requests receive
         * a fresh risk check before admission. The default excludes conflicted
         * candidates; custom policies may choose. Each admission commits independently.
         * The batch runs at its call position; later callback commands observe
         * the completed batch admissions.
         */
        template <IntentArbitratorPolicy Arbitrator>
        [[nodiscard]] Result<IntentBatchReplayReceipt, IntentBatchReplayError>
        submit_intent_batch(
                const std::span<const DirectOrderIntent> intents,
                const std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
                const std::span<const IntentConflictPair> conflicts,
                const Arbitrator &arbitrator) const {
            return submit_intent_batch_impl(intents, {}, equivalent_groups, conflicts,
                                            std::addressof(arbitrator));
        }

        /**
         * @brief Coalesces and arbitrates intents with per-submission reserve proposals.
         * @param intents Direct intents in callback-emission order.
         * @param reservations Optional proposals keyed by submission identity.
         * @param equivalent_groups Producer-classified equivalent request groups.
         * @param conflicts Producer-classified candidate conflicts.
         * @param arbitrator Policy selecting compatible candidates.
         * @return Per-intent results and arbitration diagnostics.
         * @note Equivalent intents must provide the same reserve proposal. Proposals
         *       are caller-supplied and are not scaled when hard risk reduces quantity.
         */
        template <IntentArbitratorPolicy Arbitrator>
        [[nodiscard]] Result<IntentBatchReplayReceipt, IntentBatchReplayError>
        submit_intent_batch_reserved(
                const std::span<const DirectOrderIntent> intents,
                const std::span<const OrderCapitalReservationProposal> reservations,
                const std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
                const std::span<const IntentConflictPair> conflicts,
                const Arbitrator &arbitrator) const {
            return submit_intent_batch_impl(intents, reservations, equivalent_groups,
                                            conflicts, std::addressof(arbitrator));
        }

        /** @brief Uses OrvyQuant's generic reject-all-conflicted default. */
        [[nodiscard]] Result<IntentBatchReplayReceipt, IntentBatchReplayError>
        submit_intent_batch(
                const std::span<const DirectOrderIntent> intents,
                const std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
                const std::span<const IntentConflictPair> conflicts) const {
            return submit_intent_batch_impl<intents_dummy_policy>(
                    intents, {}, equivalent_groups, conflicts, nullptr);
        }

        /** @brief Uses generic reject-all-conflicted arbitration with reserve proposals. */
        [[nodiscard]] Result<IntentBatchReplayReceipt, IntentBatchReplayError>
        submit_intent_batch_reserved(
                const std::span<const DirectOrderIntent> intents,
                const std::span<const OrderCapitalReservationProposal> reservations,
                const std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
                const std::span<const IntentConflictPair> conflicts) const {
            return submit_intent_batch_impl<intents_dummy_policy>(
                    intents, reservations, equivalent_groups, conflicts, nullptr);
        }

        /**
         * @brief Requests cancellation of an accepted order under the run's timing model.
         * @param request_id Caller-assigned key reused for exact retries.
         * @param order_id Accepted order to cancel.
         * @return A receipt; an exact retry is returned with `is_new == false`.
         *         A delayed request returns `Pending`; a terminal order produces
         *         a `TooLateToCancel` result.
         * @throws std::bad_alloc If the report or idempotency record cannot be
         * stored.
         *
         * A pending cancellation remains fill-eligible until its effective time.
         * Its effectiveness and strategy-visible cancellation report are separate
         * events; the selected report-delivery policy determines report timing.
         */
        [[nodiscard]] Result<OrderCancelReceipt, OrderCancelError>
        cancel(OrderCancelRequestId request_id, OrderId order_id) const;

        /**
         * @brief Sequentially cancels an order, then submits its desired total
         * remainder.
         * @param cancel_id Idempotency key for the old-order cancellation.
         * @param submission_id Idempotency key for the replacement order.
         * @param old_order_id Accepted order being replaced.
         * @param requested_total Replacement request whose quantity is the desired
         * chain total.
         * @return Both lifecycle receipts; the replacement is empty when prior fills
         * meet the target.
         * @throws std::bad_alloc If cancellation or submission records cannot be
         * stored.
         *
         * Cancellation takes effect before the replacement is validated and
         * submitted. If replacement submission fails, the old order remains canceled.
         */
        [[nodiscard]] Result<OrderReplaceReceipt, RiskAwareOrderReplaceError>
        replace(OrderCancelRequestId cancel_id, OrderSubmissionId submission_id,
                OrderId old_order_id, const OrderRequest &requested_total) const;

        /**
         * @brief Sequentially replaces an order and reserves caller-proposed capital.
         * @param cancel_id Idempotency key for canceling the prior order.
         * @param submission_id Idempotency key for the replacement admission.
         * @param old_order_id Accepted order being replaced.
         * @param requested_total Desired total quantity across the order chain.
         * @param reserve_amounts Nonnegative reserve rows held for the replacement.
         * @param remainder_policy How the replacement reserve responds to partial fills.
         * @return Cancellation and replacement receipts, or a typed failure.
         * @note Cancellation commits before replacement admission. If the replacement
         *       is rejected, its order ID and reserve roll back while the old order
         *       remains canceled and its reserve remains released.
         */
        [[nodiscard]] Result<OrderReplaceReceipt, RiskAwareOrderReplaceError>
        replace_reserved(OrderCancelRequestId cancel_id, OrderSubmissionId submission_id,
                         OrderId old_order_id, const OrderRequest &requested_total,
                         std::span<const Money> reserve_amounts,
                         CapitalReservationRemainderPolicy remainder_policy =
                                 CapitalReservationRemainderPolicy::ProportionalToOpenQuantity) const;

        /**
         * @brief Declares a generic OCO group with shared cumulative fill capacity.
         * @param definition Same instrument and side for all members, shared
         * capacity, and exit mode.
         * @return Success for a new definition or an identical retry; otherwise a
         * typed group error.
         *
         * An immediate exit group requires an open accounted position. Its
         * maximum fill reserves closing exposure once regardless of member count.
         * Brackets create deferred groups through `create_bracket()`.
         */
        [[nodiscard]] Result<void, OrderGroupError>
        create_oco_group(OcoGroupDefinition definition) const;

        /**
         * @brief Submits an order as a member of a declared OCO group.
         * @param group_id Existing group to receive the order.
         * @param key Idempotency key for this member request.
         * @param request Order matching the group's instrument, side, and exit mode.
         * @return Normal order receipt or a typed submission error.
         */
        [[nodiscard]] RiskSubmissionResult
        submit_oco_member(OrderGroupId group_id, OrderSubmissionId key,
                          const OrderRequest &request) const;

        /**
         * @brief Submits an OCO member with caller-proposed capital reserves.
         * @param group_id Existing OCO group.
         * @param key Idempotency key for this member.
         * @param request Member order request.
         * @param reserve_amounts Nonnegative per-currency reserves attached to admission.
         * @param remainder_policy How the member reserve responds to partial fills.
         * @return The order receipt or typed submission, risk, or reservation failure.
         */
        [[nodiscard]] RiskSubmissionResult
        submit_oco_member_reserved(OrderGroupId group_id, OrderSubmissionId key,
                                   const OrderRequest &request,
                                   std::span<const Money> reserve_amounts,
                                   CapitalReservationRemainderPolicy remainder_policy =
                                           CapitalReservationRemainderPolicy::ProportionalToOpenQuantity) const;

        /**
         * @brief Attaches two contingent reduce-only exits to an accepted parent
         * order.
         * @param definition Parent, bracket ID, stable child submission keys, and
         * exit requests.
         * @return Success or a bracket, OCO, or child-submission diagnostic.
         * @throws std::bad_alloc If order or bracket tracking storage cannot be
         * allocated.
         *
         * The parent must be accepted but not yet filled. Exit requests must be
         * opposite-side, reduce-only orders for the parent's full requested
         * quantity. They are accepted as contingent and need accounting enabled.
         * Their shared execution capacity grows only by committed parent fills.
         */
        [[nodiscard]] Result<void, OrderBracketError>
        create_bracket(const BracketDefinition &definition) const;

        /**
         * @brief Creates contingent exits with optional reserves keyed by child identity.
         * @param definition Parent and exit orders to link.
         * @param reservations Optional per-child reserve proposals. Unknown or duplicate
         *        child identities and invalid amounts reject before either child is admitted.
         * @return Success or a typed bracket, submission, risk, or reservation failure.
         * @throws std::bad_alloc If bracket or order tracking storage cannot be allocated.
         */
        [[nodiscard]] Result<void, OrderBracketError>
        create_bracket_reserved(
                const BracketDefinition &definition,
                std::span<const OrderCapitalReservationProposal> reservations) const;

        /// Returns the current snapshot of an accepted order, if present.
        [[nodiscard]] std::optional<WorkingOrder> order(OrderId id) const noexcept;

        /// Returns the original, unadjusted request for an accepted order, if
        /// present.
        [[nodiscard]] std::optional<OrderRequest>
        original_request(OrderId id) const noexcept;

        /// Returns cash in the run's currency mapping, if accounting is enabled and
        /// opened.
        [[nodiscard]] std::optional<Money>
        cash(CurrencyId currency_id) const noexcept;

        /// Returns a position snapshot when accounting is enabled and tracked.
        [[nodiscard]] std::optional<Position>
        position(InstrumentId instrument_id) const noexcept;

    private:
        friend class detail::ExecutionReplayState;

        struct intents_dummy_policy {};

        template <typename Arbitrator>
        [[nodiscard]] Result<IntentBatchReplayReceipt, IntentBatchReplayError>
        submit_intent_batch_impl(
                std::span<const DirectOrderIntent> intents,
                std::span<const OrderCapitalReservationProposal> reservations,
                std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
                std::span<const IntentConflictPair> conflicts,
                const Arbitrator *arbitrator) const;

        ExecutionReplayContext(detail::ExecutionReplayState &state,
                               const MarketTimestamp now,
                               const ReplayDispatchMetadata &metadata,
                               const ReplayContext &replay,
                               const std::optional<ReportDeliveryTiming> &report_timing =
                                       std::nullopt) noexcept
            : now_{now}, metadata_{metadata}, state_{state}, replay_{replay},
              report_timing_{report_timing} {}

        MarketTimestamp now_;
        ReplayDispatchMetadata metadata_;
        detail::ExecutionReplayState &state_;
        const ReplayContext &replay_;
        std::optional<ReportDeliveryTiming> report_timing_;
    };

    /// Identifies the lifecycle boundary represented by a strategy hook context.
    enum class StrategyLifecyclePhase : std::uint8_t {
        Starting,  ///< Run setup is ready; no replay event has been delivered.
        Finishing, ///< Run-end processing and its generated reports have completed.
    };

    /**
     * @brief Read-only strategy state supplied to optional lifecycle hooks.
     *
     * The context is borrowed for one hook call. It exposes strategy-visible
     * order, cash, and position state and contains no order commands. At start,
     * it reflects the initial portfolio state. At finish, it reflects the final
     * state after successful run-end transitions and their reports are delivered.
     */
    class StrategyLifecycleContext {
    public:
        StrategyLifecycleContext(const StrategyLifecycleContext &) = delete;
        StrategyLifecycleContext &operator=(const StrategyLifecycleContext &) = delete;
        StrategyLifecycleContext(StrategyLifecycleContext &&) = delete;
        StrategyLifecycleContext &operator=(StrategyLifecycleContext &&) = delete;
        ~StrategyLifecycleContext() = default;

        /// Returns whether this is the start or successful-finish hook context.
        [[nodiscard]] StrategyLifecyclePhase phase() const noexcept { return phase_; }

        /// Returns the strategy-visible snapshot for an accepted order, if any.
        [[nodiscard]] std::optional<WorkingOrder> order(OrderId id) const noexcept;

        /// Returns a report-visible cash balance, if accounting tracks the currency.
        [[nodiscard]] std::optional<Money> cash(CurrencyId currency_id) const noexcept;

        /// Returns a report-visible position, if accounting tracks the instrument.
        [[nodiscard]] std::optional<Position> position(InstrumentId instrument_id) const noexcept;

    private:
        friend class detail::ExecutionReplayState;

        StrategyLifecycleContext(const detail::ExecutionReplayState &state,
                                 const StrategyLifecyclePhase phase) noexcept
            : state_{state}, phase_{phase} {}

        const detail::ExecutionReplayState &state_;
        StrategyLifecyclePhase phase_;
    };

    namespace detail {

        template <typename Policy>
        class ReplayPolicyGuard {
        public:
            explicit ReplayPolicyGuard(Policy &policy) noexcept : policy_{policy} {
                if constexpr (ReplayPolicyLifecycle<Policy>) {
                    acquired_ = policy_.try_begin_replay();
                }
            }

            ReplayPolicyGuard(const ReplayPolicyGuard &) = delete;
            ReplayPolicyGuard &operator=(const ReplayPolicyGuard &) = delete;
            ReplayPolicyGuard(ReplayPolicyGuard &&) = delete;
            ReplayPolicyGuard &operator=(ReplayPolicyGuard &&) = delete;

            ~ReplayPolicyGuard() noexcept {
                if constexpr (ReplayPolicyLifecycle<Policy>) {
                    if (acquired_) {
                        policy_.end_replay();
                    }
                }
            }

            [[nodiscard]] bool acquired() const noexcept { return acquired_; }

        private:
            Policy &policy_;
            bool acquired_{true};
        };

        template <typename Policy>
        class ObservationPolicyGuard {
        public:
            ObservationPolicyGuard(Policy &policy, const ReplayEvent &event) noexcept {
                if constexpr (!OrderArrivalExecutionPolicy<Policy> && requires {
                                  { policy.end_event() } noexcept;
                              }) {
                    if constexpr (requires(const TradePrintEvent &print,
                                           MarketTimestamp now) {
                                      {
                                          policy.begin_trade_print(print, MarketTimestamp{now})
                                      } noexcept;
                                  }) {
                        if (const auto *print =
                                    std::get_if<TradePrintEvent>(&event.payload())) {
                            policy.begin_trade_print(*print, event.available_at());
                            policy_ = &policy;
                            return;
                        }
                    }
                    if constexpr (requires {
                                      { policy.begin_event(event) } noexcept;
                                  }) {
                        if (std::holds_alternative<QuoteEvent>(event.payload())) {
                            policy.begin_event(event);
                            policy_ = &policy;
                        }
                    }
                }
            }

            ObservationPolicyGuard(const ObservationPolicyGuard &) = delete;
            ObservationPolicyGuard &operator=(const ObservationPolicyGuard &) = delete;
            ObservationPolicyGuard(ObservationPolicyGuard &&) = delete;
            ObservationPolicyGuard &operator=(ObservationPolicyGuard &&) = delete;

            ~ObservationPolicyGuard() noexcept {
                if constexpr (requires(Policy &candidate) {
                                  { candidate.end_event() } noexcept;
                              }) {
                    if (policy_) {
                        policy_->end_event();
                    }
                }
            }

        private:
            Policy *policy_{};
        };

        class ExecutionReplayState {
        public:
            using LifecycleFeeFinalizer = void (*)(const void *) noexcept;
            using HardRiskEvaluator = Result<RiskGateDecision, HardRiskGateError> (*)(
                    const void *, const RiskCandidate &, const ExecutionRiskSnapshot &);
            using LifecycleFeeHandler = Result<void, AccountingReplayError> (*)(
                    ExecutionReplayState &, void *, std::span<const OrderLifecycleFeeEvent>,
                    const ReplayContext &, LifecycleFeeFinalizer, const void *, std::size_t);
            using FeeReserveEstimator =
                    Result<std::vector<Money>, CapitalReservationError> (*)(
                            const void *, const WorkingOrder &, MarketTimestamp);
            using OrderEffectiveTimeResolver = Result<MarketTimestamp, OrderEligibilityError> (*) (
                    const void *, MarketTimestamp, const OrderRequest &) noexcept;
            using CancellationEffectiveTimeResolver = Result<MarketTimestamp, OrderEligibilityError> (*) (
                    const void *, MarketTimestamp, const OrderRequest &) noexcept;
            using ReportDeliveryResolver = Result<ReportDeliveryDecision,
                                                   ReportDeliveryPolicyError> (*) (
                    const void *, const ReportDeliveryRequest &);

            struct PreparedReport {
                ReplayEvent event;
                ReportDeliveryTiming timing;
            };

            struct ReportStreamState {
                MarketTimestamp last_visible_at;
                std::uint64_t sequence{};
                bool has_report{};
            };

            /** @brief Transactionally stages generated reports and ordered-stream tails. */
            class ReportDeliveryStage {
            public:
                explicit ReportDeliveryStage(ExecutionReplayState &owner) noexcept
                    : owner_{&owner} {}
                ReportDeliveryStage(const ReportDeliveryStage &) = delete;
                ReportDeliveryStage &operator=(const ReportDeliveryStage &) = delete;
                ReportDeliveryStage(ReportDeliveryStage &&other) noexcept
                    : owner_{std::exchange(other.owner_, nullptr)},
                      first_report_{other.first_report_},
                      additional_reports_{std::move(other.additional_reports_)},
                      stream_updates_{std::move(other.stream_updates_)},
                      inserted_streams_{std::move(other.inserted_streams_)} {}
                ReportDeliveryStage &operator=(ReportDeliveryStage &&) = delete;
                ~ReportDeliveryStage() noexcept { rollback(); }

                [[nodiscard]] Result<std::size_t, ReportDeliveryDiagnostic> add(
                        const ReplayPayload &payload, const OrderReportKind kind,
                        const MarketTimestamp created_at) {
                    const auto request = make_request(payload, kind, created_at);
                    if (!request) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::InvalidReport, kind,
                                           created_at, InstrumentId{}));
                    }
                    if (owner_->resolve_report_delivery_ == nullptr) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::PolicyRejected, kind,
                                           created_at, request->instrument_id));
                    }
                    const auto decision = owner_->resolve_report_delivery_(
                            owner_->report_delivery_model_, *request);
                    if (!decision) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(policy_issue(decision.error()), kind, created_at,
                                           request->instrument_id));
                    }
                    if (decision.value().ordered_stream &&
                        !decision.value().ordered_stream->valid()) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::InvalidStream, kind,
                                           created_at, request->instrument_id));
                    }
                    if (decision.value().route && !decision.value().route->valid()) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::InvalidRoute, kind,
                                           created_at, request->instrument_id));
                    }
                    const auto modeled_visible_at = add_latency(created_at, decision.value().delay);
                    if (!modeled_visible_at) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::TimestampOverflow, kind,
                                           created_at, request->instrument_id));
                    }

                    auto visible_at = *modeled_visible_at;
                    std::uint64_t stream_sequence = 0;
                    if (decision.value().ordered_stream) {
                        const auto stream = *decision.value().ordered_stream;
                        const auto state = stream_state(stream);
                        if (state.sequence == std::numeric_limits<std::uint64_t>::max()) {
                            return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                    diagnostic(ReportDeliveryIssue::SequenceExhausted, kind,
                                               created_at, request->instrument_id));
                        }
                        stream_sequence = state.sequence + 1;
                        if (state.has_report && visible_at < state.last_visible_at) {
                            visible_at = state.last_visible_at;
                        }
                        update_stream(stream, ReportStreamState{.last_visible_at = visible_at,
                                                                .sequence = stream_sequence,
                                                                .has_report = true});
                    }

                    const auto queueing_delay = checked_delay(*modeled_visible_at, visible_at);
                    if (!queueing_delay) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::TimestampOverflow, kind,
                                           created_at, request->instrument_id));
                    }
                    if (request->order_id &&
                        owner_->next_order_state_revision_ ==
                                std::numeric_limits<std::uint64_t>::max()) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::SequenceExhausted, kind,
                                           created_at, request->instrument_id));
                    }
                    const auto event = ReplayEvent::from_payload(payload, visible_at);
                    if (!event) {
                        return Result<std::size_t, ReportDeliveryDiagnostic>::failure(
                                diagnostic(ReportDeliveryIssue::InvalidReport, kind,
                                           created_at, request->instrument_id));
                    }

                    const auto revision = request->order_id
                                                  ? owner_->next_order_state_revision_ + 1
                                                  : std::uint64_t{0};
                    const auto index = size();
                    const auto make_report = [&] {
                        return PreparedReport{
                                .event = *event,
                                .timing = ReportDeliveryTiming{
                                        .kind = kind,
                                        .created_at = created_at,
                                        .modeled_visible_at = *modeled_visible_at,
                                        .strategy_visible_at = visible_at,
                                        .queueing_delay = *queueing_delay,
                                        .ordered_stream = decision.value().ordered_stream,
                                        .route = decision.value().route,
                                        .profile_id = decision.value().profile_id,
                                        .stream_sequence = stream_sequence,
                                        .order_state_revision = revision,
                                        .profile_version = decision.value().profile_version,
                                }};
                    };
                    if (index == 0) {
                        first_report_.emplace(make_report());
                    } else {
                        additional_reports_.push_back(make_report());
                    }
                    if (request->order_id) {
                        owner_->next_order_state_revision_ = revision;
                    }
                    return Result<std::size_t, ReportDeliveryDiagnostic>::success(
                            index);
                }

                [[nodiscard]] const PreparedReport &at(const std::size_t index) const {
                    if (index == 0U) {
                        if (!first_report_) {
                            throw std::out_of_range{"No staged report at index zero"};
                        }
                        return *first_report_;
                    }
                    return additional_reports_.at(index - 1U);
                }

                [[nodiscard]] std::size_t size() const noexcept {
                    return first_report_ ? additional_reports_.size() + 1U : 0U;
                }

                void commit() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    for (const auto &[id, state] : stream_updates_) {
                        const auto found = owner_->report_streams_.find(id);
                        if (found == owner_->report_streams_.end()) {
                            std::terminate();
                        }
                        found->second = state;
                    }
                    owner_ = nullptr;
                }

            private:
                [[nodiscard]] static ReportDeliveryIssue policy_issue(
                        const ReportDeliveryPolicyError error) noexcept {
                    switch (error) {
                    case ReportDeliveryPolicyError::Rejected:
                        return ReportDeliveryIssue::PolicyRejected;
                    case ReportDeliveryPolicyError::MissingRoute:
                        return ReportDeliveryIssue::MissingRoute;
                    case ReportDeliveryPolicyError::AmbiguousRoute:
                        return ReportDeliveryIssue::AmbiguousRoute;
                    }
                    return ReportDeliveryIssue::PolicyRejected;
                }

                [[nodiscard]] static ReportDeliveryDiagnostic diagnostic(
                        const ReportDeliveryIssue issue, const OrderReportKind kind,
                        const MarketTimestamp created_at,
                        const InstrumentId instrument_id) noexcept {
                    return ReportDeliveryDiagnostic{.issue = issue,
                                                    .kind = kind,
                                                    .created_at = created_at,
                                                    .instrument_id = instrument_id};
                }

                [[nodiscard]] static std::optional<LatencyDuration> checked_delay(
                        const MarketTimestamp from, const MarketTimestamp to) noexcept {
                    const auto first = from.time_since_epoch().count();
                    const auto last = to.time_since_epoch().count();
                    if (last < first ||
                        (first < 0 && last >
                                              std::numeric_limits<std::int64_t>::max() + first)) {
                        return std::nullopt;
                    }
                    return LatencyDuration::from_nanoseconds(last - first);
                }

                [[nodiscard]] std::optional<ReportDeliveryRequest> make_request(
                        const ReplayPayload &payload, const OrderReportKind kind,
                        const MarketTimestamp created_at) const noexcept {
                    if (const auto *fill = std::get_if<Fill>(&payload)) {
                        if (kind != OrderReportKind::Execution) {
                            return std::nullopt;
                        }
                        return ReportDeliveryRequest{
                                .kind = kind,
                                .created_at = created_at,
                                .instrument_id = fill->instrument_id(),
                                .order_id = fill->order_id(),
                                .submission_id = owner_->orders_.submission_id(fill->order_id()),
                                .execution_id = fill->execution_id(),
                                .cancel_request_id = std::nullopt,
                        };
                    }
                    if (const auto *update = std::get_if<OrderUpdate>(&payload)) {
                        if (kind != OrderReportKind::Acknowledgement &&
                            kind != OrderReportKind::OrderState) {
                            return std::nullopt;
                        }
                        return ReportDeliveryRequest{
                                .kind = kind,
                                .created_at = created_at,
                                .instrument_id = update->instrument_id(),
                                .order_id = update->order_id(),
                                .submission_id = update->submission_id(),
                                .execution_id = std::nullopt,
                                .cancel_request_id = std::nullopt,
                        };
                    }
                    if (const auto *cancel = std::get_if<OrderCancelReport>(&payload)) {
                        if (kind != OrderReportKind::Cancellation) {
                            return std::nullopt;
                        }
                        return ReportDeliveryRequest{
                                .kind = kind,
                                .created_at = created_at,
                                .instrument_id = cancel->instrument_id(),
                                .order_id = cancel->order_id(),
                                .submission_id = std::nullopt,
                                .execution_id = std::nullopt,
                                .cancel_request_id = cancel->request_id(),
                        };
                    }
                    return std::nullopt;
                }

                [[nodiscard]] ReportStreamState stream_state(
                        const ReportStreamId stream) const {
                    const auto staged = std::ranges::find(
                            stream_updates_, stream,
                            [](const auto &update) { return update.first; });
                    if (staged != stream_updates_.end()) {
                        return staged->second;
                    }
                    const auto found = owner_->report_streams_.find(stream);
                    if (found != owner_->report_streams_.end()) {
                        return found->second;
                    }
                    return {};
                }

                void update_stream(const ReportStreamId stream,
                                   const ReportStreamState state) {
                    const auto staged = std::ranges::find(
                            stream_updates_, stream,
                            [](const auto &update) { return update.first; });
                    if (staged != stream_updates_.end()) {
                        staged->second = state;
                        return;
                    }
                    stream_updates_.reserve(stream_updates_.size() + 1);
                    inserted_streams_.reserve(inserted_streams_.size() + 1);
                    const auto [found, inserted] = owner_->report_streams_.try_emplace(stream);
                    if (inserted) {
                        inserted_streams_.push_back(stream);
                    }
                    stream_updates_.emplace_back(stream, state);
                    static_cast<void>(found);
                }

                void rollback() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    for (const auto stream : inserted_streams_) {
                        const auto found = owner_->report_streams_.find(stream);
                        if (found != owner_->report_streams_.end() && !found->second.has_report) {
                            owner_->report_streams_.erase(found);
                        }
                    }
                    owner_ = nullptr;
                }

                ExecutionReplayState *owner_{};
                std::optional<PreparedReport> first_report_;
                std::vector<PreparedReport> additional_reports_;
                std::vector<std::pair<ReportStreamId, ReportStreamState>> stream_updates_;
                std::vector<ReportStreamId> inserted_streams_;
            };

            template <ReportDeliveryPolicy Policy>
            void set_report_delivery_policy(const Policy &policy) noexcept {
                report_delivery_model_ = std::addressof(policy);
                resolve_report_delivery_ = [](const void *model,
                                              const ReportDeliveryRequest &request) {
                    return static_cast<const Policy *>(model)->plan(request);
                };
            }

            [[nodiscard]] ReportDeliveryStage stage_report_delivery() {
                return ReportDeliveryStage{*this};
            }

            template <typename Policy>
                requires OrderEligibilityPolicy<Policy>
            void set_order_eligibility_policy(const Policy &policy) noexcept {
                order_eligibility_model_ = std::addressof(policy);
                resolve_order_effective_at_ = [](const void *model,
                                                 const MarketTimestamp decision_ready_at,
                                                 const OrderRequest &request) noexcept {
                    return static_cast<const Policy *>(model)->order_effective_at(
                            decision_ready_at, request);
                };
                resolve_cancellation_effective_at_ = [](
                        const void *model, const MarketTimestamp decision_ready_at,
                        const OrderRequest &request) noexcept {
                    const auto &selected = *static_cast<const Policy *>(model);
                    if constexpr (requires {
                                      { selected.cancellation_effective_at(
                                                decision_ready_at, request) }
                                              noexcept -> std::same_as<
                                                      Result<MarketTimestamp,
                                                             OrderEligibilityError>>;
                                  }) {
                        return selected.cancellation_effective_at(decision_ready_at, request);
                    } else {
                        return selected.order_effective_at(decision_ready_at, request);
                    }
                };
            }

            explicit ExecutionReplayState(PortfolioLedger *ledger) noexcept
                : ledger_{ledger} {
                set_order_validation(nullptr, default_order_validation_);
            }

            template <typename Policy>
            explicit ExecutionReplayState(
                    PortfolioLedger *ledger, Policy &policy,
                    const ReplayInputCapabilities capabilities = {},
                    const OrderSessionCalendar session_calendar = {},
                    const InstrumentTermsCatalog *terms = nullptr)
                : queue_working_orders_{!OrderArrivalExecutionPolicy<Policy>},
                  capabilities_{capabilities}, session_calendar_{session_calendar},
                  terms_catalog_{terms}, ledger_{ledger} {
                set_order_validation(terms, default_order_validation_);
                if constexpr (!std::is_function_v<Policy>) {
                    execution_policy_ = &policy;
                }
                if constexpr (requires(const Policy &selected,
                                       const OrderRequest &request) {
                                  {
                                      selected.supports_time_in_force(request)
                                  } noexcept -> std::same_as<bool>;
                              }) {
                    time_in_force_support_ = [](const void *model,
                                                const OrderRequest &request) noexcept {
                        return static_cast<const Policy *>(model)->supports_time_in_force(
                                request);
                    };
                }
                if constexpr (requires(const Policy &selected, const ReplayEvent &event,
                                       const WorkingOrder &order,
                                       MarketTimestamp accepted_at,
                                       OrderAcceptanceCutoff cutoff) {
                                  {
                                      selected.execution_attempt(event, order, accepted_at,
                                                                 cutoff)
                                  } noexcept -> std::same_as<bool>;
                              }) {
                    execution_attempt_ = [](const void *model, const ReplayEvent &event,
                                            const WorkingOrder &order,
                                            const MarketTimestamp accepted_at,
                                            const OrderAcceptanceCutoff cutoff) noexcept {
                        return static_cast<const Policy *>(model)->execution_attempt(
                                event, order, accepted_at, cutoff);
                    };
                }
                if constexpr (requires(Policy &selected) {
                                  selected.stop_trigger_policy();
                              }) {
                    using Trigger =
                            std::remove_reference_t<decltype(policy.stop_trigger_policy())>;
                    if constexpr (StopTriggerPolicy<Trigger>) {
                        custom_trigger_policy_ = &policy.stop_trigger_policy();
                        custom_trigger_capabilities_ =
                                [](const void *model, const OrderRequest &request) noexcept {
                                    return static_cast<const Trigger *>(model)->required_capabilities(
                                            request);
                                };
                    }
                }
                if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                    standing_quotes_.emplace();
                    if constexpr (requires {
                                      {
                                          std::as_const(policy).maximum_quote_age()
                                      } noexcept -> std::same_as<std::chrono::nanoseconds>;
                                  }) {
                        standing_quote_age_ = std::as_const(policy).maximum_quote_age();
                    }
                }
            }

            template <OrderRequestValidationPolicy ValidationPolicy>
            void set_order_validation(const InstrumentTermsCatalog *terms,
                                      ValidationPolicy &validation) noexcept {
                using Selected = std::remove_reference_t<ValidationPolicy>;
                terms_catalog_ = terms;
                validation_policy_ = &validation;
                validate_order_ = [](const void *model, const OrderRequest &request,
                                     const InstrumentTermsRevision *revision,
                                     const MarketTimestamp at) {
                    return static_cast<const Selected *>(model)->validate(request, revision,
                                                                          at);
                };
            }

            template <typename Gate>
                requires requires(const Gate &gate, const RiskCandidate &candidate,
                                  const ExecutionRiskSnapshot &snapshot) {
                    { gate.evaluate(candidate, snapshot) }
                      -> std::same_as<Result<RiskGateDecision, HardRiskGateError>>;
                }
            void set_hard_risk_gate(const Gate &gate) {
                orders_.enable_live_order_index();
                hard_risk_model_ = std::addressof(gate);
                evaluate_hard_risk_ = [](const void *model, const RiskCandidate &candidate,
                                         const ExecutionRiskSnapshot &snapshot) {
                    return static_cast<const Gate *>(model)->evaluate(candidate, snapshot);
                };
            }

            void set_hard_risk_gate([[maybe_unused]] const detail::NoHardRiskGate &gate) noexcept {}

            template <CapitalExecutionPolicy CapitalPolicyType>
            void set_execution_capital_policy(const CapitalPolicyType &policy) noexcept {
                execution_capital_model_ = std::addressof(policy);
                evaluate_execution_capital_ = [](const void *model,
                                                 const CapitalExecutionSnapshot &snapshot,
                                                 const CapitalExecutionCandidate &candidate) {
                    return static_cast<const CapitalPolicyType *>(model)->evaluate_execution(
                            snapshot, candidate);
                };
            }

            [[nodiscard]] Result<RiskGateDecision, HardRiskGateError>
            evaluate_hard_risk(const RiskCandidate &candidate,
                               const MarketTimestamp as_of) const {
                using Outcome = Result<RiskGateDecision, HardRiskGateError>;
                if (evaluate_hard_risk_ == nullptr) {
                    return Outcome::success(RiskGateDecision{
                            .disposition = RiskGateDisposition::Allowed,
                            .maximum_quantity = std::nullopt,
                            .diagnostics = {},
                    });
                }
                const ExecutionRiskSnapshot snapshot{as_of, ledger_, std::addressof(orders_),
                                                     std::addressof(reservations_)};
                return evaluate_hard_risk_(hard_risk_model_, candidate, snapshot);
            }

            [[nodiscard]] CapitalExecutionResult evaluate_execution_capital(
                    const CapitalExecutionSnapshot &snapshot,
                    const CapitalExecutionCandidate &candidate) const {
                if (evaluate_execution_capital_ == nullptr) {
                    return CapitalExecutionResult::success(
                            CapitalExecutionDecision::accept());
                }
                return evaluate_execution_capital_(execution_capital_model_, snapshot,
                                                   candidate);
            }

            [[nodiscard]] Result<std::vector<Money>, CapitalReservationError>
            estimate_fee_reserve(const WorkingOrder &order,
                                 const MarketTimestamp as_of) const {
                using Outcome =
                        Result<std::vector<Money>, CapitalReservationError>;
                if (fee_reserve_estimator_ == nullptr) {
                    return Outcome::success(std::vector<Money>{});
                }
                return fee_reserve_estimator_(lifecycle_fee_model_, order, as_of);
            }

            template <typename Model>
            void set_lifecycle_fee_model(Model &model) noexcept {
                using Selected = std::remove_reference_t<Model>;
                lifecycle_fee_model_ = &model;
                if constexpr (FeeReserveEstimateModel<Selected>) {
                    fee_reserve_estimator_ =
                            [](const void *selected, const WorkingOrder &order,
                               const MarketTimestamp as_of)
                            -> Result<std::vector<Money>, CapitalReservationError> {
                        using Estimate =
                                Result<std::vector<Money>, CapitalReservationError>;
                        try {
                            const auto amounts =
                                    static_cast<const Selected *>(selected)->estimate_reserve(
                                            FeeReserveEstimateEvent{.order = order,
                                                                    .as_of = as_of});
                            std::vector<Money> copied;
                            if constexpr (std::ranges::sized_range<decltype(amounts)>) {
                                copied.reserve(std::ranges::size(amounts));
                            }
                            for (const auto amount : amounts) {
                                if (amount.scaled_units() != 0) {
                                    copied.push_back(amount);
                                }
                            }
                            return Estimate::success(std::move(copied));
                        } catch (const std::bad_alloc &) {
                            return Estimate::failure(
                                    CapitalReservationError::AllocationFailure);
                        } catch (const std::length_error &) {
                            return Estimate::failure(
                                    CapitalReservationError::AllocationFailure);
                        }
                    };
                } else {
                    fee_reserve_estimator_ = nullptr;
                }
                lifecycle_fee_handler_ =
                        [](ExecutionReplayState &owner, void *selected,
                           const std::span<const OrderLifecycleFeeEvent> events,
                           const ReplayContext &replay, const LifecycleFeeFinalizer finalize,
                           const void *context, const std::size_t extra_pending) {
                            if constexpr (OrderLifecycleFeeModel<Selected>) {
                                return owner.apply_lifecycle_fees(
                                        *static_cast<Selected *>(selected), events, replay, finalize,
                                        context, extra_pending);
                            } else {
                                const auto reserved =
                                        replay.reserve_pending_additional(extra_pending);
                                if (!reserved) {
                                    return Result<void, AccountingReplayError>::failure(
                                            reserved.error());
                                }
                                if (finalize) {
                                    finalize(context);
                                }
                                return Result<void, AccountingReplayError>::success();
                            }
                        };
            }

            template <typename Finalize>
            [[nodiscard]] Result<void, AccountingReplayError>
            commit_lifecycle_transition(const OrderLifecycleFeeEvent &event,
                                        const ReplayContext &replay, Finalize &&finalize,
                                        const std::size_t extra_pending = 0) {
                return commit_lifecycle_transitions(
                        std::span<const OrderLifecycleFeeEvent>{&event, 1}, replay,
                        std::forward<Finalize>(finalize), extra_pending);
            }

            template <typename Finalize>
            [[nodiscard]] Result<void, AccountingReplayError>
            commit_lifecycle_transitions(
                    const std::span<const OrderLifecycleFeeEvent> events,
                    const ReplayContext &replay,
                    Finalize
                            &&finalize, // NOLINT(cppcoreguidelines-missing-std-forward): callback
                                        // is borrowed by address for the atomic transaction.
                    const std::size_t extra_pending = 0) {
                using Callback = std::remove_cvref_t<Finalize>;
                const auto finish = [](const void *context) noexcept {
                    std::invoke(*static_cast<const Callback *>(context));
                };
                if (!lifecycle_fee_handler_) {
                    const auto reserved = replay.reserve_pending_additional(extra_pending);
                    if (!reserved) {
                        return Result<void, AccountingReplayError>::failure(reserved.error());
                    }
                    finish(std::addressof(finalize));
                    return Result<void, AccountingReplayError>::success();
                }
                return lifecycle_fee_handler_(*this, lifecycle_fee_model_, events, replay,
                                              finish, std::addressof(finalize),
                                              extra_pending);
            }

            [[nodiscard]] ExecutionReplayContext
            context(const MarketTimestamp now, const ReplayDispatchMetadata &metadata,
                    const ReplayContext &replay,
                    const std::optional<ReportDeliveryTiming> &report_timing =
                            std::nullopt) noexcept {
                return ExecutionReplayContext{*this, now, metadata, replay, report_timing};
            }

            [[nodiscard]] StrategyLifecycleContext lifecycle_context(
                    const StrategyLifecyclePhase phase) const noexcept {
                return StrategyLifecycleContext{*this, phase};
            }

            [[nodiscard]] const OrderSubmissions &order_submissions() const noexcept {
                return orders_;
            }

            [[nodiscard]] RiskSubmissionResult
            submit(OrderSubmissionId key, const OrderRequest &request,
                   MarketTimestamp now, const ReplayContext &replay,
                   std::optional<OrderGroupId> group = std::nullopt,
                   OrderLifecycleFeeKind lifecycle_kind = OrderLifecycleFeeKind::Accepted,
                   const WorkingOrder *lifecycle_before = nullptr,
                   bool defer_lifecycle_fee = false,
                   std::span<const Money> reserve_amounts = {},
                   CapitalReservationRemainderPolicy remainder_policy =
                           CapitalReservationRemainderPolicy::ProportionalToOpenQuantity,
                   std::optional<RiskCandidateSource> candidate_source = std::nullopt);

            [[nodiscard]] Result<OrderRequest, OrderSubmissionError>
            prepare_batch_request(const OrderRequest &request, MarketTimestamp now) const;

            [[nodiscard]] std::optional<RiskSubmissionResult>
            retry_batch_submission(OrderSubmissionId key,
                                   const OrderRequest &request,
                                   const IntentTimes &timing) const;

            [[nodiscard]] RiskSubmissionResult submit_batch_intent(
                    const DirectOrderIntent &representative,
                    std::span<const DirectOrderIntent> coalesced_sources,
                    MarketTimestamp now, const ReplayContext &replay,
                    std::span<const Money> reserve_amounts = {},
                    CapitalReservationRemainderPolicy remainder_policy =
                            CapitalReservationRemainderPolicy::ProportionalToOpenQuantity);

            [[nodiscard]] bool try_begin_intent_batch() noexcept {
                if (submitting_ || batch_preflighting_) {
                    return false;
                }
                batch_preflighting_ = true;
                return true;
            }
            void end_intent_batch() noexcept { batch_preflighting_ = false; }

            [[nodiscard]] bool select_or_validate_target_execution_profile(
                    const ExecutionProfileId profile) noexcept {
                if (profile.value() == 0) {
                    return false;
                }
                if (!target_execution_profile_) {
                    target_execution_profile_ = profile;
                }
                return *target_execution_profile_ == profile;
            }

            enum class TargetSourceRegistration : std::uint8_t {
                Inserted,
                Existing,
                Conflict,
                AllocationFailure,
            };

            [[nodiscard]] TargetSourceRegistration register_target_submission(
                    const OrderSubmissionId submission_id, const PositionTargetKey &target_key,
                    const IntentRevision revision) noexcept {
                const auto found = target_submission_sources_.find(submission_id);
                if (found != target_submission_sources_.end()) {
                    return found->second.first == target_key && found->second.second == revision
                                   ? TargetSourceRegistration::Existing
                                   : TargetSourceRegistration::Conflict;
                }
                try {
                    target_submission_sources_.emplace(submission_id,
                                                       std::pair{target_key, revision});
                } catch (const std::bad_alloc &) {
                    return TargetSourceRegistration::AllocationFailure;
                }
                return TargetSourceRegistration::Inserted;
            }

            void rollback_target_submission(const OrderSubmissionId submission_id) noexcept {
                target_submission_sources_.erase(submission_id);
            }

            [[nodiscard]] Result<void, OrderGroupError>
            create_oco_group(OcoGroupDefinition definition);
            [[nodiscard]] RiskSubmissionResult
            submit_oco_member(OrderGroupId group_id, OrderSubmissionId key,
                              const OrderRequest &request, MarketTimestamp now,
                              const ReplayContext &replay,
                              bool defer_lifecycle_fee = false,
                              std::span<const Money> reserve_amounts = {},
                              CapitalReservationRemainderPolicy remainder_policy =
                                      CapitalReservationRemainderPolicy::ProportionalToOpenQuantity);
            [[nodiscard]] Result<void, OrderBracketError>
            create_bracket(
                    const BracketDefinition &definition, MarketTimestamp now,
                    const ReplayContext &replay,
                    std::span<const OrderCapitalReservationProposal> reservations = {});

            [[nodiscard]] Result<OrderCancelReceipt, OrderCancelError>
            cancel(OrderCancelRequestId request_id, OrderId order_id, MarketTimestamp now,
                   const ReplayContext &replay,
                   OrderClosureReason reason = OrderClosureReason::UserRequest);

            [[nodiscard]] std::optional<WorkingOrder>
            order(const OrderId id) const noexcept {
                if (const auto visible = visible_orders_.find(id);
                    visible != visible_orders_.end()) {
                    if (visible->second.hidden_until_report) {
                        return std::nullopt;
                    }
                    return visible->second.state;
                }
                return orders_.find(id);
            }

            [[nodiscard]] std::optional<OrderRequest>
            original_request(const OrderId id) const noexcept {
                return orders_.original_request(id);
            }

            [[nodiscard]] std::optional<WorkingOrder>
            registered_order(const OrderId id) const noexcept {
                return orders_.find(id);
            }

            [[nodiscard]] std::optional<Money>
            cash(const CurrencyId currency_id) const noexcept {
                if (const auto visible = visible_cash_.find(currency_id);
                    visible != visible_cash_.end()) {
                    return visible->second.state;
                }
                return (ledger_ != nullptr) ? ledger_->cash(currency_id) : std::nullopt;
            }

            [[nodiscard]] std::optional<Position>
            position(const InstrumentId instrument_id) const noexcept {
                if (const auto visible = visible_positions_.find(instrument_id);
                    visible != visible_positions_.end()) {
                    return visible->second.state;
                }
                return (ledger_ != nullptr) ? ledger_->position(instrument_id)
                                            : std::nullopt;
            }

            template <typename Policy>
            [[nodiscard]] Result<void, ExecutionReplayError>
            prepare_execution(const ReplayEvent &event, const ReplayContext &replay,
                              Policy &policy, const QuoteQualityPolicy &quality) {
                using Outcome = Result<void, ExecutionReplayError>;
                const auto prepare = [&](auto &trigger) {
                    return prepare_impl<ExecutionReplayError>(
                            event, replay, policy, trigger, quality,
                            [this, &event, &replay](const Fill &fill, const WorkingOrder &order,
                                                    const ExecutionId execution,
                                                    const OrderClosureReason cancel_reason) {
                                return apply(fill, order, execution, event.available_at(), replay,
                                             cancel_reason);
                            },
                            [] { return Outcome::success(); });
                };
                if constexpr (requires { policy.stop_trigger_policy(); }) {
                    using Trigger =
                            std::remove_reference_t<decltype(policy.stop_trigger_policy())>;
                    if constexpr (StopTriggerPolicy<Trigger>) {
                        return prepare(policy.stop_trigger_policy());
                    }
                }
                BuiltinTriggerOnly builtin_only;
                return prepare(builtin_only);
            }

            template <typename Policy, CashPostingModel CashModel, FeeModel Model,
                      typename BeforeStrategy>
            [[nodiscard]] Result<void, AccountingReplayError> prepare_accounted(
                    const ReplayEvent &event, Policy &policy,
                    const QuoteQualityPolicy &quality, const ReplayContext &replay,
                    CashModel &cash_model, Model &fee_model,
                    BeforeStrategy &&before_strategy) { // NOLINT(cppcoreguidelines-missing-std-forward):
                                                        // callback is borrowed by nested
                                                        // closures and invoked as a lvalue.
                set_lifecycle_fee_model(fee_model);
                const auto prepare = [&](auto &trigger) {
                    return prepare_impl<AccountingReplayError>(
                            event, replay, policy, trigger, quality,
                            [this, &event, &replay, &cash_model,
                             &fee_model](const Fill &fill, const WorkingOrder &order,
                                         const ExecutionId execution,
                                         const OrderClosureReason cancel_reason) {
                                return apply_accounted_resolving_capital(
                                        fill, order, execution, event.available_at(), replay,
                                        cash_model, fee_model, cancel_reason);
                            },
                            [this, &event, &replay, &before_strategy] {
                                if (auto transfer = apply_cash_transfer_event(event); !transfer) {
                                    return transfer;
                                }
                                if (auto fee = apply_fee_event(event); !fee) {
                                    return fee;
                                }
                                return std::invoke(before_strategy, event, replay);
                            });
                };
                if constexpr (requires { policy.stop_trigger_policy(); }) {
                    using Trigger =
                            std::remove_reference_t<decltype(policy.stop_trigger_policy())>;
                    if constexpr (StopTriggerPolicy<Trigger>) {
                        return prepare(policy.stop_trigger_policy());
                    }
                }
                BuiltinTriggerOnly builtin_only;
                return prepare(builtin_only);
            }

            template <typename Policy, typename Handler>
            [[nodiscard]] Result<void, ExecutionReplayError>
            notify_execution(const ReplayEvent &event, const ReplayContext &replay,
                             Policy &policy, Handler &strategy) {
                return notify_impl<ExecutionReplayError>(
                        event, replay, policy, strategy,
                        [this, &event, &replay](const Fill &fill, const WorkingOrder &order,
                                                const ExecutionId execution,
                                                const OrderClosureReason cancel_reason) {
                            return apply(fill, order, execution, event.available_at(), replay,
                                         cancel_reason);
                        });
            }

            template <typename Policy, typename Handler, CashPostingModel CashModel,
                      FeeModel Model>
            [[nodiscard]] Result<void, AccountingReplayError>
            notify_accounted(const ReplayEvent &event, const ReplayContext &replay,
                             Policy &policy, Handler &strategy, CashModel &cash_model,
                             Model &fee_model) {
                set_lifecycle_fee_model(fee_model);
                return notify_impl<AccountingReplayError>(
                        event, replay, policy, strategy,
                        [this, &event, &replay, &cash_model,
                         &fee_model](const Fill &fill, const WorkingOrder &order,
                                     const ExecutionId execution,
                                     const OrderClosureReason cancel_reason) {
                            return apply_accounted_resolving_capital(
                                    fill, order, execution, event.available_at(), replay,
                                    cash_model, fee_model, cancel_reason);
                        });
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error>
            finish_at_run_end(const std::optional<MarketTimestamp> run_ended_at,
                              const ReplayContext &replay) {
                return finish_run<Error>(run_ended_at, replay);
            }

        private:
            friend class DepthAccountingReplay;

            template <typename Model>
            [[nodiscard]] Result<void, AccountingReplayError> apply_lifecycle_fees(
                    Model &model, const std::span<const OrderLifecycleFeeEvent> events,
                    const ReplayContext &replay, const LifecycleFeeFinalizer transition,
                    const void *transition_context, const std::size_t extra_pending) {
                using Outcome = Result<void, AccountingReplayError>;
                using Proposal = Model::Proposal;
                std::vector<Proposal> proposals;
                proposals.reserve(events.size());
                std::vector<OrderLifecycleFeePostingBatch> batches;
                batches.reserve(events.size());
                std::vector<ReplayEvent> deferred_events;
                std::vector<FeePosting> immediately_due;
                const auto now = replay.current_time().value_or(
                        events.empty() ? MarketTimestamp{} : events.front().effective_at);
                for (const auto &event : events) {
                    proposals.emplace_back(model.prepare_lifecycle(event));
                    const auto proposed = proposals.back().postings();
                    std::vector<FeePosting> postings;
                    if constexpr (std::ranges::sized_range<decltype(proposed)>) {
                        postings.reserve(std::ranges::size(proposed));
                    }
                    for (const auto &fee : proposed) {
                        const auto fee_order = fee.order_id();
                        const auto fee_submission = fee.submission_id();
                        const auto *submission =
                                std::get_if<OrderSubmissionId>(&event.id.source);
                        const bool correctly_attributed =
                                event.id.order_id
                                        ? fee_order == event.id.order_id && !fee_submission
                                        : !fee_order && submission && fee_submission == *submission;
                        if (!correctly_attributed) {
                            return Outcome::failure(LedgerError::FeeAttributionMismatch);
                        }
                        if (fee.posting_time < event.effective_at) {
                            return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                        }
                        if (fee.posting_time > now) {
                            const auto scheduled =
                                    ReplayEvent::from_payload(fee, fee.posting_time);
                            if (!scheduled) {
                                return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                            }
                            deferred_events.push_back(*scheduled);
                        } else {
                            immediately_due.push_back(fee);
                        }
                        postings.push_back(fee);
                    }
                    batches.push_back({.id = event.id,
                                       .effective_at = event.effective_at,
                                       .fees = std::move(postings)});
                }
                if (!deferred_events.empty() || extra_pending != 0) {
                    if (deferred_events.size() > deferred_events.max_size() - extra_pending) {
                        throw std::length_error(
                                "lifecycle fee event batch exceeds vector maximum size");
                    }
                    const auto reserved = replay.reserve_pending_additional(
                            deferred_events.size() + extra_pending);
                    if (!reserved) {
                        return Outcome::failure(reserved.error());
                    }
                }

                const auto finalize = [&]() noexcept {
                    for (const auto &deferred : deferred_events) {
                        if (!replay.schedule(deferred)) {
                            std::terminate();
                        }
                    }
                    for (auto &proposal : proposals) {
                        model.commit(std::move(proposal));
                    }
                    for (const auto &fee : immediately_due) {
                        update_fee_visibility(fee);
                    }
                    if (transition) {
                        transition(transition_context);
                    }
                };
                const auto posted = ledger_->apply_order_lifecycle_fee_batches(
                        std::move(batches), now, finalize);
                if (!posted) {
                    return Outcome::failure(posted.error());
                }
                return Outcome::success();
            }

            void update_fee_visibility(const FeePosting &fee) noexcept {
                if (auto visible = visible_cash_.find(fee.amount.currency_id());
                    visible != visible_cash_.end()) {
                    CashBalance projected{visible->second.state};
                    if (projected.apply_fee(fee)) {
                        visible->second.state = projected.amount();
                    }
                }
                for (auto &[execution, pending] : pending_visibility_) {
                    static_cast<void>(execution);
                    const auto target =
                            std::ranges::find(pending.cash_after, fee.amount.currency_id(),
                                              [](const auto &entry) { return entry.first; });
                    if (target != pending.cash_after.end()) {
                        CashBalance projected{target->second};
                        if (projected.apply_fee(fee)) {
                            target->second = projected.amount();
                        }
                    }
                }
            }

            void update_cash_transfer_visibility(const CashPosting &posting) noexcept {
                const auto apply_transfer = [&posting](Money &amount) noexcept {
                    CashBalance projected{amount};
                    if (projected.apply_cash(posting.amount)) {
                        amount = projected.amount();
                    }
                };
                if (auto visible = visible_cash_.find(posting.amount.currency_id());
                    visible != visible_cash_.end()) {
                    apply_transfer(visible->second.state);
                }
                for (auto &[execution, pending] : pending_visibility_) {
                    static_cast<void>(execution);
                    const auto target = std::ranges::find(
                            pending.cash_after, posting.amount.currency_id(),
                            [](const auto &entry) { return entry.first; });
                    if (target != pending.cash_after.end()) {
                        apply_transfer(target->second);
                    }
                }
            }

            [[nodiscard]] Result<void, AccountingReplayError>
            apply_cash_transfer_event(const ReplayEvent &event) {
                using Outcome = Result<void, AccountingReplayError>;
                const auto *posting = std::get_if<CashPosting>(&event.payload());
                if (posting == nullptr) {
                    return Outcome::success();
                }
                if (event.available_at() != posting->posting_time) {
                    return Outcome::failure(LedgerError::CashPostingTimeMismatch);
                }
                const auto applied = ledger_->apply_cash_transfer(*posting);
                if (!applied) {
                    return Outcome::failure(applied.error());
                }
                update_cash_transfer_visibility(*posting);
                return Outcome::success();
            }

            [[nodiscard]] Result<void, AccountingReplayError>
            apply_fee_event(const ReplayEvent &event) {
                using Outcome = Result<void, AccountingReplayError>;
                const auto *fee = std::get_if<FeePosting>(&event.payload());
                if (fee == nullptr) {
                    return Outcome::success();
                }
                if (event.available_at() != fee->posting_time) {
                    return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                }
                std::optional<CapitalReservationBook::PreparedChange> staged_reserve;
                if (const auto order_id = fee->order_id(); order_id &&
                                                           fee->amount.scaled_units() > 0) {
                    auto staged = reservations_.prepare_fee_settlement(*order_id, fee->amount);
                    if (!staged) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    staged_reserve.emplace(std::move(staged).value());
                }
                if (const auto applied = ledger_->apply_fee(*fee); !applied) {
                    return Outcome::failure(applied.error());
                }
                if (staged_reserve) {
                    staged_reserve->commit();
                }
                update_fee_visibility(*fee);
                return Outcome::success();
            }

            struct PendingOrder {
                MarketTimestamp accepted_at;
                OrderId id{};
            };

            struct PendingArrival {
                MarketTimestamp effective_at;
                OrderId id{};
            };

            struct OrderRangeEnd {
                OrderId id{};
            };

            struct LaterArrival {
                [[nodiscard]] bool operator()(const PendingArrival &left,
                                              const PendingArrival &right) const noexcept {
                    if (left.effective_at != right.effective_at) {
                        return left.effective_at > right.effective_at;
                    }
                    return left.id > right.id;
                }
            };

            struct ReduceOnlyCapacity {
                bool position_can_be_reduced{};
                bool valid{true};
                Quantity quantity;
            };

            struct OcoGroupState {
                OcoGroupDefinition definition;
                Quantity filled;
                Quantity active_capacity;
                std::vector<OrderId> members;
                OrderId first_member{};
            };

            [[nodiscard]] std::optional<OrderSubmissionError>
            reduce_only_admission_error(const OrderRequest &request) const noexcept;
            [[nodiscard]] ReduceOnlyCapacity
            reduce_only_capacity(const WorkingOrder &order) const noexcept;

            struct CancelDecision {
                OrderId order_id;
                OrderCancelReceipt receipt;
                MarketTimestamp requested_at;
                MarketTimestamp effective_at;
                OrderClosureReason closure_reason;
                std::optional<ReportDeliveryTiming> report_timing;
                std::optional<WorkingOrder> reported_order_state;
                bool report_pending_state{};
            };

            struct ExpiringOrder {
                MarketTimestamp expires_at;
                OrderId id{};
            };

            struct EarlierExpiry {
                [[nodiscard]] bool operator()(const ExpiringOrder &left,
                                              const ExpiringOrder &right) const noexcept {
                    if (left.expires_at != right.expires_at) {
                        return left.expires_at > right.expires_at;
                    }
                    return left.id > right.id;
                }
            };

            template <typename State>
            struct VisibleSnapshot {
                State state;
                std::size_t pending_reports{};
                std::uint64_t revision{};
                bool hidden_until_report{};
            };

            struct PendingVisibility {
                Fill fill;
                WorkingOrder order_after;
                std::vector<std::pair<CurrencyId, Money>> cash_after;
                std::optional<Position> position_after;
                ReportDeliveryTiming timing;
            };

            struct PendingOrderUpdate {
                OrderUpdate report;
                WorkingOrder state;
                ReportDeliveryTiming timing;
            };

            struct StagedOrderReport {
                OrderId id;
                OrderSubmissionId submission;
                bool inserted_visible{};
            };

            class OrderUpdateVisibilityStage {
            public:
                template <typename SnapshotFor>
                OrderUpdateVisibilityStage(ExecutionReplayState &owner,
                                           const std::span<const OrderUpdate> reports,
                                           const std::span<const ReportDeliveryTiming> timings,
                                           // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): this visitor is invoked repeatedly as an lvalue.
                                           SnapshotFor &&snapshot_for)
                    : owner_{&owner} {
                    if (reports.size() != timings.size()) {
                        throw std::logic_error("Order report timing count does not match reports");
                    }
                    staged_.reserve(reports.size());
                    try {
                        auto timing = timings.begin();
                        for (const auto &report : reports) {
                            const auto &report_timing = *timing;
                            ++timing;
                            if (!report.order_id()) {
                                continue;
                            }
                            const auto id = *report.order_id();
                            const auto before = owner.orders_.find(id);
                            if (!before) {
                                throw std::logic_error("Order update refers to an unknown order");
                            }
                            const auto [visible, inserted_visible] =
                                    owner.visible_orders_.try_emplace(
                                            id, VisibleSnapshot<WorkingOrder>{.state = *before,
                                                                              .pending_reports = 0});
                            if (inserted_visible) {
                                visible->second.hidden_until_report =
                                        report_timing.kind == OrderReportKind::Acknowledgement;
                            }
                            static_cast<void>(visible);
                            try {
                                const auto [pending, inserted_pending] =
                                        owner.pending_order_updates_.try_emplace(report.submission_id());
                                static_cast<void>(inserted_pending);
                                auto &queue = pending->second;
                                if (!queue.empty() &&
                                    queue.back().report.order_id() != report.order_id()) {
                                    throw std::logic_error(
                                            "Submission ID refers to a different visible order");
                                }
                                queue.push_back(PendingOrderUpdate{
                                        .report = report,
                                        .state = std::invoke(snapshot_for, report),
                                        .timing = report_timing,
                                });
                                staged_.push_back({.id = id,
                                                   .submission = report.submission_id(),
                                                   .inserted_visible = inserted_visible});
                            } catch (...) {
                                if (auto pending = owner.pending_order_updates_.find(
                                            report.submission_id());
                                    pending != owner.pending_order_updates_.end() &&
                                    pending->second.empty()) {
                                    owner.pending_order_updates_.erase(pending);
                                }
                                if (inserted_visible) {
                                    owner.visible_orders_.erase(id);
                                }
                                throw;
                            }
                        }
                    } catch (...) {
                        rollback();
                        throw;
                    }
                }

                OrderUpdateVisibilityStage(const OrderUpdateVisibilityStage &) = delete;
                OrderUpdateVisibilityStage &
                operator=(const OrderUpdateVisibilityStage &) = delete;
                OrderUpdateVisibilityStage &
                operator=(OrderUpdateVisibilityStage &&) = delete;
                OrderUpdateVisibilityStage(OrderUpdateVisibilityStage &&other) noexcept
                    : owner_{std::exchange(other.owner_, nullptr)},
                      staged_{std::move(other.staged_)} {}

                ~OrderUpdateVisibilityStage() { rollback(); }

                void commit() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    for (const auto &entry : staged_) {
                        ++owner_->visible_orders_.find(entry.id)->second.pending_reports;
                    }
                    owner_ = nullptr;
                }

            private:
                void rollback() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    for (auto &entry : std::views::reverse(staged_)) {
                        auto pending = owner_->pending_order_updates_.find(entry.submission);
                        if (pending != owner_->pending_order_updates_.end()) {
                            pending->second.pop_back();
                            if (pending->second.empty()) {
                                owner_->pending_order_updates_.erase(pending);
                            }
                        }
                        if (entry.inserted_visible) {
                            owner_->visible_orders_.erase(entry.id);
                        }
                    }
                    owner_ = nullptr;
                }

                ExecutionReplayState *owner_{};
                std::vector<StagedOrderReport> staged_;
            };

            class VisibilityStage {
            public:
                VisibilityStage(
                        ExecutionReplayState &owner, const Fill &fill,
                        const WorkingOrder &order_before, // NOLINT(bugprone-easily-swappable-parameters):
                                                          // ordered before/after states are a
                                                          // single visibility transition.
                        const WorkingOrder &order_after,
                        std::vector<std::pair<CurrencyId, Money>> cash_after = {},
                        const std::optional<Position> &position_after = std::nullopt,
                        const ReportDeliveryTiming &timing = {})
                    : owner_{&owner}, execution_{fill.execution_id()},
                      order_{fill.order_id()} {
                    owner.visible_orders_.try_emplace(
                            order_, VisibleSnapshot<WorkingOrder>{.state = order_before,
                                                                  .pending_reports = 0});
                    for (const CurrencyId currency : cash_after | std::views::keys) {
                        if (const auto before = owner.ledger_->cash(currency)) {
                            owner.visible_cash_.try_emplace(
                                    currency,
                                    VisibleSnapshot<Money>{.state = *before, .pending_reports = 0});
                        }
                    }
                    if (position_after) {
                        const auto instrument = fill.instrument_id();
                        const auto before = owner.ledger_->position(instrument);
                        owner.visible_positions_.try_emplace(
                                instrument, VisibleSnapshot<std::optional<Position>>{
                                                    .state = before, .pending_reports = 0});
                    }
                    const auto [entry, inserted] = owner.pending_visibility_.emplace(
                            execution_, PendingVisibility{.fill = fill,
                                                          .order_after = order_after,
                                                          .cash_after = std::move(cash_after),
                                                          .position_after = position_after,
                                                          .timing = timing});
                    static_cast<void>(entry);
                    if (!inserted) {
                        throw std::logic_error("Execution visibility ID was already staged");
                    }
                }

                VisibilityStage(const VisibilityStage &) = delete;
                VisibilityStage &operator=(const VisibilityStage &) = delete;
                VisibilityStage(VisibilityStage &&) = delete;
                VisibilityStage &operator=(VisibilityStage &&) = delete;

                ~VisibilityStage() = default;

                /// Publishes the already allocated visibility record after state commit.
                void commit() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    ++owner_->visible_orders_.find(order_)->second.pending_reports;
                    const auto pending = owner_->pending_visibility_.find(execution_);
                    for (const CurrencyId currency :
                         pending->second.cash_after | std::views::keys) {
                        if (const auto found = owner_->visible_cash_.find(currency);
                            found != owner_->visible_cash_.end()) {
                            ++found->second.pending_reports;
                        }
                    }
                    if (pending->second.position_after) {
                        const auto instrument = pending->second.fill.instrument_id();
                        if (const auto found = owner_->visible_positions_.find(instrument);
                            found != owner_->visible_positions_.end()) {
                            ++found->second.pending_reports;
                        }
                    }
                    owner_ = nullptr;
                }

            private:
                ExecutionReplayState *owner_{};
                ExecutionId execution_{};
                OrderId order_{};
            };

            class CancelVisibilityStage {
            public:
                CancelVisibilityStage(ExecutionReplayState &owner, const WorkingOrder &before)
                    : owner_{&owner}, order_{before.id()} {
                    const auto [visible, inserted] = owner.visible_orders_.try_emplace(
                            order_, VisibleSnapshot<WorkingOrder>{.state = before,
                                                                  .pending_reports = 0,
                                                                  .revision = 0});
                    static_cast<void>(visible);
                    inserted_visible_ = inserted;
                }
                CancelVisibilityStage(const CancelVisibilityStage &) = delete;
                CancelVisibilityStage &operator=(const CancelVisibilityStage &) = delete;
                CancelVisibilityStage(CancelVisibilityStage &&other) noexcept
                    : owner_{std::exchange(other.owner_, nullptr)}, order_{other.order_},
                      inserted_visible_{other.inserted_visible_} {}
                CancelVisibilityStage &operator=(CancelVisibilityStage &&) = delete;
                ~CancelVisibilityStage() noexcept { rollback(); }

                void commit() noexcept {
                    if (owner_ == nullptr) {
                        return;
                    }
                    const auto visible = owner_->visible_orders_.find(order_);
                    if (visible == owner_->visible_orders_.end()) {
                        std::terminate();
                    }
                    ++visible->second.pending_reports;
                    owner_ = nullptr;
                }

            private:
                void rollback() noexcept {
                    if (owner_ != nullptr && inserted_visible_) {
                        owner_->visible_orders_.erase(order_);
                    }
                    owner_ = nullptr;
                }

                ExecutionReplayState *owner_{};
                OrderId order_{};
                bool inserted_visible_{};
            };

            [[nodiscard]] VisibilityStage stage_visibility(
                    const Fill &fill, const WorkingOrder &before, const WorkingOrder &after,
                    std::vector<std::pair<CurrencyId, Money>> cash_after = {},
                    const std::optional<Position> &position_after = std::nullopt,
                    const ReportDeliveryTiming &timing = {}) {
                return VisibilityStage{
                        *this, fill, before, after, std::move(cash_after), position_after,
                        timing};
            }

            [[nodiscard]] CancelVisibilityStage stage_cancel_visibility(
                    const WorkingOrder &before) {
                return CancelVisibilityStage{*this, before};
            }

            template <typename SnapshotFor>
            [[nodiscard]] OrderUpdateVisibilityStage
            stage_order_update_visibility(const std::span<const OrderUpdate> reports,
                                          const std::span<const ReportDeliveryTiming> timings,
                                          SnapshotFor &&snapshot_for) {
                return OrderUpdateVisibilityStage{
                        *this, reports, timings, std::forward<SnapshotFor>(snapshot_for)};
            }

            [[nodiscard]] std::optional<ReportDeliveryTiming> publish_order_update_report(
                    const OrderUpdate &report,
                    const MarketTimestamp strategy_visible_at) noexcept {
                const auto pending = pending_order_updates_.find(report.submission_id());
                if (pending == pending_order_updates_.end() || pending->second.empty()) {
                    return std::nullopt;
                }
                const auto staged = std::ranges::find_if(
                        pending->second,
                        [&report, strategy_visible_at](const PendingOrderUpdate &candidate) {
                            const auto &expected = candidate.report;
                            return candidate.timing.strategy_visible_at == strategy_visible_at &&
                                   expected.order_id() == report.order_id() &&
                                   expected.effective_at() == report.effective_at() &&
                                   expected.filled_quantity() == report.filled_quantity() &&
                                   expected.open_quantity() == report.open_quantity() &&
                                   expected.instrument_id() == report.instrument_id() &&
                                   expected.status() == report.status() &&
                                   expected.closure_reason() == report.closure_reason() &&
                                   expected.is_triggered() == report.is_triggered();
                        });
                if (staged == pending->second.end()) {
                    return std::nullopt;
                }
                const auto reported_id = report.order_id();
                if (!reported_id) {
                    return std::nullopt;
                }
                const auto timing = staged->timing;
                const auto id = *reported_id;
                if (auto visible = visible_orders_.find(id); visible != visible_orders_.end()) {
                    visible->second.hidden_until_report = false;
                    if (timing.order_state_revision >= visible->second.revision) {
                        visible->second.state = staged->state;
                        visible->second.revision = timing.order_state_revision;
                    }
                    if (visible->second.pending_reports != 0) {
                        --visible->second.pending_reports;
                    }
                    if (visible->second.pending_reports == 0) {
                        visible_orders_.erase(visible);
                    }
                }
                pending->second.erase(staged);
                if (pending->second.empty()) {
                    pending_order_updates_.erase(pending);
                }
                return timing;
            }

            [[nodiscard]] std::optional<ReportDeliveryTiming> publish_fill_report(
                    const Fill &fill) noexcept {
                const auto pending = pending_visibility_.find(fill.execution_id());
                if (pending == pending_visibility_.end() || pending->second.fill != fill) {
                    return std::nullopt;
                }
                const auto timing = pending->second.timing;
                if (auto visible = visible_orders_.find(fill.order_id());
                    visible != visible_orders_.end()) {
                    visible->second.hidden_until_report = false;
                    if (timing.order_state_revision >= visible->second.revision) {
                        visible->second.state = pending->second.order_after;
                        visible->second.revision = timing.order_state_revision;
                    }
                    if (--visible->second.pending_reports == 0) {
                        visible_orders_.erase(visible);
                    }
                }
                for (const auto &[currency, after] : pending->second.cash_after) {
                    if (auto visible = visible_cash_.find(currency);
                        visible != visible_cash_.end()) {
                        if (pending->second.timing.order_state_revision >=
                            visible->second.revision) {
                            visible->second.state = after;
                            visible->second.revision =
                                    pending->second.timing.order_state_revision;
                        }
                        if (--visible->second.pending_reports == 0) {
                            visible_cash_.erase(visible);
                        }
                    }
                }
                if (pending->second.position_after) {
                    const auto instrument = pending->second.fill.instrument_id();
                    if (auto visible = visible_positions_.find(instrument);
                        visible != visible_positions_.end()) {
                        if (pending->second.timing.order_state_revision >=
                            visible->second.revision) {
                            visible->second.state = pending->second.position_after;
                            visible->second.revision =
                                    pending->second.timing.order_state_revision;
                        }
                        if (--visible->second.pending_reports == 0) {
                            visible_positions_.erase(visible);
                        }
                    }
                }
                pending_visibility_.erase(pending);
                return timing;
            }

            [[nodiscard]] std::optional<ReportDeliveryTiming> publish_cancel_report(
                    const OrderCancelReport &report) noexcept {
                const auto decision = cancel_requests_.find(report.request_id());
                if (decision == cancel_requests_.end() ||
                    decision->second.order_id != report.order_id() ||
                    !decision->second.report_timing) {
                    return std::nullopt;
                }
                const auto timing =
                        decision->second.report_timing.value_or(ReportDeliveryTiming{});
                if (decision->second.report_pending_state) {
                    if (auto visible = visible_orders_.find(report.order_id());
                        visible != visible_orders_.end()) {
                        visible->second.hidden_until_report = false;
                        if (decision->second.reported_order_state &&
                            timing.order_state_revision >= visible->second.revision) {
                            visible->second.state =
                                    *decision->second.reported_order_state;
                            visible->second.revision = timing.order_state_revision;
                        }
                        if (visible->second.pending_reports != 0) {
                            --visible->second.pending_reports;
                        }
                        if (visible->second.pending_reports == 0) {
                            visible_orders_.erase(visible);
                        }
                    }
                }
                decision->second.report_pending_state = false;
                decision->second.reported_order_state.reset();
                decision->second.report_timing.reset();
                return timing;
            }

            [[nodiscard]] std::optional<std::vector<std::pair<CurrencyId, Money>>>
            cash_after_execution(const CashPosting &posting,
                                 const std::span<const FeePosting> fees) const {
                std::vector<std::pair<CurrencyId, CashBalance>> balances;
                if (fees.size() < balances.max_size()) {
                    balances.reserve(fees.size() + 1);
                }
                const auto find_or_open = [&](const CurrencyId currency) -> CashBalance * {
                    const auto found = std::ranges::find(
                            balances, currency, [](const auto &entry) { return entry.first; });
                    if (found != balances.end()) {
                        return &found->second;
                    }
                    const auto before = ledger_->cash(currency);
                    if (!before) {
                        return nullptr;
                    }
                    balances.emplace_back(currency, CashBalance{*before});
                    return &balances.back().second;
                };
                auto *trade_balance = find_or_open(posting.amount.currency_id());
                if ((trade_balance == nullptr) || !trade_balance->apply_posting(posting)) {
                    return std::nullopt;
                }
                for (const auto &fee : fees) {
                    auto *balance = find_or_open(fee.amount.currency_id());
                    if ((balance == nullptr) || !balance->apply_fee(fee)) {
                        return std::nullopt;
                    }
                }
                std::vector<std::pair<CurrencyId, Money>> result;
                result.reserve(balances.size());
                for (const auto &[currency, balance] : balances) {
                    result.emplace_back(currency, balance.amount());
                }
                return result;
            }

            [[nodiscard]] std::optional<Position>
            position_after_execution(const Fill &fill) const noexcept {
                auto projected = ledger_->position(fill.instrument_id())
                                         .value_or(Position{fill.instrument_id()});
                if (!projected.apply_fill(fill)) {
                    return std::nullopt;
                }
                return projected;
            }

            [[nodiscard]] static std::optional<InstrumentId>
            observed_instrument(const ReplayEvent &event);
            [[nodiscard]] static std::optional<Price>
            stop_trigger_price(const ReplayEvent &event,
                               const OrderRequest &request) noexcept {
                const auto source = request.stop_trigger_source();
                if (!source) {
                    return std::nullopt;
                }
                if (*source == StopTriggerSource::TradePrice) {
                    const auto *print = std::get_if<TradePrintEvent>(&event.payload());
                    return (print != nullptr) &&
                                           print->instrument_id == request.instrument_id()
                                   ? std::optional{print->trade.price}
                                   : std::nullopt;
                }
                if (*source == StopTriggerSource::ExecutableQuote) {
                    const auto *quote = std::get_if<QuoteEvent>(&event.payload());
                    if ((quote == nullptr) ||
                        quote->instrument_id != request.instrument_id()) {
                        return std::nullopt;
                    }
                    const auto &side = request.side() == OrderSide::Buy
                                               ? quote->top_of_book.ask
                                               : quote->top_of_book.bid;
                    if (!side) {
                        return std::nullopt;
                    }
                    return side->price;
                }
                if (*source == StopTriggerSource::CompletedBarRange) {
                    const auto *bar = std::get_if<BarEvent>(&event.payload());
                    if ((bar == nullptr) || bar->instrument_id() != request.instrument_id()) {
                        return std::nullopt;
                    }
                    if (!bar->bar().has_consistent_prices()) {
                        return std::nullopt;
                    }
                    return request.side() == OrderSide::Buy ? bar->bar().high
                                                            : bar->bar().low;
                }
                return std::nullopt;
            }

            void expire_standing_quotes(MarketTimestamp now);
            void update_standing_quote(const QuoteEvent &quote, MarketTimestamp now,
                                       bool usable);

            template <typename Error, typename Policy, typename TriggerPolicy,
                      typename Apply, typename BeforeStrategy>
            [[nodiscard]] Result<void, Error>
            prepare_impl(const ReplayEvent &event, const ReplayContext &replay,
                         Policy &policy, TriggerPolicy &trigger_policy,
                         const QuoteQualityPolicy &quality,
                         Apply &&apply_fill,                 // NOLINT(cppcoreguidelines-missing-std-forward):
                                                             // callback is reused by the transaction.
                         BeforeStrategy &&before_strategy) { // NOLINT(cppcoreguidelines-missing-std-forward):
                                                             // callbacks are reused by
                                                             // the matching transaction.
                if (const auto expired =
                            expire_orders_at<Error>(event.available_at(), false, replay);
                    !expired) {
                    return expired;
                }
                if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                    expire_standing_quotes(event.available_at());
                    if (const auto due = match_due_arrivals<Error>(
                                event.available_at(), replay, policy, apply_fill);
                        !due) {
                        return due;
                    }
                }
                if (const auto *control =
                            std::get_if<ReplayControlEvent>(&event.payload())) {
                    if (control->kind() == ReplayControlKind::CancellationEffectiveness) {
                        if (const auto canceled =
                                    apply_cancellation_effective<Error>(*control, replay);
                            !canceled) {
                            return canceled;
                        }
                    }
                    if (const auto expired =
                                expire_orders_at<Error>(event.available_at(), true, replay);
                        !expired) {
                        return expired;
                    }
                    return std::invoke(before_strategy);
                }
                if (const auto matched = match_impl<Error>(
                            event, replay, policy, trigger_policy, apply_fill, quality);
                    !matched) {
                    return matched;
                }
                if (const auto expired =
                            expire_orders_at<Error>(event.available_at(), true, replay);
                    !expired) {
                    return expired;
                }
                return std::invoke(before_strategy);
            }

            template <typename Error, typename Policy, typename Handler, typename Apply>
            [[nodiscard]] Result<void, Error>
            notify_impl(const ReplayEvent &event, const ReplayContext &replay,
                        Policy &policy, Handler &strategy,
                        Apply &&apply_fill) { // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // fill callback is reused for each newly
                                              // accepted order.
                using Outcome = Result<void, Error>;
                if (std::holds_alternative<ReplayControlEvent>(event.payload())) {
                    return Outcome::success();
                }
                std::optional<ReportDeliveryTiming> report_timing;
                if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                    report_timing = publish_fill_report(*fill);
                } else if (const auto *update =
                                   std::get_if<OrderUpdate>(&event.payload())) {
                    report_timing = publish_order_update_report(*update,
                                                                event.available_at());
                } else if (const auto *cancel =
                                   std::get_if<OrderCancelReport>(&event.payload())) {
                    report_timing = publish_cancel_report(*cancel);
                }
                const auto call_strategy = [&] {
                    const auto view =
                            context(event.available_at(), replay.metadata(), replay,
                                    report_timing);
                    std::invoke(strategy, event, view);
                };
                if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                    const auto previous_order = orders_.last_accepted_id();
                    call_strategy();
                    return match_arrivals<Error>(
                            previous_order, OrderRangeEnd{orders_.last_accepted_id()},
                            event.available_at(), replay, policy, apply_fill);
                } else {
                    call_strategy();
                    return Outcome::success();
                }
            }

            template <typename Policy>
            static void notify_fill_applied(Policy &policy, const Fill &fill) {
                if constexpr (requires { policy.on_fill_applied(fill); }) {
                    policy.on_fill_applied(fill);
                }
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error> close_order(
                    const OrderId id, const bool expire, const OrderClosureReason reason,
                    const MarketTimestamp effective_at, // NOLINT(bugprone-easily-swappable-parameters):
                                                        // effective and delivery clocks differ.
                    const MarketTimestamp delivery_at,  // NOLINT(bugprone-easily-swappable-parameters):
                                                        // effective and delivery clocks are
                                                        // intentionally distinct.
                    const ReplayContext &replay) {
                using Outcome = Result<void, Error>;
                const auto before = orders_.find(id);
                if (!before) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }
                auto prepared =
                        orders_.prepare_close_order(id, expire, reason, effective_at);
                if (!prepared) {
                    return Outcome::failure(prepared.error());
                }
                auto &closure = prepared.value();
                std::optional<OrderUpdateVisibilityStage> order_visibility;
                std::optional<ReplayEvent> report;
                std::optional<ReportDeliveryTiming> report_timing;
                auto report_delivery = stage_report_delivery();
                if (closure.update()) {
                    const ReplayPayload payload{*closure.update()};
                    const auto planned = report_delivery.add(
                            payload, OrderReportKind::OrderState, delivery_at);
                    if (!planned) {
                        return Outcome::failure(planned.error());
                    }
                    report = report_delivery.at(planned.value()).event;
                    report_timing = report_delivery.at(planned.value()).timing;
                    const std::array timings{*report_timing};
                    order_visibility.emplace(stage_order_update_visibility(
                            std::span<const OrderUpdate>{&*closure.update(), 1},
                            timings,
                            [&closure](const OrderUpdate &) -> const WorkingOrder & {
                                return closure.after();
                            }));
                }
                const auto submission = orders_.submission_id(id);
                if (!submission) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }
                std::optional<CapitalReservationBook::PreparedChange> reservation_update;
                if (!reservations_.for_order(id).empty()) {
                    auto fee_estimate = estimate_fee_reserve(closure.after(), effective_at);
                    if (!fee_estimate) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    auto staged_update = reservations_.prepare_replace_components(
                            id, CapitalReservationBook::ReserveComponents{
                                        .capital = {}, .fees = fee_estimate.value()});
                    if (!staged_update) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    reservation_update.emplace(std::move(staged_update).value());
                }
                auto lifecycle_kind = OrderLifecycleFeeKind::CancellationEffective;
                if (reason == OrderClosureReason::RunEnded) {
                    lifecycle_kind = OrderLifecycleFeeKind::RunEnded;
                } else if (expire) {
                    lifecycle_kind = OrderLifecycleFeeKind::Expired;
                }
                const OrderLifecycleFeeEvent transition{
                        .id =
                                {
                                        .kind = lifecycle_kind,
                                        .source = *submission,
                                        .order_id = id,
                                },
                        .request = before->request(),
                        .before = std::addressof(*before),
                        .after = std::addressof(closure.after()),
                        .requested_at = effective_at,
                        .effective_at = effective_at,
                        .closure_reason = reason,
                };
                const auto finalize = [&]() noexcept {
                    if (report && !replay.schedule(*report)) {
                        std::terminate();
                    }
                    report_delivery.commit();
                    closure.commit();
                    if (reservation_update) {
                        reservation_update->commit();
                    }
                    if (closure.update()) {
                        retire_terminal_order(id);
                    }
                    if (order_visibility) {
                        order_visibility->commit();
                    }
                };
                const auto committed = commit_lifecycle_transition(
                        transition, replay, finalize, report ? 1 : 0);
                if (!committed) {
                    if constexpr (std::same_as<Error, AccountingReplayError>) {
                        return Outcome::failure(committed.error());
                    } else {
                        if (const auto *scheduling = std::get_if<ReplayScheduleError>(
                                    std::addressof(committed.error()))) {
                            return Outcome::failure(*scheduling);
                        }
                        return Outcome::failure(ApplyFillError::AdmissionInProgress);
                    }
                }
                return Outcome::success();
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error> apply_cancellation_effective(
                    const ReplayControlEvent &control, const ReplayContext &replay) {
                using Outcome = Result<void, Error>;
                const auto decision = cancel_requests_.find(control.cancel_request_id());
                if (decision == cancel_requests_.end() ||
                    decision->second.order_id != control.order_id() ||
                    decision->second.receipt.result != OrderCancelResult::Pending) {
                    return Outcome::success();
                }
                if (canceling_) {
                    return Outcome::failure(ApplyFillError::AdmissionInProgress);
                }
                const BooleanFlagReset guard{canceling_};
                const auto before = orders_.find(control.order_id());
                if (!before) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }

                const auto finish_too_late = [&]() -> Outcome {
                    const auto report = OrderCancelReport::from_order(
                            control.cancel_request_id(), OrderCancelResult::TooLateToCancel,
                            *before, decision->second.requested_at, control.effective_at());
                    auto report_delivery = stage_report_delivery();
                    const ReplayPayload payload{report};
                    const auto planned = report_delivery.add(
                            payload, OrderReportKind::Cancellation, control.effective_at());
                    if (!planned) {
                        return Outcome::failure(planned.error());
                    }
                    if (const auto reserved = replay.reserve_pending_additional(1); !reserved) {
                        return Outcome::failure(reserved.error());
                    }
                    const auto &scheduled = report_delivery.at(planned.value());
                    if (!replay.schedule(scheduled.event)) {
                        std::terminate();
                    }
                    report_delivery.commit();
                    decision->second.report_timing = scheduled.timing;
                    decision->second.reported_order_state = *before;
                    decision->second.report_pending_state = false;
                    decision->second.receipt.result = OrderCancelResult::TooLateToCancel;
                    return Outcome::success();
                };
                if (is_terminal(before->status())) {
                    return finish_too_late();
                }

                auto staged = orders_.prepare_close_order(
                        control.order_id(), false, decision->second.closure_reason,
                        control.effective_at());
                if (!staged) {
                    return Outcome::failure(staged.error());
                }
                auto closure = std::move(staged).value();
                if (!closure.update()) {
                    return finish_too_late();
                }
                const auto report = OrderCancelReport::from_order(
                        control.cancel_request_id(), OrderCancelResult::Canceled,
                        closure.after(), decision->second.requested_at,
                        control.effective_at());
                auto report_delivery = stage_report_delivery();
                const ReplayPayload report_payload{report};
                const auto planned_report = report_delivery.add(
                        report_payload, OrderReportKind::Cancellation,
                        control.effective_at());
                if (!planned_report) {
                    return Outcome::failure(planned_report.error());
                }
                const auto &scheduled_report = report_delivery.at(planned_report.value());
                auto cancellation_visibility = stage_cancel_visibility(*before);
                std::optional<CapitalReservationBook::PreparedReservationTransition>
                        reservation_release;
                if (!reservations_.for_order(control.order_id()).empty()) {
                    const std::array order_ids{control.order_id()};
                    auto release = reservations_.prepare_release_many(order_ids);
                    if (!release) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    reservation_release.emplace(std::move(release).value());
                }
                const auto submission = orders_.submission_id(control.order_id());
                if (!submission) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }
                const OrderLifecycleFeeEvent effective{
                        .id = {.kind = OrderLifecycleFeeKind::CancellationEffective,
                               .source = control.cancel_request_id(),
                               .order_id = control.order_id()},
                        .request = before->request(),
                        .before = std::addressof(*before),
                        .after = std::addressof(closure.after()),
                        .requested_at = decision->second.requested_at,
                        .effective_at = control.effective_at(),
                        .closure_reason = decision->second.closure_reason,
                };
                const auto finalize = [&]() noexcept {
                    if (!replay.schedule(scheduled_report.event)) {
                        std::terminate();
                    }
                    report_delivery.commit();
                    closure.commit();
                    if (reservation_release) {
                        reservation_release->commit();
                    }
                    retire_terminal_order(control.order_id());
                    decision->second.receipt.result = OrderCancelResult::Canceled;
                    decision->second.report_timing = scheduled_report.timing;
                    decision->second.reported_order_state = closure.after();
                    decision->second.report_pending_state = true;
                    cancellation_visibility.commit();
                };
                const auto committed = commit_lifecycle_transition(
                        effective, replay, finalize, 1);
                if (!committed) {
                    const auto converted = std::visit(
                            []<typename Issue>(const Issue &issue) -> Error {
                                if constexpr (std::constructible_from<Error, const Issue &>) {
                                    return Error{issue};
                                } else {
                                    return Error{ApplyFillError::AdmissionInProgress};
                                }
                            },
                            committed.error());
                    return Outcome::failure(converted);
                }
                return Outcome::success();
            }

            void retire_terminal_order(const OrderId id) noexcept {
                const auto order = orders_.find(id);
                if (!order || !is_terminal(order->status())) {
                    return;
                }
                retire_pending_arrival(id);
                if (!order->request().expires_at()) {
                    return;
                }
                if (active_expiring_orders_ == 0) {
                    std::terminate();
                }
                --active_expiring_orders_;
                compact_expiry_heap_if_needed();
            }

            void retire_pending_arrival(const OrderId id) noexcept {
                const auto ordinal = static_cast<std::uint64_t>(id);
                if (ordinal == 0 || ordinal > pending_arrival_active_.size()) {
                    return;
                }
                auto &active = pending_arrival_active_.at(
                        static_cast<std::size_t>(ordinal - 1U));
                if (active == 0U) {
                    return;
                }
                active = 0U;
                if (active_pending_arrivals_ == 0) {
                    std::terminate();
                }
                --active_pending_arrivals_;
                compact_pending_arrivals_if_needed();
            }

            void compact_pending_arrivals_if_needed() noexcept {
                constexpr std::size_t stale_entry_floor = 64;
                const auto heap_size = pending_arrivals_.size();
                if (heap_size <= active_pending_arrivals_) {
                    return;
                }
                const auto stale_entries = heap_size - active_pending_arrivals_;
                if (stale_entries <= stale_entry_floor ||
                    stale_entries <= active_pending_arrivals_) {
                    return;
                }
                // Batch stale timer removal so terminal transitions stay O(1) amortized.
                std::erase_if(pending_arrivals_, [this](const PendingArrival &arrival) {
                    const auto ordinal = static_cast<std::uint64_t>(arrival.id);
                    return ordinal == 0 || ordinal > pending_arrival_active_.size() ||
                           pending_arrival_active_.at(
                                   static_cast<std::size_t>(ordinal - 1U)) == 0U;
                });
                std::ranges::make_heap(pending_arrivals_, LaterArrival{});
            }

            void compact_expiry_heap_if_needed() noexcept {
                constexpr std::size_t stale_entry_floor = 64;
                const auto heap_size = expiry_heap_.size();
                if (heap_size <= active_expiring_orders_) {
                    return;
                }
                const auto stale_lower_bound = heap_size - active_expiring_orders_;
                if (stale_lower_bound <= stale_entry_floor ||
                    stale_lower_bound - stale_entry_floor <= active_expiring_orders_) {
                    return;
                }
                std::erase_if(expiry_heap_, [this](const ExpiringOrder &entry) {
                    const auto order = orders_.find(entry.id);
                    return !order || is_terminal(order->status());
                });
                std::ranges::make_heap(expiry_heap_, EarlierExpiry{});
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error>
            expire_orders_at(const MarketTimestamp now, const bool include_equal,
                             const ReplayContext &replay) {
                using Outcome = Result<void, Error>;
                while (!expiry_heap_.empty()) {
                    const auto next = expiry_heap_.at(0);
                    if (next.expires_at > now || (!include_equal && next.expires_at == now)) {
                        break;
                    }
                    std::ranges::pop_heap(expiry_heap_, EarlierExpiry{});
                    const auto due = expiry_heap_.at(expiry_heap_.size() - 1U);
                    expiry_heap_.pop_back();
                    const auto order = orders_.find(due.id);
                    if (!order || is_terminal(order->status())) {
                        continue;
                    }
                    if (const auto closed =
                                close_order<Error>(due.id, true, OrderClosureReason::TimeInForce,
                                                   due.expires_at, now, replay);
                        !closed) {
                        expiry_heap_.push_back(due);
                        std::ranges::push_heap(expiry_heap_, EarlierExpiry{});
                        return closed;
                    }
                }
                return Outcome::success();
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error>
            finish_run(const std::optional<MarketTimestamp> run_ended_at,
                       const ReplayContext &replay) {
                using Outcome = Result<void, Error>;
                if (!run_ended_at) {
                    return Outcome::success();
                }
                if (const auto due = expire_orders_at<Error>(*run_ended_at, true, replay);
                    !due) {
                    return due;
                }
                const auto last = static_cast<std::uint64_t>(orders_.last_accepted_id());
                if (last != 0) {
                    for (std::uint64_t ordinal = 1;; ++ordinal) {
                        const auto order = orders_.find(OrderId{ordinal});
                        if (order && !is_terminal(order->status())) {
                            if (const auto closed = close_order<Error>(
                                        order->id(), true, OrderClosureReason::RunEnded,
                                        *run_ended_at, *run_ended_at, replay);
                                !closed) {
                                return closed;
                            }
                        }
                        if (ordinal == last) {
                            break;
                        }
                    }
                }
                return Outcome::success();
            }

            template <typename Error, typename Policy, typename Apply>
            [[nodiscard]] Result<void, Error>
            match_arrivals(const OrderId previous_order, const OrderRangeEnd through_order,
                           const MarketTimestamp now,
                           const ReplayContext &replay, Policy &policy,
                           Apply &apply_fill) {
                using Outcome = Result<void, Error>;
                const auto last_order = static_cast<std::uint64_t>(through_order.id);
                for (auto id = static_cast<std::uint64_t>(previous_order); id < last_order;) {
                    const auto order = orders_.find(OrderId{++id});
                    if (!order || is_terminal(order->status()) ||
                        order->status() == OrderStatus::Contingent ||
                        !execution_eligible_at(order->id(),
                                               replay.metadata().processing_sequence)) {
                        continue;
                    }
                    const auto effective_at = order_effective_at(order->id(), now);
                    if (effective_at > now) {
                        continue;
                    }
                    const auto request = order->request();
                    if (request.is_stop() && !order->is_triggered()) {
                        continue;
                    }
                    if (!standing_quotes_) {
                        if (is_one_shot(request.time_in_force())) {
                            if (const auto closed = close_order<Error>(
                                        order->id(), false, OrderClosureReason::TimeInForce,
                                        now, now, replay);
                                !closed) {
                                return closed;
                            }
                        }
                        continue;
                    }
                    const auto quote = standing_quotes_->find(request.instrument_id());
                    if (quote == standing_quotes_->end()) {
                        if (is_one_shot(request.time_in_force())) {
                            if (const auto closed = close_order<Error>(
                                        order->id(), false, OrderClosureReason::TimeInForce,
                                        now, now, replay);
                                !closed) {
                                return closed;
                            }
                        }
                        continue;
                    }
                    std::optional<WorkingOrder> reduced_order;
                    const WorkingOrder *execution_order = &*order;
                    bool reduce_only_capped = false;
                    if (request.reduce_only() || order_groups_.contains(order->id())) {
                        const auto capacity = reduce_only_capacity(*order);
                        if (!capacity.valid) {
                            return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                        }
                        if (!capacity.position_can_be_reduced) {
                            if (const auto closed = close_order<Error>(
                                        order->id(), false, OrderClosureReason::RiskPolicy, now, now,
                                        replay);
                                !closed) {
                                return closed;
                            }
                            continue;
                        }
                        if (capacity.quantity.scaled_units() == 0) {
                            if (is_one_shot(request.time_in_force())) {
                                if (const auto closed = close_order<Error>(
                                            order->id(), false, OrderClosureReason::TimeInForce, now,
                                            now, replay);
                                    !closed) {
                                    return closed;
                                }
                            }
                            continue;
                        }
                        if (capacity.quantity.scaled_units() <
                            order->open_quantity().scaled_units()) {
                            const auto view = order->execution_view(capacity.quantity);
                            if (!view) {
                                return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                            }
                            reduced_order = *view;
                            execution_order = &*reduced_order;
                            reduce_only_capped = true;
                        }
                    }
                    if (last_execution_ == std::numeric_limits<std::uint64_t>::max()) {
                        return Outcome::failure(ExecutionReplayFailure::ExecutionIdsExhausted);
                    }
                    const ExecutionId execution{last_execution_ + 1};
                    auto &standing = quote->second;
                    const auto fill =
                            policy.on_order_arrival(std::as_const(standing), *execution_order,
                                                    MarketTimestamp{now}, ExecutionId{execution});
                    if (!fill) {
                        if (is_one_shot(request.time_in_force())) {
                            if (const auto closed = close_order<Error>(
                                        order->id(), false, OrderClosureReason::TimeInForce, now, now,
                                        replay);
                                !closed) {
                                return closed;
                            }
                        }
                        continue;
                    }
                    if (fill->quantity().scaled_units() >
                        execution_order->open_quantity().scaled_units()) {
                        return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                    }
                    if (request.time_in_force() == TimeInForce::FillOrKill &&
                        fill->quantity() != order->open_quantity()) {
                        if (fill->quantity().scaled_units() >
                            order->open_quantity().scaled_units()) {
                            return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                        }
                        if (const auto closed = close_order<Error>(
                                    order->id(), false, OrderClosureReason::TimeInForce, now, now,
                                    replay);
                            !closed) {
                            return closed;
                        }
                        continue;
                    }
                    auto &side = request.side() == OrderSide::Buy ? standing.top_of_book.ask
                                                                  : standing.top_of_book.bid;
                    if (!side) {
                        return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                    }
                    auto cancel_reason =
                            request.time_in_force() == TimeInForce::ImmediateOrCancel
                                    ? OrderClosureReason::TimeInForce
                                    : OrderClosureReason::None;
                    if (reduce_only_capped && cancel_reason == OrderClosureReason::None &&
                        fill->quantity().scaled_units() ==
                                execution_order->open_quantity().scaled_units()) {
                        cancel_reason = OrderClosureReason::RiskPolicy;
                    }
                    if (const auto applied =
                                apply_fill(*fill, *order, execution, cancel_reason);
                        !applied) {
                        return applied;
                    }
                    if (!last_fill_applied_) {
                        continue;
                    }
                    const auto &committed_fill = last_applied_fill_ ? *last_applied_fill_ : *fill;
                    std::optional<Quantity> remainder;
                    if (side->displayed_size) {
                        remainder = side->displayed_size->checked_subtract(
                                committed_fill.quantity());
                        if (!remainder) {
                            return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                        }
                    }
                    side->displayed_size = remainder;
                    notify_fill_applied(policy, committed_fill);
                    ++last_execution_;
                }
                return Outcome::success();
            }

            template <typename Error, typename Policy, typename Apply>
            [[nodiscard]] Result<void, Error> match_due_arrivals(
                    const MarketTimestamp now, const ReplayContext &replay,
                    Policy &policy, Apply &apply_fill) {
                using Outcome = Result<void, Error>;
                while (!pending_arrivals_.empty() &&
                       pending_arrivals_.at(0).effective_at <= now) {
                    std::ranges::pop_heap(pending_arrivals_, LaterArrival{});
                    const auto due = pending_arrivals_.at(pending_arrivals_.size() - 1U);
                    pending_arrivals_.pop_back();
                    retire_pending_arrival(due.id);
                    const auto ordinal = static_cast<std::uint64_t>(due.id);
                    if (ordinal == 0) {
                        continue;
                    }
                    if (const auto matched = match_arrivals<Error>(
                                OrderId{ordinal - 1U}, OrderRangeEnd{due.id},
                                now,
                                replay, policy,
                                apply_fill);
                        !matched) {
                        return matched;
                    }
                }
                return Outcome::success();
            }

            template <typename Error, typename Policy, typename TriggerPolicy,
                      typename Apply>
            [[nodiscard]] Result<void, Error>
            match_impl(const ReplayEvent &event, const ReplayContext &replay,
                       Policy &policy, TriggerPolicy &trigger_policy,
                       Apply &&apply_fill, // NOLINT(cppcoreguidelines-missing-std-forward):
                                           // callback is reused in acceptance order.
                       const QuoteQualityPolicy
                               &quality) {
                using Outcome = Result<void, Error>;
                const ObservationPolicyGuard<Policy> policy_event_guard{policy, event};
                if (const auto *quote = std::get_if<QuoteEvent>(&event.payload())) {
                    const auto spread = quote->top_of_book.spread_state();
                    const auto quote_issue = [spread]() -> std::optional<QuoteQualityIssue> {
                        switch (spread) {
                        case SpreadState::Incomplete:
                            return QuoteQualityIssue::Incomplete;
                        case SpreadState::Locked:
                            return QuoteQualityIssue::Locked;
                        case SpreadState::Crossed:
                            return QuoteQualityIssue::Crossed;
                        case SpreadState::Positive:
                            return std::nullopt;
                        }
                        return QuoteQualityIssue::Incomplete;
                    }();
                    const auto stale =
                            quality.maximum_quote_age &&
                            !quote_age_within(quote->timestamp, event.available_at(),
                                              *quality.maximum_quote_age);
                    auto issue = quote_issue;
                    if (!issue && stale) {
                        issue = QuoteQualityIssue::Stale;
                    }
                    if (issue) {
                        switch (quality.invalid_quote_action) {
                        case QuoteQualityAction::SkipForExecution:
                            if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                                update_standing_quote(*quote, event.available_at(), false);
                            }
                            return Outcome::success();
                        case QuoteQualityAction::StopReplay:
                            return Outcome::failure(
                                    quote_quality_diagnostic(*quote, event.available_at(), *issue,
                                                             QuoteQualityAction::StopReplay));
                        case QuoteQualityAction::AllowForExecution:
                            break;
                        default:
                            return Outcome::failure(
                                    quote_quality_diagnostic(*quote, event.available_at(), *issue,
                                                             QuoteQualityAction::StopReplay));
                        }
                    }
                    if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                        update_standing_quote(*quote, event.available_at(), true);
                    }
                }
                if constexpr (OrderArrivalExecutionPolicy<Policy>) {
                    return Outcome::success();
                } else {
                    return match_observation<Error>(event, replay, policy, trigger_policy,
                                                    apply_fill);
                }
            }

            template <typename Error>
            [[nodiscard]] Result<void, Error>
            apply_stop_trigger(const OrderId id, const WorkingOrder &order,
                               const StopTriggerEvidence evidence,
                               const ReplayContext &replay) {
                using Outcome = Result<void, Error>;
                const auto key = orders_.submission_id(id);
                if (!key) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }
                auto staged = orders_.prepare_stop_activation(id, evidence);
                if (!staged) {
                    return Outcome::failure(staged.error());
                }
                auto &transition_order = staged.value();
                if (!transition_order.update()) {
                    return Outcome::failure(ApplyFillError::OrderNotActive);
                }
                auto report_delivery = stage_report_delivery();
                const ReplayPayload payload{*transition_order.update()};
                const auto planned = report_delivery.add(
                        payload, OrderReportKind::OrderState, evidence.triggered_at);
                if (!planned) {
                    return Outcome::failure(planned.error());
                }
                const auto &report = report_delivery.at(planned.value());
                const std::array timings{report.timing};
                auto visibility = stage_order_update_visibility(
                        std::span<const OrderUpdate>{&*transition_order.update(), 1},
                        timings,
                        [&transition_order](const OrderUpdate &) -> const WorkingOrder & {
                            return transition_order.after();
                        });
                const OrderLifecycleFeeEvent lifecycle{
                        .id = {.kind = OrderLifecycleFeeKind::Triggered,
                               .source = *key,
                               .order_id = id},
                        .request = order.request(),
                        .before = std::addressof(order),
                        .after = std::addressof(transition_order.after()),
                        .requested_at = evidence.triggered_at,
                        .effective_at = evidence.triggered_at,
                        .closure_reason = OrderClosureReason::None,
                };
                const auto finalize = [&]() noexcept {
                    if (!replay.schedule(report.event)) {
                        std::terminate();
                    }
                    report_delivery.commit();
                    transition_order.commit();
                    visibility.commit();
                };
                const auto committed =
                        commit_lifecycle_transition(lifecycle, replay, finalize, 1);
                if (!committed) {
                    if constexpr (std::same_as<Error, AccountingReplayError>) {
                        return Outcome::failure(committed.error());
                    } else {
                        if (const auto *scheduling = std::get_if<ReplayScheduleError>(
                                    std::addressof(committed.error()))) {
                            return Outcome::failure(*scheduling);
                        }
                        return Outcome::failure(ApplyFillError::AdmissionInProgress);
                    }
                }
                return Outcome::success();
            }

            template <typename Error, typename Policy, typename TriggerPolicy,
                      typename Apply>
            [[nodiscard]] Result<void, Error>
            match_observation(const ReplayEvent &event, const ReplayContext &replay,
                              Policy &policy, TriggerPolicy &trigger_policy,
                              Apply &apply_fill) {
                using Outcome = Result<void, Error>;
                const auto instrument = observed_instrument(event);
                if (!instrument) {
                    return Outcome::success();
                }
                const auto source_at = observation_source_at(event);
                const auto pending = pending_.find(*instrument);
                if (pending == pending_.end()) {
                    return Outcome::success();
                }
                const auto cutoff = orders_.acceptance_cutoff();
                auto &queue = pending->second;
                auto next = queue.begin();
                bool retire_filled = false;
                for (; next != queue.end(); ++next) {
                    auto &[accepted_at, id] = *next;
                    const auto order = orders_.find(id);
                    if (!order || is_terminal(order->status())) {
                        id = OrderId{};
                        retire_filled = true;
                        continue;
                    }
                    if (order->status() == OrderStatus::Contingent ||
                        !execution_eligible_at(order->id(),
                                               replay.metadata().processing_sequence)) {
                        continue;
                    }
                    const auto effective_at = order_effective_at(order->id(), accepted_at);
                    if (missed_execution_opportunity(order->id())) {
                        continue;
                    }
                    if constexpr (requires(const Policy &selected, const ReplayEvent &candidate,
                                           const WorkingOrder &working,
                                           const MarketTimestamp submitted,
                                           const OrderAcceptanceCutoff accepted) {
                                      { selected.designated_opportunity(candidate, working,
                                                                        submitted, accepted) }
                                              noexcept -> std::same_as<bool>;
                                  }) {
                        const auto designated = policy.designated_opportunity(
                                event, *order, accepted_at, OrderAcceptanceCutoff{cutoff});
                        if (designated) {
                            mark_execution_opportunity_missed(order->id());
                        }
                        if (designated && source_at && *source_at < effective_at) {
                            continue;
                        }
                    }
                    if (event.available_at() < effective_at ||
                        (source_at && *source_at < effective_at)) {
                        continue;
                    }
                    std::optional<WorkingOrder> reduced_order;
                    const WorkingOrder *execution_order = &*order;
                    bool reduce_only_capped = false;
                    if (order->request().reduce_only() ||
                        order_groups_.contains(order->id())) {
                        const auto capacity = reduce_only_capacity(*order);
                        if (!capacity.valid) {
                            return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                        }
                        if (!capacity.position_can_be_reduced) {
                            if (const auto closed = close_order<Error>(
                                        id, false, OrderClosureReason::RiskPolicy,
                                        event.available_at(), event.available_at(), replay);
                                !closed) {
                                return closed;
                            }
                            id = OrderId{};
                            retire_filled = true;
                            continue;
                        }
                        if (capacity.quantity.scaled_units() == 0) {
                            if (is_one_shot(order->request().time_in_force())) {
                                if (const auto closed = close_order<Error>(
                                            id, false, OrderClosureReason::TimeInForce,
                                            event.available_at(), event.available_at(), replay);
                                    !closed) {
                                    return closed;
                                }
                                id = OrderId{};
                                retire_filled = true;
                            }
                            continue;
                        }
                        if (capacity.quantity.scaled_units() <
                            order->open_quantity().scaled_units()) {
                            const auto view = order->execution_view(capacity.quantity);
                            if (!view) {
                                return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                            }
                            reduced_order = *view;
                            execution_order = &*reduced_order;
                            reduce_only_capped = true;
                        }
                    }
                    const auto time_in_force = order->request().time_in_force();
                    const bool one_shot = is_one_shot(time_in_force);
                    const bool awaits_stop_trigger =
                            order->request().is_stop() && !order->is_triggered();
                    if (one_shot && !awaits_stop_trigger &&
                        (!execution_attempt_ ||
                         !execution_attempt_(execution_policy_, event, *execution_order,
                                             effective_at, OrderAcceptanceCutoff{cutoff}))) {
                        continue;
                    }
                    if (order->request().is_stop() && !order->is_triggered()) {
                        const auto source = order->request().stop_trigger_source();
                        if (!source) {
                            return Outcome::failure(
                                    ExecutionReplayFailure::InvalidStopTriggerDecision);
                        }
                        if (source == StopTriggerSource::Custom) {
                            if constexpr (StopTriggerPolicy<TriggerPolicy>) {
                                auto prepared =
                                        trigger_policy.prepare(*order, event, replay.metadata());
                                if (!prepared) {
                                    return Outcome::failure(Error{StopTriggerPolicyDiagnostic{
                                            .available_at = event.available_at(),
                                            .order_id = id,
                                            .instrument_id = order->request().instrument_id(),
                                            .issue = StopTriggerPolicyIssue::ModelFailure}});
                                }
                                auto proposal = std::move(prepared).value();
                                const auto decision = proposal.decision();
                                if (decision.should_trigger != decision.has_trigger_level ||
                                    (!decision.should_trigger &&
                                     (decision.observed_price != Price{} ||
                                      decision.trigger_level != Price{}))) {
                                    return Outcome::failure(Error{StopTriggerPolicyDiagnostic{
                                            .available_at = event.available_at(),
                                            .order_id = id,
                                            .instrument_id = order->request().instrument_id(),
                                            .issue = StopTriggerPolicyIssue::InvalidDecision,
                                    }});
                                }
                                if (decision.should_trigger) {
                                    const auto evidence = StopTriggerEvidence{
                                            .triggered_at = event.available_at(),
                                            .observed_price = decision.observed_price,
                                            .trigger_level = decision.trigger_level,
                                            .source = StopTriggerSource::Custom,
                                    };
                                    if (const auto activated =
                                                apply_stop_trigger<Error>(id, *order, evidence, replay);
                                        !activated) {
                                        return activated;
                                    }
                                }
                                trigger_policy.commit(std::move(proposal));
                                if (decision.should_trigger) {
                                    if constexpr (requires {
                                                      { trigger_policy.forget_order(id) } noexcept;
                                                  }) {
                                        trigger_policy.forget_order(id);
                                    }
                                }
                            } else {
                                return Outcome::failure(Error{StopTriggerPolicyDiagnostic{
                                        .available_at = event.available_at(),
                                        .order_id = id,
                                        .instrument_id = order->request().instrument_id(),
                                        .issue = StopTriggerPolicyIssue::ModelFailure,
                                }});
                            }
                            // Conditional orders cannot consume the observation that triggers
                            // them.
                            continue;
                        }
                        if (order->request().is_trailing()) {
                            if (const auto value = stop_trigger_price(event, order->request())) {
                                const auto reference = order->trailing_reference_price();
                                if (!reference) {
                                    if (const auto seeded =
                                                orders_.observe_trailing_price(id, *value);
                                        !seeded) {
                                        return Outcome::failure(seeded.error());
                                    }
                                    continue;
                                }
                                const auto level = order->request().trailing_offset().trigger_level(
                                        *reference, order->request().side());
                                if (!level) {
                                    return Outcome::failure(
                                            ExecutionReplayFailure::InvalidTrailingCalculation);
                                }
                                const auto observed_units = value->scaled_units();
                                const auto level_units = level->scaled_units();
                                const bool crossed = order->request().side() == OrderSide::Buy
                                                             ? observed_units >= level_units
                                                             : observed_units <= level_units;
                                if (crossed) {
                                    const auto evidence =
                                            StopTriggerEvidence{.triggered_at = event.available_at(),
                                                                .observed_price = *value,
                                                                .trigger_level = *level,
                                                                .source = *source};
                                    if (const auto activated =
                                                apply_stop_trigger<Error>(id, *order, evidence, replay);
                                        !activated) {
                                        return activated;
                                    }
                                    continue;
                                }
                                const auto reference_units = reference->scaled_units();
                                const bool favorable = order->request().side() == OrderSide::Sell
                                                               ? observed_units > reference_units
                                                               : observed_units < reference_units;
                                if (favorable) {
                                    if (const auto advanced =
                                                orders_.observe_trailing_price(id, *value);
                                        !advanced) {
                                        return Outcome::failure(advanced.error());
                                    }
                                }
                            }
                            // Seeded and advanced thresholds become active after this
                            // observation.
                            continue;
                        }
                        if (const auto value = stop_trigger_price(event, order->request())) {
                            const auto stop_price = order->request().stop_price();
                            if (!stop_price) {
                                return Outcome::failure(
                                        ExecutionReplayFailure::InvalidStopTriggerDecision);
                            }
                            const auto threshold = stop_price->scaled_units();
                            const auto observed = value->scaled_units();
                            const bool crossed = order->request().side() == OrderSide::Buy
                                                         ? observed >= threshold
                                                         : observed <= threshold;
                            if (crossed) {
                                const auto evidence = StopTriggerEvidence{
                                        .triggered_at = event.available_at(),
                                        .observed_price = *value,
                                        .trigger_level = *stop_price,
                                        .source = *source,
                                };
                                if (const auto activated =
                                            apply_stop_trigger<Error>(id, *order, evidence, replay);
                                    !activated) {
                                    return activated;
                                }
                            }
                        }
                        // The triggering observation cannot also supply execution liquidity.
                        continue;
                    }
                    if constexpr (requires {
                                      {
                                          policy.can_match_more_orders()
                                      } noexcept -> std::same_as<bool>;
                                  }) {
                        if (!policy.can_match_more_orders()) {
                            if (one_shot) {
                                if (const auto closed = close_order<Error>(
                                            id, false, OrderClosureReason::TimeInForce,
                                            event.available_at(), event.available_at(), replay);
                                    !closed) {
                                    return closed;
                                }
                                id = OrderId{};
                                retire_filled = true;
                            }
                            continue;
                        }
                    }
                    if (last_execution_ == std::numeric_limits<std::uint64_t>::max()) {
                        return Outcome::failure(ExecutionReplayFailure::ExecutionIdsExhausted);
                    }
                    const auto proposed_execution = last_execution_ + 1;
                    const auto fill = std::invoke(
                            policy, event, *execution_order, effective_at,
                            OrderAcceptanceCutoff{cutoff}, ExecutionId{proposed_execution});
                    if (!fill) {
                        if (one_shot) {
                            if (const auto closed = close_order<Error>(
                                        id, false, OrderClosureReason::TimeInForce,
                                        event.available_at(), event.available_at(), replay);
                                !closed) {
                                return closed;
                            }
                            id = OrderId{};
                            retire_filled = true;
                        }
                        continue;
                    }
                    if (fill->quantity().scaled_units() >
                        execution_order->open_quantity().scaled_units()) {
                        return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                    }
                    if (time_in_force == TimeInForce::FillOrKill &&
                        fill->quantity() != order->open_quantity()) {
                        if (fill->quantity().scaled_units() >
                            order->open_quantity().scaled_units()) {
                            return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                        }
                        if (const auto closed = close_order<Error>(
                                    id, false, OrderClosureReason::TimeInForce,
                                    event.available_at(), event.available_at(), replay);
                            !closed) {
                            return closed;
                        }
                        id = OrderId{};
                        retire_filled = true;
                        continue;
                    }
                    auto cancel_reason = time_in_force == TimeInForce::ImmediateOrCancel
                                                 ? OrderClosureReason::TimeInForce
                                                 : OrderClosureReason::None;
                    if (reduce_only_capped && cancel_reason == OrderClosureReason::None &&
                        fill->quantity().scaled_units() ==
                                execution_order->open_quantity().scaled_units()) {
                        cancel_reason = OrderClosureReason::RiskPolicy;
                    }
                    if (const auto applied =
                                std::invoke(apply_fill, *fill, *order,
                                            ExecutionId{proposed_execution}, cancel_reason);
                        !applied) {
                        return applied;
                    }
                    if (!last_fill_applied_) {
                        continue;
                    }
                    const auto &committed_fill = last_applied_fill_ ? *last_applied_fill_ : *fill;
                    notify_fill_applied(policy, committed_fill);
                    ++last_execution_;
                    const auto after = orders_.find(order->id());
                    if (!after || is_terminal(after->status())) {
                        id = OrderId{};
                        retire_filled = true;
                    }
                }
                if (retire_filled) {
                    // Pack visited survivors against the untouched tail, then drop the dead
                    // prefix.
                    auto keep = next;
                    while (next != queue.begin()) {
                        --next;
                        if (next->id != OrderId{}) {
                            --keep;
                            if (keep != next) {
                                *keep = *next;
                            }
                        }
                    }
                    queue.erase(queue.begin(), keep);
                }
                return Outcome::success();
            }

            [[nodiscard]] Result<void, ExecutionReplayError>
            apply(const Fill &fill, const WorkingOrder &order, ExecutionId execution,
                  MarketTimestamp now, const ReplayContext &replay,
                  OrderClosureReason cancel_reason = OrderClosureReason::None);
            template <CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] Result<void, AccountingReplayError>
            apply_accounted(const Fill &fill, const WorkingOrder &order,
                            const ExecutionId execution, const MarketTimestamp now,
                            const ReplayContext &replay, CashModel &cash_model,
                            Model &fee_model,
                            OrderClosureReason cancel_reason = OrderClosureReason::None) {
                using Outcome = Result<void, AccountingReplayError>;
                last_fill_applied_ = true;
                last_applied_fill_.reset();
                capital_reduced_quantity_.reset();
                const auto request = order.request();
                const auto limit = request.limit_price();
                const auto price = fill.price().scaled_units();
                if (fill.execution_id() != execution || fill.executed_at() != now ||
                    fill.order_id() != order.id() ||
                    fill.instrument_id() != request.instrument_id() ||
                    fill.side() != request.side() ||
                    (request.is_stop() && !order.is_triggered()) ||
                    fill.quantity().scaled_units() > order.open_quantity().scaled_units() ||
                    (limit &&
                     (request.side() == OrderSide::Buy ? price > limit->scaled_units()
                                                       : price < limit->scaled_units()))) {
                    return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                }

                const bool reduce_only = request.reduce_only();
                const auto reduce_capacity =
                        reduce_only ? reduce_only_capacity(order)
                                    : ReduceOnlyCapacity{.position_can_be_reduced = true,
                                                         .valid = true,
                                                         .quantity = order.open_quantity()};
                if (reduce_only &&
                    (!reduce_capacity.position_can_be_reduced || !reduce_capacity.valid ||
                     fill.quantity().scaled_units() >
                             reduce_capacity.quantity.scaled_units())) {
                    return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                }
                auto projected_position = position_after_execution(fill);
                if (reduce_only && !projected_position) {
                    return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                }
                auto *group_state = static_cast<OcoGroupState *>(nullptr);
                auto group_filled_after = Quantity{};
                std::span<const OrderId> group_members;
                std::optional<OrderId> bracket_parent_to_cancel;
                auto *bracket_activation_group = static_cast<OcoGroupState *>(nullptr);
                auto bracket_capacity_after = Quantity{};
                std::span<const OrderId> activate_bracket_members;
                std::span<const OrderId> resize_bracket_members;
                std::span<const OrderId> bracket_members_eligibility_barrier;
                if (const auto bracket = bracket_groups_by_parent_.find(order.id());
                    bracket != bracket_groups_by_parent_.end()) {
                    const auto group = oco_groups_.find(bracket->second);
                    if (group == oco_groups_.end()) {
                        return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                    }
                    bracket_activation_group = &group->second;
                    const auto capacity =
                            bracket_activation_group->active_capacity.checked_add(
                                    fill.quantity());
                    if (!capacity ||
                        capacity->scaled_units() > bracket_activation_group->definition
                                                           .maximum_fill.scaled_units()) {
                        return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                    }
                    bracket_capacity_after = *capacity;
                    bracket_members_eligibility_barrier = bracket_activation_group->members;
                    if (bracket_activation_group->active_capacity.scaled_units() == 0) {
                        activate_bracket_members = bracket_activation_group->members;
                    } else {
                        resize_bracket_members = bracket_activation_group->members;
                    }
                }
                if (const auto membership = order_groups_.find(order.id());
                    membership != order_groups_.end()) {
                    const auto group = oco_groups_.find(membership->second);
                    if (group == oco_groups_.end()) {
                        return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                    }
                    group_state = &group->second;
                    const auto total = group_state->filled.checked_add(fill.quantity());
                    if (!total ||
                        total->scaled_units() > group_state->active_capacity.scaled_units()) {
                        return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                    }
                    group_filled_after = *total;
                    auto group_exhausted = false;
                    const auto bracket_parent =
                            bracket_parents_by_group_.find(membership->second);
                    if (bracket_parent != bracket_parents_by_group_.end()) {
                        const auto parent = orders_.find(bracket_parent->second);
                        if (!parent) {
                            return Outcome::failure(ApplyFillError::UnknownOrder);
                        }
                        const bool parent_live = !is_terminal(parent->status());
                        if (parent_live) {
                            bracket_parent_to_cancel = bracket_parent->second;
                        }
                        group_exhausted =
                                (!parent_live || bracket_parent_to_cancel.has_value()) &&
                                total->scaled_units() ==
                                        group_state->active_capacity.scaled_units();
                    } else {
                        group_exhausted = total->scaled_units() ==
                                          group_state->definition.maximum_fill.scaled_units();
                    }
                    if (group_exhausted) {
                        group_members = group_state->members;
                        if (order.open_quantity().scaled_units() >
                            fill.quantity().scaled_units()) {
                            cancel_reason = OrderClosureReason::OcoGroup;
                        }
                    }
                }
                if (reduce_only && cancel_reason == OrderClosureReason::None &&
                    reduce_capacity.quantity.scaled_units() <
                            order.open_quantity().scaled_units() &&
                    fill.quantity().scaled_units() ==
                            reduce_capacity.quantity.scaled_units()) {
                    cancel_reason = OrderClosureReason::RiskPolicy;
                }
                auto prepared = orders_.prepare_fill(
                        fill, cancel_reason != OrderClosureReason::None, cancel_reason,
                        group_members, OrderClosureReason::OcoGroup, activate_bracket_members,
                        bracket_parent_to_cancel, resize_bracket_members,
                        bracket_activation_group ? std::optional{bracket_capacity_after}
                                                 : std::nullopt);
                if (!prepared) {
                    return Outcome::failure(prepared.error());
                }
                auto &staged = prepared.value();
                if (staged.application() == FillApplication::AlreadyApplied) {
                    return Outcome::success();
                }
                auto report_delivery = stage_report_delivery();
                std::vector<ReplayEvent> events_after_commit;
                std::vector<ReportDeliveryTiming> closure_report_timings;
                if (staged.closure_reports().size() < events_after_commit.max_size()) {
                    events_after_commit.reserve(staged.closure_reports().size() + 1);
                    closure_report_timings.reserve(staged.closure_reports().size());
                }
                const ReplayPayload fill_payload{fill};
                const auto planned_fill = report_delivery.add(
                        fill_payload, OrderReportKind::Execution, now);
                if (!planned_fill) {
                    return Outcome::failure(planned_fill.error());
                }
                const auto fill_report = report_delivery.at(planned_fill.value());
                events_after_commit.push_back(fill_report.event);
                for (const auto &update : staged.closure_reports()) {
                    const ReplayPayload update_payload{update};
                    const auto planned_update = report_delivery.add(
                            update_payload, OrderReportKind::OrderState, now);
                    if (!planned_update) {
                        return Outcome::failure(planned_update.error());
                    }
                    const auto &report = report_delivery.at(planned_update.value());
                    events_after_commit.push_back(report.event);
                    closure_report_timings.push_back(report.timing);
                }
                auto order_visibility =
                        stage_order_update_visibility(
                                staged.closure_reports(),
                                closure_report_timings,
                                [&staged](const OrderUpdate &update) -> const WorkingOrder & {
                                    const auto id = update.order_id();
                                    const auto *after = id ? staged.after_order(*id) : nullptr;
                                    if (after == nullptr) {
                                        throw std::logic_error(
                                                "Staged order report has no post-transition state");
                                    }
                                    return *after;
                                });

                const auto cash_posting =
                        std::invoke(cash_model, fill, staged.before(), staged.after());
                auto proposal = fee_model.prepare(FeeModelEvent{
                        .fill = fill,
                        .order_before = staged.before(),
                        .order_after = staged.after(),
                });
                const auto fee_postings = proposal.postings();
                std::vector<FeePosting> execution_fees;
                std::vector<FeePosting> lifecycle_due_fees;
                std::vector<OrderLifecycleFeePostingBatch> lifecycle_batches;
                std::vector<typename Model::Proposal> lifecycle_proposals;
                for (const auto &fee : fee_postings) {
                    if (fee.order_id() != fill.order_id() || fee.submission_id()) {
                        return Outcome::failure(LedgerError::FeeOrderMismatch);
                    }
                    if (fee.posting_time < now) {
                        return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                    }
                    if (fee.posting_time == now) {
                        // Deferred-only proposals need no execution-fee buffer.
                        if (execution_fees.empty()) {
                            if constexpr (std::ranges::sized_range<decltype(fee_postings)>) {
                                execution_fees.reserve(std::ranges::size(fee_postings));
                            }
                        }
                        execution_fees.push_back(fee);
                        continue;
                    }
                    const auto deferred = ReplayEvent::from_payload(fee, fee.posting_time);
                    if (!deferred) {
                        return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                    }
                    events_after_commit.push_back(*deferred);
                }

                std::vector<OrderLifecycleFeeEvent> lifecycle_events;
                lifecycle_events.reserve(staged.closure_reports().size());
                bool missing_lifecycle_identity = false;
                const auto append_terminal_transition =
                        [&](const OrderSubmissionId submission, const WorkingOrder &before,
                            const WorkingOrder &after) {
                            if ((after.status() != OrderStatus::Canceled &&
                                 after.status() != OrderStatus::Expired) ||
                                is_terminal(before.status())) {
                                return;
                            }
                            const auto kind = after.status() == OrderStatus::Expired
                                                      ? OrderLifecycleFeeKind::Expired
                                                      : OrderLifecycleFeeKind::CancellationEffective;
                            lifecycle_events.emplace_back(OrderLifecycleFeeEvent{
                                    .id = {.kind = kind,
                                           .source = submission,
                                           .order_id = after.id()},
                                    .request = before.request(),
                                    .before = std::addressof(before),
                                    .after = std::addressof(after),
                                    .requested_at = now,
                                    .effective_at = now,
                                    .closure_reason = after.closure_reason(),
                            });
                        };
                if (staged.after().status() == OrderStatus::Canceled ||
                    staged.after().status() == OrderStatus::Expired) {
                    const auto submission = orders_.submission_id(staged.after().id());
                    if (!submission) {
                        missing_lifecycle_identity = true;
                    } else {
                        append_terminal_transition(*submission, staged.before(),
                                                   staged.after());
                    }
                }
                staged.for_each_additional_transition(
                        [&](const OrderSubmissionId submission, const WorkingOrder &before,
                            const WorkingOrder &after) {
                            append_terminal_transition(submission, before, after);
                        });
                if (missing_lifecycle_identity) {
                    return Outcome::failure(ApplyFillError::UnknownOrder);
                }

                std::vector<OrderId> reserved_terminal_orders;
                const auto stage_terminal_reserve = [&](const WorkingOrder &terminal) {
                    if (is_terminal(terminal.status()) &&
                        !reservations_.for_order(terminal.id()).empty()) {
                        reserved_terminal_orders.push_back(terminal.id());
                    }
                };
                stage_terminal_reserve(staged.after());
                for (const auto &update : staged.closure_reports()) {
                    if (const auto id = update.order_id()) {
                        if (const auto *after = staged.after_order(*id)) {
                            stage_terminal_reserve(*after);
                        }
                    }
                }
                std::vector<Money> updated_fee_estimate;
                std::optional<std::span<const Money>> updated_fee_amounts;
                if (fee_reserve_estimator_ != nullptr) {
                    auto estimate = estimate_fee_reserve(staged.after(), now);
                    if (!estimate) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    updated_fee_estimate = std::move(estimate).value();
                    updated_fee_amounts.emplace(
                            std::span<const Money>{updated_fee_estimate});
                }
                std::optional<CapitalReservationBook::PreparedReservationTransition>
                        staged_reservation_releases;
                if (!reserved_terminal_orders.empty() ||
                    !reservations_.for_order(staged.after().id()).empty() ||
                    (updated_fee_amounts && !updated_fee_amounts->empty())) {
                    auto releases = reservations_.prepare_fill_transition(
                            staged.after().id(),
                            staged.before().open_quantity().scaled_units(),
                            staged.after().open_quantity().scaled_units(),
                            reserved_terminal_orders, updated_fee_amounts);
                    if (!releases) {
                        return Outcome::failure(
                                ExecutionReplayFailure::CapitalReservationFailed);
                    }
                    staged_reservation_releases.emplace(std::move(releases).value());
                }

                if constexpr (OrderLifecycleFeeModel<Model>) {
                    lifecycle_proposals.reserve(lifecycle_events.size());
                    lifecycle_batches.reserve(lifecycle_events.size());
                    for (const auto &lifecycle_event : lifecycle_events) {
                        lifecycle_proposals.emplace_back(
                                fee_model.prepare_lifecycle(lifecycle_event));
                        const auto proposed = lifecycle_proposals.back().postings();
                        std::vector<FeePosting> postings;
                        if constexpr (std::ranges::sized_range<decltype(proposed)>) {
                            postings.reserve(std::ranges::size(proposed));
                        }
                        for (const auto &fee : proposed) {
                            if (fee.order_id() != lifecycle_event.id.order_id ||
                                fee.submission_id()) {
                                return Outcome::failure(LedgerError::FeeAttributionMismatch);
                            }
                            if (fee.posting_time < now) {
                                return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                            }
                            if (fee.posting_time == now) {
                                lifecycle_due_fees.push_back(fee);
                            } else {
                                const auto deferred =
                                        ReplayEvent::from_payload(fee, fee.posting_time);
                                if (!deferred) {
                                    return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                                }
                                events_after_commit.push_back(*deferred);
                            }
                            postings.push_back(fee);
                        }
                        lifecycle_batches.push_back(
                                {.id = lifecycle_event.id,
                                 .effective_at = lifecycle_event.effective_at,
                                 .fees = std::move(postings)});
                    }
                }

                if (evaluate_execution_capital_ != nullptr) {
                    auto &capital_cash = capital_cash_snapshot_;
                    auto &capital_positions = capital_positions_snapshot_;
                    auto &capital_reserves = capital_reserves_snapshot_;
                    auto &capital_fees = capital_fees_snapshot_;
                    capital_cash.clear();
                    capital_positions.clear();
                    capital_reserves.clear();
                    capital_fees.clear();
                    try {
                        static_cast<void>(ledger_->visit_cash_balances([&](const CurrencyId &,
                                                                           const Money amount) {
                            capital_cash.push_back(amount);
                        }));
                        static_cast<void>(ledger_->visit_positions([&](const InstrumentId &,
                                                                       const Position &position) {
                            capital_positions.push_back(position);
                        }));
                        capital_reserves.reserve(reservations_.amount_count());
                        const auto append_reservation =
                                [&](const CapitalReservation &reservation) noexcept {
                                    capital_reserves.push_back(reservation);
                                };
                        reservations_.visit(append_reservation);
                    } catch (const std::bad_alloc &) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::AllocationFailure,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    } catch (const std::length_error &) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::AllocationFailure,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    if (execution_fees.size() > capital_fees.max_size() ||
                        lifecycle_due_fees.size() >
                                capital_fees.max_size() - execution_fees.size()) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::AllocationFailure,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    try {
                        capital_fees.reserve(execution_fees.size() +
                                             lifecycle_due_fees.size());
                        capital_fees.insert(capital_fees.end(), execution_fees.begin(),
                                            execution_fees.end());
                        capital_fees.insert(capital_fees.end(), lifecycle_due_fees.begin(),
                                            lifecycle_due_fees.end());
                    } catch (const std::bad_alloc &) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::AllocationFailure,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    } catch (const std::length_error &) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::AllocationFailure,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    const InstrumentTermsRevision *active_terms = nullptr;
                    if (terms_catalog_ != nullptr) {
                        const auto selected = terms_catalog_->find(fill.instrument_id(), now, now);
                        if (selected) {
                            active_terms = selected.value();
                        }
                    }
                    const auto capital_decision = evaluate_execution_capital(
                            CapitalExecutionSnapshot{.as_of = now,
                                                     .settled_cash = capital_cash,
                                                     .positions = capital_positions,
                                                     .reserves = capital_reserves},
                            CapitalExecutionCandidate{.fill = fill,
                                                      .trade_cash = cash_posting,
                                                      .fees = capital_fees,
                                                      .instrument_terms = active_terms});
                    if (!capital_decision) {
                        return Outcome::failure(capital_decision.error());
                    }
                    if ((capital_decision.value().action == CapitalExecutionAction::Accept ||
                         capital_decision.value().action == CapitalExecutionAction::Reject) &&
                        capital_decision.value().accepted_quantity) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::InvalidProposal,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    if (capital_decision.value().action == CapitalExecutionAction::Reject) {
                        last_fill_applied_ = false;
                        return Outcome::success();
                    }
                    if (capital_decision.value().action != CapitalExecutionAction::Accept &&
                        capital_decision.value().action !=
                                CapitalExecutionAction::ReduceAndCancelRemainder) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::InvalidProposal,
                                .as_of = now,
                                .instrument_id = fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    if (capital_decision.value().action ==
                        CapitalExecutionAction::ReduceAndCancelRemainder) {
                        const auto accepted = capital_decision.value().accepted_quantity;
                        if (!accepted || accepted->scaled_units() == 0 ||
                            accepted->scaled_units() >= fill.quantity().scaled_units()) {
                            return Outcome::failure(CapitalPolicyDiagnostic{
                                    .error = CapitalPolicyError::InvalidProposal,
                                    .as_of = now,
                                    .instrument_id = fill.instrument_id(),
                                    .currency_id = std::nullopt,
                            });
                        }
                        capital_reduced_quantity_ = *accepted;
                        last_fill_applied_ = false;
                        return Outcome::success();
                    }
                }

                const auto reserved =
                        replay.reserve_pending_additional(events_after_commit.size());
                if (!reserved) {
                    return Outcome::failure(reserved.error());
                }
                std::vector<FeePosting> visibility_fees = execution_fees;
                visibility_fees.insert(visibility_fees.end(), lifecycle_due_fees.begin(),
                                       lifecycle_due_fees.end());
                const auto cash_after = cash_after_execution(
                        cash_posting, std::span<const FeePosting>{visibility_fees});
                auto visibility = stage_visibility(
                        fill, staged.before(), staged.after(),
                        cash_after ? std::move(*cash_after)
                                   : std::vector<std::pair<CurrencyId, Money>>{},
                        projected_position, fill_report.timing);
                const auto finalize = [&]() noexcept {
                    for (const auto &queued_event : events_after_commit) {
                        if (!replay.schedule(queued_event)) {
                            std::terminate();
                        }
                    }
                    report_delivery.commit();
                    fee_model.commit(std::move(proposal));
                    for (auto &lifecycle_proposal : lifecycle_proposals) {
                        fee_model.commit(std::move(lifecycle_proposal));
                    }
                    if (staged_reservation_releases) {
                        staged_reservation_releases->commit();
                    }
                    staged.commit();
                    if (is_terminal(staged.after().status())) {
                        retire_terminal_order(staged.after().id());
                    }
                    for (const auto &update : staged.closure_reports()) {
                        if (const auto id = update.order_id()) {
                            if (*id != staged.after().id()) {
                                retire_terminal_order(*id);
                            }
                        }
                    }
                    if (group_state) {
                        group_state->filled = group_filled_after;
                    }
                    if (bracket_activation_group) {
                        bracket_activation_group->active_capacity = bracket_capacity_after;
                        set_eligibility_barrier(bracket_members_eligibility_barrier,
                                                replay.metadata().processing_sequence);
                    }
                    order_visibility.commit();
                    visibility.commit();
                };
                const auto posted = ledger_->apply_trade_with_lifecycle_fees(
                        fill, cash_posting, std::move(execution_fees),
                        std::move(lifecycle_batches), finalize);
                if (!posted) {
                    return Outcome::failure(posted.error());
                }
                last_applied_fill_ = fill;
                return Outcome::success();
            }

            template <CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] Result<void, AccountingReplayError> apply_accounted_resolving_capital(
                    const Fill &initial_fill, const WorkingOrder &order,
                    const ExecutionId execution, const MarketTimestamp now,
                    const ReplayContext &replay, CashModel &cash_model, Model &fee_model,
                    const OrderClosureReason cancel_reason) {
                using Outcome = Result<void, AccountingReplayError>;
                auto reduced_fill = std::optional<Fill>{};
                const auto *candidate = std::addressof(initial_fill);
                auto effective_cancel_reason = cancel_reason;
                constexpr std::size_t maximum_reductions = 32;
                for (std::size_t attempt = 0; attempt <= maximum_reductions; ++attempt) {
                    auto applied = apply_accounted(
                            *candidate, order, execution, now, replay, cash_model,
                            fee_model, effective_cancel_reason);
                    if (!applied || last_fill_applied_ || !capital_reduced_quantity_) {
                        return applied;
                    }
                    if (order.request().time_in_force() == TimeInForce::FillOrKill) {
                        return close_order<AccountingReplayError>(
                                order.id(), false, OrderClosureReason::CapitalPolicy,
                                now, now, replay);
                    }
                    if (attempt == maximum_reductions) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::InvalidProposal,
                                .as_of = now,
                                .instrument_id = initial_fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    const auto next = Fill::from_execution(
                            execution, order.id(), initial_fill.instrument_id(),
                            initial_fill.side(), initial_fill.price(),
                            *capital_reduced_quantity_, now);
                    if (!next || next->quantity().scaled_units() == 0 ||
                        next->quantity().scaled_units() >= candidate->quantity().scaled_units()) {
                        return Outcome::failure(CapitalPolicyDiagnostic{
                                .error = CapitalPolicyError::InvalidProposal,
                                .as_of = now,
                                .instrument_id = initial_fill.instrument_id(),
                                .currency_id = std::nullopt,
                        });
                    }
                    reduced_fill = *next;
                    candidate = std::addressof(*reduced_fill);
                    effective_cancel_reason = OrderClosureReason::CapitalPolicy;
                }
                return Outcome::failure(CapitalPolicyDiagnostic{
                        .error = CapitalPolicyError::InvalidProposal,
                        .as_of = now,
                        .instrument_id = initial_fill.instrument_id(),
                        .currency_id = std::nullopt,
                });
            }

            struct BatchIntentAlias {
                OrderSubmissionId canonical_key;
                IntentTimes timing;
            };

            OrderSubmissions orders_;
            CapitalReservationBook reservations_;
            DefaultOrderValidationPolicy default_order_validation_{};
            std::map<InstrumentId, std::deque<PendingOrder>> pending_;
            std::vector<PendingArrival> pending_arrivals_;
            std::vector<std::uint8_t> pending_arrival_active_;
            std::size_t active_pending_arrivals_{};
            std::vector<ExpiringOrder> expiry_heap_;
            std::size_t active_expiring_orders_{};
            std::map<OrderCancelRequestId, CancelDecision> cancel_requests_;
            std::map<OrderGroupId, OcoGroupState> oco_groups_;
            std::map<OrderId, OrderGroupId> order_groups_;
            std::map<OrderId, OrderGroupId> bracket_groups_by_parent_;
            using ExecutionCapitalEvaluator = CapitalExecutionResult (*)(
                    const void *, const CapitalExecutionSnapshot &,
                    const CapitalExecutionCandidate &);
            const void *execution_capital_model_{};
            ExecutionCapitalEvaluator evaluate_execution_capital_{};
            std::vector<Money> capital_cash_snapshot_;
            std::vector<Position> capital_positions_snapshot_;
            std::vector<CapitalReservation> capital_reserves_snapshot_;
            std::vector<FeePosting> capital_fees_snapshot_;
            bool last_fill_applied_{true};
            std::optional<Fill> last_applied_fill_;
            std::optional<Quantity> capital_reduced_quantity_;
            std::map<OrderGroupId, OrderId> bracket_parents_by_group_;
            std::map<OrderGroupId, BracketDefinition> bracket_definitions_;
            std::vector<std::uint64_t> eligibility_barriers_;
            std::optional<std::map<InstrumentId, QuoteEvent>> standing_quotes_;
            std::optional<std::chrono::nanoseconds> standing_quote_age_;
            std::set<std::pair<MarketTimestamp, InstrumentId>> standing_by_observation_;
            std::map<OrderId, VisibleSnapshot<WorkingOrder>> visible_orders_;
            std::map<OrderSubmissionId, std::deque<PendingOrderUpdate>> pending_order_updates_;
            std::map<CurrencyId, VisibleSnapshot<Money>> visible_cash_;
            std::map<InstrumentId, VisibleSnapshot<std::optional<Position>>>
                    visible_positions_;
            std::map<ExecutionId, PendingVisibility> pending_visibility_;
            std::map<ReportStreamId, ReportStreamState> report_streams_;
            std::map<OrderSubmissionId, RiskSubmissionDecision> risk_decisions_;
            std::map<OrderSubmissionId, BatchIntentAlias> batch_intent_aliases_;
            std::map<OrderSubmissionId, std::pair<PositionTargetKey, IntentRevision>>
                    target_submission_sources_;
            const void *hard_risk_model_{};
            HardRiskEvaluator evaluate_hard_risk_{};
            std::uint64_t last_execution_{0};
            std::uint64_t next_order_state_revision_{};
            bool submitting_{false};
            bool batch_preflighting_{false};
            bool canceling_{false};
            bool queue_working_orders_{false};
            std::optional<ExecutionProfileId> target_execution_profile_;
            ReplayInputCapabilities capabilities_;
            OrderSessionCalendar session_calendar_;
            const InstrumentTermsCatalog *terms_catalog_{};
            const void *validation_policy_{};
            Result<OrderRequest, OrderValidationError> (*validate_order_)(
                    const void *, const OrderRequest &, const InstrumentTermsRevision *,
                    MarketTimestamp){};
            const void *execution_policy_{};
            bool (*time_in_force_support_)(const void *,
                                           const OrderRequest &) noexcept {};
            bool (*execution_attempt_)(const void *, const ReplayEvent &,
                                       const WorkingOrder &, MarketTimestamp,
                                       OrderAcceptanceCutoff) noexcept {};
            const void *custom_trigger_policy_{};
            ReplayDataCapability (*custom_trigger_capabilities_)(
                    const void *, const OrderRequest &) noexcept {};
            PortfolioLedger *ledger_{};
            void *lifecycle_fee_model_{};
            LifecycleFeeHandler lifecycle_fee_handler_{};
            FeeReserveEstimator fee_reserve_estimator_{};
            const void *order_eligibility_model_{};
            OrderEffectiveTimeResolver resolve_order_effective_at_{};
            CancellationEffectiveTimeResolver resolve_cancellation_effective_at_{};
            const void *report_delivery_model_{};
            ReportDeliveryResolver resolve_report_delivery_{};
            struct OrderTiming {
                MarketTimestamp effective_at;
            };
            std::vector<OrderTiming> order_timings_;
            std::vector<std::uint8_t> missed_execution_opportunities_;

            [[nodiscard]] bool execution_eligible_at(
                    const OrderId id,
                    const std::uint64_t processing_sequence) const noexcept {
                const auto ordinal = static_cast<std::uint64_t>(id);
                if (ordinal == 0 || ordinal > eligibility_barriers_.size()) {
                    return true;
                }
                const auto barrier =
                        eligibility_barriers_.at(static_cast<std::size_t>(ordinal - 1));
                return barrier == std::numeric_limits<std::uint64_t>::max() ||
                       processing_sequence > barrier;
            }

            [[nodiscard]] MarketTimestamp order_effective_at(
                    const OrderId id, const MarketTimestamp fallback) const noexcept {
                const auto ordinal = static_cast<std::uint64_t>(id);
                if (ordinal == 0 || ordinal > order_timings_.size()) {
                    return fallback;
                }
                return order_timings_.at(static_cast<std::size_t>(ordinal - 1)).effective_at;
            }

            [[nodiscard]] bool missed_execution_opportunity(const OrderId id) const noexcept {
                const auto ordinal = static_cast<std::uint64_t>(id);
                return ordinal != 0 && ordinal <= missed_execution_opportunities_.size() &&
                       missed_execution_opportunities_.at(
                               static_cast<std::size_t>(ordinal - 1)) != 0;
            }

            void mark_execution_opportunity_missed(const OrderId id) noexcept {
                const auto ordinal = static_cast<std::uint64_t>(id);
                if (ordinal != 0 && ordinal <= missed_execution_opportunities_.size()) {
                    missed_execution_opportunities_.at(
                            static_cast<std::size_t>(ordinal - 1)) = 1U;
                }
            }

            [[nodiscard]] static std::optional<MarketTimestamp> observation_source_at(
                    const ReplayEvent &event) {
                return std::visit([]<typename Payload>(const Payload &payload)
                                          -> std::optional<MarketTimestamp> {
                    if constexpr (requires { payload.timestamp; }) {
                        return payload.timestamp;
                    } else if constexpr (std::same_as<Payload, BarEvent>) {
                        return payload.available_at();
                    } else if constexpr (std::same_as<Payload, BarOpenEvent>) {
                        return payload.starts_at;
                    } else {
                        return std::nullopt;
                    }
                }, event.payload());
            }

            void
            set_eligibility_barrier(const std::span<const OrderId> orders,
                                    const std::uint64_t processing_sequence) noexcept {
                for (const auto id : orders) {
                    const auto ordinal = static_cast<std::uint64_t>(id);
                    if (ordinal != 0 && ordinal <= eligibility_barriers_.size()) {
                        eligibility_barriers_.at(static_cast<std::size_t>(ordinal - 1)) =
                                processing_sequence;
                    }
                }
            }
        };

    } // namespace detail

    inline std::optional<WorkingOrder>
    StrategyLifecycleContext::order(const OrderId id) const noexcept {
        return state_.order(id);
    }

    inline std::optional<Money>
    StrategyLifecycleContext::cash(const CurrencyId currency_id) const noexcept {
        return state_.cash(currency_id);
    }

    inline std::optional<Position>
    StrategyLifecycleContext::position(const InstrumentId instrument_id) const noexcept {
        return state_.position(instrument_id);
    }

    namespace detail {

        template <StrategyLifecycleHooks Strategy>
        void notify_strategy_start(Strategy &strategy,
                                   const StrategyLifecycleContext &context) {
            if constexpr (requires { strategy.on_start(context); }) {
                strategy.on_start(context);
            }
        }

        template <StrategyLifecycleHooks Strategy>
        void notify_strategy_finish(Strategy &strategy,
                                    const StrategyLifecycleContext &context) {
            if constexpr (requires { strategy.on_finish(context); }) {
                strategy.on_finish(context);
            }
        }

        template <typename Strategy>
        class StrategyCallbackView {
        public:
            StrategyCallbackView(Strategy &strategy,
                                 const StrategySubscriptions &subscriptions) noexcept
                : strategy_{strategy}, subscriptions_{subscriptions} {}

            void operator()(const ReplayEvent &event,
                            const ExecutionReplayContext &context) const {
                if (subscriptions_.get().matches(event)) {
                    std::invoke(strategy_, event, context);
                }
            }

        private:
            std::reference_wrapper<Strategy> strategy_;
            std::reference_wrapper<const StrategySubscriptions> subscriptions_;
        };

        template <typename Error, typename Strategy, typename State, typename Run>
            requires StrategyLifecycleHooks<Strategy> &&
                     StrategySubscriptionDeclaration<Strategy> &&
                     StrategyInputRequirementDeclaration<Strategy>
        [[nodiscard]] Result<void, Error> run_strategy_with_lifecycle(
                Strategy &strategy, const State &state,
                const ReplayInputCapabilities input_capabilities, Run &&run) {
            if constexpr (requires(const Strategy &candidate) {
                              candidate.required_input_capabilities();
                          }) {
                const auto requirements = std::as_const(strategy).required_input_capabilities();
                if (const auto missing = requirements.first_unsatisfied_by(input_capabilities)) {
                    return Result<void, Error>::failure(Error{*missing});
                }
            }
            auto subscriptions = StrategySubscriptions::all();
            StrategyCallbackView<Strategy> callback{strategy, subscriptions};
            const auto start = [&] {
                notify_strategy_start(
                        strategy,
                        state.lifecycle_context(StrategyLifecyclePhase::Starting));
                if constexpr (requires { strategy.subscriptions(); }) {
                    subscriptions = strategy.subscriptions();
                }
            };
            auto result = std::invoke(std::forward<Run>(run), start, callback);
            if (result) {
                notify_strategy_finish(
                        strategy,
                        state.lifecycle_context(StrategyLifecyclePhase::Finishing));
            }
            return result;
        }

    } // namespace detail

    template <typename Arbitrator>
    Result<IntentBatchReplayReceipt, IntentBatchReplayError>
    ExecutionReplayContext::submit_intent_batch_impl(
            const std::span<const DirectOrderIntent> intents,
            const std::span<const OrderCapitalReservationProposal> reservations,
            const std::span<const IntentEquivalentCandidateGroup> equivalent_groups,
            const std::span<const IntentConflictPair> conflicts,
            const Arbitrator *arbitrator) const {
        using Outcome = Result<IntentBatchReplayReceipt, IntentBatchReplayError>;
        if (std::cmp_greater(intents.size(), std::numeric_limits<std::ptrdiff_t>::max())) {
            return Outcome::failure(IntentBatchReplayFailure::BatchTooLarge);
        }
        for (const auto &intent : intents) {
            if (intent.timing.effective_at < intent.timing.known_at ||
                intent.timing.known_at > now_ || intent.timing.effective_at > now_) {
                return Outcome::failure(IntentBatchReplayFailure::IntentNotYetAvailable);
            }
        }

        IntentBatchReplayReceipt receipt{
                .submissions = {},
                .preflight_rejections = {},
                .coalesced_representatives = {},
                .arbitration = {},
        };
        std::vector<OrderSubmissionId> identities;
        identities.reserve(intents.size());
        std::vector<RiskCandidate> candidates;
        candidates.reserve(intents.size());
        std::vector<std::uint8_t> validated_candidates(intents.size(), 1U);
        std::vector<std::optional<OrderSubmissionError>> validation_rejected(intents.size());
        std::vector<std::optional<RiskSubmissionResult>> retries(intents.size());
        for (const auto &intent : intents) {
            identities.push_back(intent.submission_id);
            candidates.push_back(RiskCandidate{
                    .source = intent.submission_id,
                    .request = intent.request,
            });
        }
        std::ranges::sort(identities);
        for (std::size_t index = 1; index < identities.size(); ++index) {
            if (identities.at(index - 1U) == identities.at(index)) {
                return Outcome::failure(IntentBatchReplayFailure::DuplicateSubmissionId);
            }
        }
        struct IndexedReserveProposal {
            OrderSubmissionId submission_id{};
            std::span<const Money> amounts;
            CapitalReservationRemainderPolicy remainder_policy{
                    CapitalReservationRemainderPolicy::ProportionalToOpenQuantity};
        };
        std::vector<IndexedReserveProposal> indexed_reservations;
        indexed_reservations.reserve(reservations.size());
        for (const auto &proposal : reservations) {
            if (proposal.submission_id == OrderSubmissionId{} ||
                !std::ranges::binary_search(identities, proposal.submission_id) ||
                !CapitalReservationBook::valid_remainder_policy(proposal.remainder_policy)) {
                return Outcome::failure(IntentBatchReplayFailure::InvalidReservationProposal);
            }
            if (CapitalReservationBook::validate_amounts(proposal.amounts)) {
                return Outcome::failure(IntentBatchReplayFailure::InvalidReservationProposal);
            }
            indexed_reservations.push_back(IndexedReserveProposal{
                    .submission_id = proposal.submission_id,
                    .amounts = proposal.amounts,
                    .remainder_policy = proposal.remainder_policy,
            });
        }
        std::ranges::sort(indexed_reservations, {}, &IndexedReserveProposal::submission_id);
        for (std::size_t index = 1; index < indexed_reservations.size(); ++index) {
            if (indexed_reservations.at(index - 1U).submission_id ==
                indexed_reservations.at(index).submission_id) {
                return Outcome::failure(IntentBatchReplayFailure::InvalidReservationProposal);
            }
        }
        const auto reserve_for = [&indexed_reservations](const OrderSubmissionId id) {
            const auto proposal = std::ranges::lower_bound(
                    indexed_reservations, id, {}, &IndexedReserveProposal::submission_id);
            return proposal != indexed_reservations.end() && proposal->submission_id == id
                           ? proposal->amounts
                           : std::span<const Money>{};
        };
        const auto remainder_policy_for = [&indexed_reservations](const OrderSubmissionId id) {
            const auto proposal = std::ranges::lower_bound(
                    indexed_reservations, id, {}, &IndexedReserveProposal::submission_id);
            return proposal != indexed_reservations.end() && proposal->submission_id == id
                           ? proposal->remainder_policy
                           : CapitalReservationRemainderPolicy::ProportionalToOpenQuantity;
        };
        const auto same_reserve = [](const std::span<const Money> left,
                                     const std::span<const Money> right) noexcept {
            if (left.size() != right.size()) {
                return false;
            }
            return std::ranges::all_of(left, [&right](const Money amount) {
                return std::ranges::find_if(right, [amount](const Money candidate) {
                           return candidate.currency_id() == amount.currency_id() &&
                                  candidate == amount;
                       }) != right.end();
            });
        };
        if (const auto valid = detail::validate_conflicts(candidates.size(), conflicts); !valid) {
            return Outcome::failure(valid.error());
        }

        std::vector<std::uint8_t> group_membership(intents.size(), 0U);
        for (const auto &group : equivalent_groups) {
            if (group.candidate_indices.size() < 2U) {
                return Outcome::failure(IntentCoalescingError::InvalidGroup);
            }
            const auto first_index = group.candidate_indices.front();
            if (first_index >= intents.size()) {
                return Outcome::failure(IntentCoalescingError::InvalidGroup);
            }
            const auto &first = *std::ranges::next(
                    intents.begin(), static_cast<std::ptrdiff_t>(first_index));
            for (const auto index : group.candidate_indices) {
                if (index >= intents.size()) {
                    return Outcome::failure(IntentCoalescingError::InvalidGroup);
                }
                if (group_membership.at(index) != 0U) {
                    return Outcome::failure(IntentCoalescingError::DuplicateMembership);
                }
                group_membership.at(index) = 1U;
                const auto &candidate = *std::ranges::next(
                        intents.begin(), static_cast<std::ptrdiff_t>(index));
                if (candidate.request != first.request) {
                    return Outcome::failure(IntentCoalescingError::IncompatibleRequests);
                }
            }
        }

        if (!state_.try_begin_intent_batch()) {
            return Outcome::failure(IntentBatchReplayFailure::InProgress);
        }
        struct BatchGuard {
            explicit BatchGuard(detail::ExecutionReplayState &owner) noexcept : state{owner} {}
            BatchGuard(const BatchGuard &) = delete;
            BatchGuard &operator=(const BatchGuard &) = delete;
            BatchGuard(BatchGuard &&) = delete;
            BatchGuard &operator=(BatchGuard &&) = delete;
            detail::ExecutionReplayState &state;
            ~BatchGuard() noexcept { state.end_intent_batch(); }
        } batch_guard{state_};

        receipt.preflight_rejections.reserve(intents.size());
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            const auto &intent = *std::ranges::next(
                    intents.begin(), static_cast<std::ptrdiff_t>(index));
            retries.at(index) = state_.retry_batch_submission(
                    intent.submission_id, intent.request, intent.timing);
            if (retries.at(index)) {
                validated_candidates.at(index) = 0U;
                continue;
            }
            auto prepared = state_.prepare_batch_request(
                    candidates.at(index).request, now_);
            if (!prepared) {
                validated_candidates.at(index) = 0U;
                validation_rejected.at(index) = prepared.error();
                receipt.preflight_rejections.push_back(IntentBatchPreflightRejection{
                        .candidate_index = index,
                        .reason = RiskSubmissionError{prepared.error()},
                });
                continue;
            }
            candidates.at(index).request = std::move(prepared).value();
        }

        std::vector<std::size_t> eligible_source_indices;
        std::vector<RiskCandidate> eligible_candidates;
        eligible_source_indices.reserve(intents.size());
        eligible_candidates.reserve(intents.size());
        receipt.preflight_rejections.reserve(intents.size());
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            if (validated_candidates.at(index) == 0U) {
                continue;
            }
            auto assessed = state_.evaluate_hard_risk(candidates.at(index), now_);
            if (!assessed) {
                return Outcome::failure(assessed.error());
            }
            auto decision = std::move(assessed).value();
            if (decision.disposition == RiskGateDisposition::Rejected) {
                if (decision.maximum_quantity || decision.diagnostics.empty()) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                receipt.preflight_rejections.push_back(IntentBatchPreflightRejection{
                        .candidate_index = index,
                        .reason = RiskSubmissionError{std::move(decision)},
                });
                continue;
            }
            if (decision.disposition == RiskGateDisposition::Reduced &&
                (!decision.maximum_quantity || decision.diagnostics.empty() ||
                 decision.maximum_quantity->scaled_units() == 0 ||
                 decision.maximum_quantity->scaled_units() >=
                         candidates.at(index).request.quantity().scaled_units())) {
                return Outcome::failure(HardRiskGateError::InvalidAssessment);
            }
            if (decision.disposition == RiskGateDisposition::Reduced) {
                const auto maximum_quantity = decision.maximum_quantity;
                if (!maximum_quantity) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                const auto reduced = candidates.at(index).request.with_quantity(*maximum_quantity);
                if (!reduced) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                candidates.at(index).request = *reduced;
            }
            eligible_source_indices.push_back(index);
            eligible_candidates.push_back(candidates.at(index));
        }

        std::vector<std::size_t> source_to_eligible(candidates.size(), candidates.size());
        for (std::size_t index = 0; index < eligible_source_indices.size(); ++index) {
            source_to_eligible.at(eligible_source_indices.at(index)) = index;
        }
        std::vector<std::vector<std::size_t>> remapped_group_storage;
        remapped_group_storage.reserve(equivalent_groups.size());
        for (const auto &group : equivalent_groups) {
            std::vector<std::size_t> mapped;
            mapped.reserve(group.candidate_indices.size());
            for (const auto source_index : group.candidate_indices) {
                const auto eligible_index = source_to_eligible.at(source_index);
                if (eligible_index != candidates.size()) {
                    mapped.push_back(eligible_index);
                }
            }
            if (mapped.size() > 1U) {
                remapped_group_storage.push_back(std::move(mapped));
            }
        }
        std::vector<IntentEquivalentCandidateGroup> remapped_groups;
        remapped_groups.reserve(remapped_group_storage.size());
        for (const auto &group : remapped_group_storage) {
            remapped_groups.push_back(IntentEquivalentCandidateGroup{
                    .candidate_indices = std::span<const std::size_t>{group},
            });
        }
        std::vector<IntentConflictPair> eligible_conflicts;
        eligible_conflicts.reserve(conflicts.size());
        for (const auto &conflict : conflicts) {
            const auto first = source_to_eligible.at(conflict.first);
            const auto second = source_to_eligible.at(conflict.second);
            if (first != candidates.size() && second != candidates.size()) {
                eligible_conflicts.push_back(IntentConflictPair{.first = first, .second = second});
            }
        }

        auto coalesced = coalesce_equivalent_intents(eligible_candidates, remapped_groups);
        if (!coalesced) {
            return Outcome::failure(coalesced.error());
        }

        std::vector<std::size_t> source_to_coalesced(eligible_candidates.size(),
                                                     eligible_candidates.size());
        std::vector<RiskCandidate> coalesced_candidates;
        coalesced_candidates.reserve(coalesced.value().size());
        for (std::size_t index = 0; index < coalesced.value().size(); ++index) {
            const auto &group = coalesced.value().at(index);
            const auto representative_source =
                    eligible_source_indices.at(group.representative_index);
            const auto representative_intent = *std::ranges::next(
                    intents.begin(), static_cast<std::ptrdiff_t>(representative_source));
            const auto representative_reserve = reserve_for(representative_intent.submission_id);
            coalesced_candidates.push_back(eligible_candidates.at(group.representative_index));
            for (std::size_t source_index = 0;
                 source_index < group.provenance_index_count(); ++source_index) {
                const auto eligible_index = group.provenance_index_at(source_index);
                const auto original_index = eligible_source_indices.at(eligible_index);
                const auto source_intent = *std::ranges::next(
                        intents.begin(), static_cast<std::ptrdiff_t>(original_index));
                const auto source_reserve = reserve_for(source_intent.submission_id);
                if (!same_reserve(representative_reserve, source_reserve) ||
                    remainder_policy_for(representative_intent.submission_id) !=
                            remainder_policy_for(source_intent.submission_id)) {
                    return Outcome::failure(
                            IntentBatchReplayFailure::InvalidReservationProposal);
                }
                source_to_coalesced.at(eligible_index) = index;
            }
        }

        std::vector<IntentConflictPair> coalesced_conflicts;
        coalesced_conflicts.reserve(eligible_conflicts.size());
        for (const auto &conflict : eligible_conflicts) {
            const auto first = source_to_coalesced.at(conflict.first);
            const auto second = source_to_coalesced.at(conflict.second);
            if (first == second) {
                return Outcome::failure(IntentArbitrationError::InvalidConflictGraph);
            }
            coalesced_conflicts.push_back(IntentConflictPair{
                    .first = std::min(first, second),
                    .second = std::max(first, second),
            });
        }
        std::ranges::sort(coalesced_conflicts, [](const auto &left, const auto &right) {
            return left.first < right.first ||
                   (left.first == right.first && left.second < right.second);
        });
        coalesced_conflicts.erase(std::ranges::unique(coalesced_conflicts).begin(),
                                  coalesced_conflicts.end());

        auto arbitration = [&] {
            if constexpr (std::same_as<Arbitrator, intents_dummy_policy>) {
                return arbitrate_intents(coalesced_candidates, coalesced_conflicts);
            } else {
                return arbitrate_intents(*arbitrator, coalesced_candidates,
                                         coalesced_conflicts);
            }
        }();
        if (!arbitration) {
            return Outcome::failure(arbitration.error());
        }

        receipt.arbitration = std::move(arbitration).value();
        receipt.coalesced_representatives.reserve(coalesced.value().size());
        for (const auto &group : coalesced.value()) {
            receipt.coalesced_representatives.push_back(
                    eligible_source_indices.at(group.representative_index));
        }
        std::vector<std::optional<CoalescedIntentCandidate>> selected_groups(intents.size());
        std::vector<std::vector<DirectOrderIntent>> selected_sources(intents.size());
        for (const auto selected_index : receipt.arbitration.selected_indices) {
            const auto &group = coalesced.value().at(selected_index);
            const auto representative = eligible_source_indices.at(group.representative_index);
            CoalescedIntentCandidate provenance{
                    .representative_index = representative,
                    .additional_provenance_indices = {},
            };
            provenance.additional_provenance_indices.reserve(
                    group.additional_provenance_indices.size());
            for (const auto source_index : group.additional_provenance_indices) {
                provenance.additional_provenance_indices.push_back(
                        eligible_source_indices.at(source_index));
            }
            selected_groups.at(representative) = std::move(provenance);
            auto &sources = selected_sources.at(representative);
            sources.reserve(group.provenance_index_count());
            sources.push_back(*std::ranges::next(
                    intents.begin(), static_cast<std::ptrdiff_t>(representative)));
            for (const auto source_index : group.additional_provenance_indices) {
                const auto original_index = eligible_source_indices.at(source_index);
                sources.push_back(*std::ranges::next(
                        intents.begin(), static_cast<std::ptrdiff_t>(original_index)));
            }
        }

        receipt.submissions.reserve(intents.size());
        for (std::size_t index = 0; index < intents.size(); ++index) {
            const auto &intent = *std::ranges::next(
                    intents.begin(), static_cast<std::ptrdiff_t>(index));
            auto retry = std::move(retries.at(index));
            if (retry.has_value()) {
                receipt.submissions.push_back(IntentBatchOrderResult{
                        .representative_index = index,
                        .provenance = CoalescedIntentCandidate{
                                .representative_index = index,
                                .additional_provenance_indices = {},
                        },
                        .result = std::move(retry).value(),
                });
                continue;
            }
            auto validation_error = validation_rejected.at(index);
            if (validation_error.has_value()) {
                receipt.submissions.push_back(IntentBatchOrderResult{
                        .representative_index = index,
                        .provenance = CoalescedIntentCandidate{
                                .representative_index = index,
                                .additional_provenance_indices = {},
                        },
                        .result = RiskSubmissionResult::failure(std::move(validation_error).value()),
                });
                continue;
            }
            auto selected_group = std::move(selected_groups.at(index));
            if (selected_group.has_value()) {
                receipt.submissions.push_back(IntentBatchOrderResult{
                        .representative_index = index,
                        .provenance = std::move(selected_group).value(),
                        .result = state_.submit_batch_intent(
                                intent, selected_sources.at(index), now_, replay_,
                                reserve_for(intent.submission_id),
                                remainder_policy_for(intent.submission_id)),
                });
            }
        }
        return Outcome::success(std::move(receipt));
    }

    /**
     * @brief Replays observations with a caller-selected execution policy.
     * @param events Single-pass feed ordered by availability time, or a lazy
     *               `merge_replay_feeds()` result.
     *               Feed-supplied fills are rejected. Supplied order updates
     *               are delivered without changing the registry.
     * @param policy Proposes fills on observations or through `on_order_arrival()`.
     *               Observation policies are called per working order of the
     *               observed instrument, in acceptance order. They receive the
     * event, order snapshot, acceptance time, cutoff, and proposed execution ID. A
     * policy with `noexcept end_event()` may provide `noexcept begin_event()` for
     * quotes or `noexcept begin_trade_print()` for a trade print and its
     * availability time. An optional `noexcept can_match_more_orders()` returning
     *               `bool` may stop this observation's scan when no later
     *               order can fill.
     *               Arrival policies receive the cached quote with remaining size,
     *               order snapshot, arrival time, and proposed execution ID.
     *               Stop orders select trade-price, executable-quote, or
     * completed-bar triggers. Replay reports activation before the market callback;
     *               the triggering observation cannot also fill. Arrival-only
     * policies reject stop orders as unsupported. A const `noexcept
     * maximum_quote_age()` returning nonnegative nanoseconds sets an inclusive
     * cache limit for the run. Policies may provide `on_fill_applied()` to
     * observe committed fills. The hook runs after execution and accounting
     * commit; if it throws, the run stops and the committed fill remains in
     * the ledger and execution history. Inputs are borrowed for the call. If both
     * interfaces are provided, replay uses the arrival interface. Policies may
     * provide `noexcept try_begin_replay()` returning `bool` and `noexcept
     * end_replay()` returning `void` to guard a run. Failed acquisition returns
     * `PolicyInUse` before events are read. Replay releases a successful
     * acquisition on exit.
     * @param strategy Called for selected successfully handled events, including
     *                 fill reports. Its event and context are borrowed. It may
     *                 provide `subscriptions() const`, returning
     *                 `StrategySubscriptions`; absent that member, all public
     *                 events are selected. It may also provide optional
     *                 `on_start` and `on_finish` hooks accepting a borrowed
     *                 `StrategyLifecycleContext` and returning `void`. An
     *                 optional `required_input_capabilities() const` declaration
     *                 is checked against `input_capabilities` before `on_start`.
     * @param pending_capacity Initial scheduler reservation.
     * @param quote_quality Handling for non-positive quotes and, when configured,
     * stale observations.
     * @param input_capabilities Feed-declared observation capabilities by
     * instrument. A stop request is rejected before ID assignment if its trigger
     * source is absent. Strategy requirements are checked against this same table
     * before lifecycle hooks or event delivery.
     * @param session_calendar Borrowed instrument session calendar used to resolve
     * DAY order expiry.
     * @param order_terms Optional point-in-time catalog used by the built-in tick
     * and quantity rules.
     * @param order_validation Policy that accepts or explicitly adjusts the request
     * before risk checks.
     * @param hard_risk_gate Optional hard gate evaluated synchronously before order
     * ID assignment. Risk rejection returns diagnostics without mutating submission state.
     * @param order_eligibility Determines the order's venue-effective time from its
     * strategy decision time. The zero-latency model is the default.
     * @param report_delivery Selects report delay, optional ordered stream, route,
     * and profile attribution. The immediate policy is the default.
     * @return Success or the first replay or execution error.
     *
     * Observation matching and its accounting commit run before strategy
     * delivery. Same-time fill reports are delivered before that observation's
     * callback, so read-only context snapshots do not expose unreported fills.
     * Arrival matching runs after each strategy callback for orders it newly
     * accepted, in ID order. A delayed arrival receives an internal scheduler
     * wake at its exact venue-effective time. It sees only the latest quote
     * delivered before that wake; a later-available quote cannot be used early.
     * Configured quote-age limits are checked at the wake. Known displayed size
     * is consumed only on a committed fill. Internal wakes are not sent to the
     * strategy callback.
     * Fill reports are queued at execution time. Input, allocation, and
     * callback exceptions propagate. On failure, delivery stops and pending
     * reports are discarded. Earlier callback effects remain.
     * A present `on_start` runs after scheduler setup and before the first
     * event. A present `on_finish` runs only after successful replay, run-end
     * processing, and delivery of reports generated by that processing. Both
     * hooks are command-free; hook exceptions propagate. `on_finish` is not
     * called after replay or callback failure.
     * Skipped quotes remain visible to the strategy callback. Strict quote
     * quality failures stop before matching and before that callback.
     * The optional event hooks bracket quote or trade print matching and
     * begin before any quote quality check.
     * `on_fill_applied` runs only after the engine successfully applies a fill.
     * If the hook throws, the committed fill remains applied and replay stops.
     * Subscriptions filter strategy callback delivery only; execution, matching,
     * accounting, and report-visible state updates still process every event.
     * The subscription value is read once after `on_start` and before the first
     * event callback.
     * An optional `required_input_capabilities()` declaration is evaluated before
     * `on_start`; a missing capability returns a typed diagnostic without reading
     * the feed or invoking strategy lifecycle hooks.
     * A timing policy may provide `cancellation_effective_at`; otherwise its
     * `order_effective_at` result is used for cancellation messages as well.
     * Generated acknowledgements, order-state updates, fills, and cancellation
     * reports are scheduled at their modeled strategy-visible times. A declared
     * ordered report stream preserves creation order and records any additional
     * queueing delay needed to do so. Reports on independent streams may arrive
     * out of order; order-state revisions prevent an older snapshot from
     * overwriting a newer one.
     */
    template <ReplayEventRange Events, typename Policy, typename Handler,
              typename ValidationPolicy = DefaultOrderValidationPolicy,
              typename HardRiskGateType = detail::NoHardRiskGate,
              typename OrderEligibilityPolicyType = ZeroLatencyOrderEligibility,
              typename ReportDeliveryPolicyType = ImmediateReportDeliveryPolicy>
        requires ReplayExecutionPolicy<Policy> &&
                 OrderRequestValidationPolicy<ValidationPolicy> &&
                 ReplayHardRiskGate<HardRiskGateType> &&
                 OrderEligibilityPolicy<OrderEligibilityPolicyType> &&
                 ReportDeliveryPolicy<ReportDeliveryPolicyType> &&
                 StrategyLifecycleHooks<Handler> &&
                 StrategySubscriptionDeclaration<Handler> &&
                 StrategyInputRequirementDeclaration<Handler> &&
                 StrategyEventHandler<Handler>
    [[nodiscard]] Result<void, ExecutionReplayError>
    replay_with_execution(Events &&events, Policy &&policy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                                            // policy is borrowed for this run.
                          Handler &&strategy,               // NOLINT(cppcoreguidelines-missing-std-forward):
                                                            // run-scoped policy and strategy are
                                                            // borrowed and reused.
                          const std::size_t pending_capacity = 0,
                          const QuoteQualityPolicy quote_quality = {},
                          const ReplayInputCapabilities input_capabilities = {},
                          const OrderSessionCalendar session_calendar = {},
                          const InstrumentTermsCatalog *order_terms = nullptr,
                          ValidationPolicy &&order_validation = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                                // validator is reused per order.
                          {},
                          const HardRiskGateType &hard_risk_gate = {},
                          const OrderEligibilityPolicyType &order_eligibility = {},
                          const ReportDeliveryPolicyType &report_delivery = {}) {
        if (quote_quality.maximum_quote_age &&
            quote_quality.maximum_quote_age->count() < 0) {
            return Result<void, ExecutionReplayError>::failure(
                    ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        const detail::ReplayPolicyGuard policy_guard{policy};
        if (!policy_guard.acquired()) {
            return Result<void, ExecutionReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard validation_guard{order_validation};
        if (!validation_guard.acquired()) {
            return Result<void, ExecutionReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        detail::ExecutionReplayState state{nullptr, policy, input_capabilities,
                                           session_calendar, order_terms};
        state.set_order_eligibility_policy(order_eligibility);
        state.set_report_delivery_policy(report_delivery);
        state.set_order_validation(order_terms, order_validation);
        state.set_hard_risk_gate(hard_risk_gate);
        return detail::run_strategy_with_lifecycle<ExecutionReplayError>(
                strategy, state, input_capabilities, [&](auto &&start, auto &callback) {
                    return detail::run_scheduled_replay<ExecutionReplayError>(
                            std::forward<Events>(events),
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.prepare_execution(event, replay, policy,
                                                               quote_quality);
                            },
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.notify_execution(event, replay, policy,
                                                              callback);
                            },
                            [](const ReplayEvent &historical) {
                                using Outcome = Result<void, ExecutionReplayError>;
                                if (std::holds_alternative<Fill>(historical.payload())) {
                                    return Outcome::failure(
                                            ExecutionReplayFailure::HistoricalFill);
                                }
                                return Outcome::success();
                            },
                            pending_capacity, true,
                            [&](const std::optional<MarketTimestamp> run_ended_at,
                                const ReplayContext &replay) {
                                return state.finish_at_run_end<ExecutionReplayError>(
                                        run_ended_at, replay);
                            },
                            std::forward<decltype(start)>(start));
                });
    }

    /**
     * @brief Replays fills and commits order, trade cash, fees, and positions
     * atomically.
     * @param events Historical observations in availability order, or a
     *               `merge_replay_feeds()` result; historical fills are rejected.
     * @param policy Observation or arrival policy as documented for
     *               `replay_with_execution()`.
     * @param cash_model Caller-supplied instrument-aware trade cash calculation.
     * @param fee_model Fee model whose proposal commits only after ledger success.
     * @param ledger Owner-thread portfolio ledger with all required cash balances
     * opened.
     * @param strategy Called for selected events with read-only cash and positions.
     *                 Arrival fills from this callback are applied after it returns.
     *                 It may provide `subscriptions() const`, returning
     *                 `StrategySubscriptions`; absent that member, all public
     *                 events are selected. Optional `on_start` and `on_finish`
     *                 hooks accept a borrowed `StrategyLifecycleContext` and
     *                 return `void`. An optional
     *                 `required_input_capabilities() const` declaration is checked
     *                 against the feed contract before `on_start`.
     * @param pending_capacity Initial capacity reserved for generated replay
     * events.
     * @param quote_quality Handling for non-positive quotes and, when configured,
     * stale observations.
     * @param input_capabilities Feed-declared observation capabilities by
     * instrument. Strategy requirements are checked against this table before
     * lifecycle hooks or event delivery.
     * @param session_calendar Borrowed instrument session calendar used to resolve
     * DAY order expiry.
     * @param order_terms Optional point-in-time catalog used by the built-in tick
     * and quantity rules.
     * @param order_validation Policy that accepts or explicitly adjusts the request
     * before risk checks.
     * @param hard_risk_gate Optional hard gate evaluated synchronously before order
     * ID assignment. Risk rejection returns diagnostics without mutating submission state.
     * @param capital_policy Optional fill-time policy that accepts, rejects, or reduces
     * candidate executions before their accounting transaction commits.
     * @param order_eligibility Determines the order's venue-effective time from its
     * strategy decision time. The zero-latency model is the default.
     * @param report_delivery Selects report delay, optional ordered stream, route,
     * and profile attribution. The immediate policy is the default.
     * @return Success or the first replay, execution, order, or ledger failure.
     *
     * Fees effective at execution time commit atomically with trade cash and
     * position. Future-dated fees are scheduled at their effective times and
     * applied before strategy code receives each `FeePosting` event. A fee
     * dated before its fill is rejected. A failed fill transaction rolls back
     * its staged order and execution; a later fee failure leaves that fee
     * unapplied while earlier committed fills remain intact.
     * Quote quality is evaluated before matching, even when no order is
     * pending for the quote's instrument. Stale status is checked only when
     * `maximum_quote_age` is configured. Skipped quote events still reach
     * strategy code; strict failures stop before strategy delivery. A present
     * `on_start` runs after scheduler setup and before the first event. A
     * present `on_finish` runs only after successful replay, run-end processing,
     * and delivery of reports generated by that processing. Hooks are
     * command-free; their exceptions propagate, and `on_finish` is not called
     * after failure.
     * Subscriptions affect only calls to the strategy; execution, accounting,
     * and report-state updates continue for all events. The subscription value
     * is read once after `on_start` and before the first event callback.
     * An optional `required_input_capabilities()` declaration is evaluated before
     * `on_start`; a missing capability returns a typed diagnostic without reading
     * the feed or invoking strategy lifecycle hooks.
     */
    template <ReplayEventRange Events, typename Policy, typename CashModel,
              typename Model, typename Handler,
              typename ValidationPolicy = DefaultOrderValidationPolicy,
              typename HardRiskGateType = detail::NoHardRiskGate,
              typename ExecutionCapitalPolicyType = UnrestrictedExecutionCapitalPolicy,
              typename OrderEligibilityPolicyType = ZeroLatencyOrderEligibility,
              typename ReportDeliveryPolicyType = ImmediateReportDeliveryPolicy>
        requires ReplayExecutionPolicy<Policy> &&
                 OrderRequestValidationPolicy<ValidationPolicy> &&
                 ReplayHardRiskGate<HardRiskGateType> &&
                 OrderEligibilityPolicy<OrderEligibilityPolicyType> &&
                 ReportDeliveryPolicy<ReportDeliveryPolicyType> &&
                 CapitalExecutionPolicy<ExecutionCapitalPolicyType> &&
                 CashPostingModel<std::remove_reference_t<CashModel>> &&
                 FeeModel<std::remove_reference_t<Model>> &&
                 StrategyLifecycleHooks<Handler> &&
                 StrategySubscriptionDeclaration<Handler> &&
                 StrategyInputRequirementDeclaration<Handler> &&
                 StrategyEventHandler<Handler>
    [[nodiscard]] Result<void, AccountingReplayError> replay_with_accounting(
            Events &&events, Policy &&policy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // policy is borrowed for this run.
            CashModel &&cash_model,           // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // model is reused for every fill.
            Model &&fee_model,                // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // run-scoped models are borrowed and reused.
            PortfolioLedger &ledger,
            Handler &&strategy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                // strategy is invoked repeatedly as an lvalue.
            const std::size_t pending_capacity = 0,
            const QuoteQualityPolicy quote_quality = {},
            const ReplayInputCapabilities input_capabilities = {},
            const OrderSessionCalendar session_calendar = {},
            const InstrumentTermsCatalog *order_terms = nullptr,
            ValidationPolicy &&order_validation = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                  // validator is reused per order.
            {},
            const HardRiskGateType &hard_risk_gate = {},
            const ExecutionCapitalPolicyType &capital_policy = {},
            const OrderEligibilityPolicyType &order_eligibility = {},
            const ReportDeliveryPolicyType &report_delivery = {}) {
        if (quote_quality.maximum_quote_age &&
            quote_quality.maximum_quote_age->count() < 0) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        const detail::ReplayPolicyGuard policy_guard{policy};
        if (!policy_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard validation_guard{order_validation};
        if (!validation_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard capital_guard{capital_policy};
        if (!capital_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        detail::ExecutionReplayState state{&ledger, policy, input_capabilities,
                                           session_calendar, order_terms};
        state.set_order_eligibility_policy(order_eligibility);
        state.set_report_delivery_policy(report_delivery);
        state.set_order_validation(order_terms, order_validation);
        state.set_hard_risk_gate(hard_risk_gate);
        if constexpr (!std::same_as<ExecutionCapitalPolicyType,
                                    UnrestrictedExecutionCapitalPolicy>) {
            state.set_execution_capital_policy(capital_policy);
        }
        return detail::run_strategy_with_lifecycle<AccountingReplayError>(
                strategy, state, input_capabilities, [&](auto &&start, auto &callback) {
                    return detail::run_scheduled_replay<AccountingReplayError>(
                            std::forward<Events>(events),
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.prepare_accounted(
                                        event, policy, quote_quality, replay, cash_model,
                                        fee_model,
                                        [](const ReplayEvent &, const ReplayContext &) {
                                            return Result<void, AccountingReplayError>::success();
                                        });
                            },
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.notify_accounted(event, replay, policy,
                                                              callback, cash_model,
                                                              fee_model);
                            },
                            [](const ReplayEvent &historical) {
                                using Outcome = Result<void, AccountingReplayError>;
                                if (std::holds_alternative<Fill>(historical.payload())) {
                                    return Outcome::failure(
                                            ExecutionReplayFailure::HistoricalFill);
                                }
                                return Outcome::success();
                            },
                            pending_capacity, true,
                            [&](const std::optional<MarketTimestamp> run_ended_at,
                                const ReplayContext &replay) {
                                return state.finish_at_run_end<AccountingReplayError>(
                                        run_ended_at, replay);
                            },
                            std::forward<decltype(start)>(start));
                });
    }

    /**
     * @brief Replays fills and lifecycle transitions through one scheduler and
     * portfolio ledger.
     * @param events Historical observations and lifecycle handles in availability
     * order, or a `merge_replay_feeds()` result.
     * @param policy Selected execution policy for the run.
     * @param cash_model Computes exact cash movement for each fill.
     * @param fee_model Prepares fill fees and commits them with trade accounting.
     * @param lifecycle_model Prepares instrument lifecycle posting plans.
     * @param event_store Run-owned payload store referenced by lifecycle replay
     * events.
     * @param terms Point-in-time instrument terms catalog.
     * @param ledger Shared cash, position, trade, and lifecycle accounting state.
     * @param orders Working-order registry, including lifecycle order
     * cancellations.
     * @param observe Called when a lifecycle source announcement becomes visible.
     * @param strategy Called for selected events after fill accounting, fee events,
     *                 and lifecycle transitions. It may provide
     *                 `subscriptions() const`, returning `StrategySubscriptions`;
     *                 absent that member, all public events are selected. Optional
     *                 command-free `on_start` and `on_finish` hooks accept a
     *                 borrowed `StrategyLifecycleContext` and return `void`. An
     *                 optional `required_input_capabilities() const` declaration
     *                 is checked against `input_capabilities` before `on_start`.
     * @param pending_capacity Initial reservation for generated replay events.
     * @param quote_quality Quote validation and stale-observation policy.
     * @param input_capabilities Feed-declared observation capabilities by
     * instrument. Strategy requirements are checked against this table before
     * lifecycle hooks or event delivery.
     * @param session_calendar Borrowed instrument session calendar used to resolve
     * DAY order expiry.
     * @param order_validation Policy that accepts or explicitly adjusts the request
     * before risk checks.
     * @param hard_risk_gate Optional hard gate evaluated synchronously before order
     * ID assignment. Risk rejection returns diagnostics without mutating submission state.
     * @param order_eligibility Determines venue-effective time for orders submitted
     * by the strategy; zero latency remains the default.
     * @param report_delivery Selects report delay, optional ordered stream, route,
     * and profile attribution. The immediate policy is the default.
     * @param result_boundary Optional observer before and after each completed
     * effective-time group, used by result capture to sample exact boundaries.
     * @param order_snapshot Optional observer of the replay-owned order registry
     * after stateful replay traversal returns or throws, used to capture
     * accepted-order facts.
     * @param historical_input_observer Optional observer called before historical
     * event validation and after flushing the preceding group on rejection. It
     * can stop input outside a result run's interval and preserve failure time.
     * @param capital_policy Optional fill-time capital policy; the default is unrestricted.
     * @return Success or the first replay, execution, accounting, or lifecycle
     * failure.
     *
     * Lifecycle transitions share the execution replay clock. Early
     * announcements schedule their effective posting through that clock, and
     * the posting commits before the strategy callback sees its replay event.
     * A deliverable FX lifecycle event must reference a previously committed
     * fill in the same run.
     */
    template <ReplayEventRange Events, typename Policy, typename CashModel,
              typename FeeModelType, InstrumentLifecycleModel LifecycleModel,
              typename Observer, typename Handler,
              typename ValidationPolicy = DefaultOrderValidationPolicy,
              typename HardRiskGateType = detail::NoHardRiskGate,
              typename OrderEligibilityPolicyType = ZeroLatencyOrderEligibility,
              typename ReportDeliveryPolicyType = ImmediateReportDeliveryPolicy,
              typename Boundary = std::nullptr_t,
              typename OrderSnapshot = std::nullptr_t,
              typename HistoricalInputObserver = std::nullptr_t,
              typename ExecutionCapitalPolicyType = UnrestrictedExecutionCapitalPolicy>
        requires ReplayExecutionPolicy<Policy> &&
                 OrderRequestValidationPolicy<ValidationPolicy> &&
                 ReplayHardRiskGate<HardRiskGateType> &&
                 OrderEligibilityPolicy<OrderEligibilityPolicyType> &&
                 ReportDeliveryPolicy<ReportDeliveryPolicyType> &&
                 CapitalExecutionPolicy<ExecutionCapitalPolicyType> &&
                 CashPostingModel<std::remove_reference_t<CashModel>> &&
                 FeeModel<std::remove_reference_t<FeeModelType>> &&
                 std::invocable<Observer &, const InstrumentLifecycleEvent &> &&
                 (std::same_as<Boundary, std::nullptr_t> ||
                  requires(Boundary &boundary, const detail::ReplayTimeGroupPhase phase,
                           const MarketTimestamp effective_at) {
                      { boundary(phase, effective_at) } -> std::same_as<Result<void, AccountingReplayError>>;
                  }) &&
                 (std::same_as<OrderSnapshot, std::nullptr_t> ||
                  std::invocable<OrderSnapshot &, const OrderSubmissions &>) &&
                 (std::same_as<std::remove_cvref_t<HistoricalInputObserver>, std::nullptr_t> ||
                  requires(HistoricalInputObserver &observer, const ReplayEvent &event) {
                      { std::invoke(observer, event) } -> std::same_as<Result<void, AccountingReplayError>>;
                  }) &&
                 StrategyLifecycleHooks<Handler> &&
                 StrategySubscriptionDeclaration<Handler> &&
                 StrategyInputRequirementDeclaration<Handler> &&
                 StrategyEventHandler<Handler>
    [[nodiscard]] Result<void, AccountingReplayError>
    replay_with_accounting_and_instrument_lifecycle(
            Events &&events, Policy &&policy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // policy is borrowed for this run.
            CashModel &&cash_model,           // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // run-scoped models are borrowed and reused.
            FeeModelType &&fee_model,         // NOLINT(cppcoreguidelines-missing-std-forward):
                                              // model is reused for every fill.
            LifecycleModel
                    &lifecycle_model, // NOLINT(cppcoreguidelines-missing-std-forward): fee
                                      // model participates in each transaction.
            InstrumentLifecycleEventStore &event_store,
            const InstrumentTermsCatalog &terms, PortfolioLedger &ledger,
            OrderSubmissions &orders,
            Observer &&observe, // NOLINT(cppcoreguidelines-missing-std-forward):
                                // observer is borrowed across replay.
            Handler &&strategy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                // strategy is invoked repeatedly as an lvalue.
            const std::size_t pending_capacity = 0,
            const QuoteQualityPolicy quote_quality = {},
            const ReplayInputCapabilities input_capabilities = {},
            const OrderSessionCalendar session_calendar = {},
            ValidationPolicy &&order_validation = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                  // validator is reused per order.
            {},
            const HardRiskGateType &hard_risk_gate = {},
            const OrderEligibilityPolicyType &order_eligibility = {},
            const ReportDeliveryPolicyType &report_delivery = {},
            Boundary &&result_boundary = nullptr, // NOLINT(cppcoreguidelines-missing-std-forward): forwarded once to scheduled replay.
            OrderSnapshot &&order_snapshot =      // NOLINT(cppcoreguidelines-missing-std-forward):
                                                  // this observer is invoked more than once.
            nullptr,
            HistoricalInputObserver &&historical_input_observer = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                                  // observer is borrowed across input rows.
            nullptr,
            const ExecutionCapitalPolicyType &capital_policy = {}) {
        if (quote_quality.maximum_quote_age &&
            quote_quality.maximum_quote_age->count() < 0) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        const detail::ReplayPolicyGuard policy_guard{policy};
        if (!policy_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard validation_guard{order_validation};
        if (!validation_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard capital_guard{capital_policy};
        if (!capital_guard.acquired()) {
            return Result<void, AccountingReplayError>::failure(
                    ExecutionReplayFailure::PolicyInUse);
        }
        detail::ExecutionReplayState state{&ledger, policy, input_capabilities,
                                           session_calendar, &terms};
        state.set_order_eligibility_policy(order_eligibility);
        state.set_report_delivery_policy(report_delivery);
        state.set_order_validation(&terms, order_validation);
        state.set_hard_risk_gate(hard_risk_gate);
        if constexpr (!std::same_as<ExecutionCapitalPolicyType,
                                    UnrestrictedExecutionCapitalPolicy>) {
            state.set_execution_capital_policy(capital_policy);
        }
        auto replay_result = [&] {
            try {
                return detail::run_strategy_with_lifecycle<AccountingReplayError>(
                        strategy, state, input_capabilities, [&](auto &&start, auto &callback) {
                            return detail::run_scheduled_replay<AccountingReplayError>(
                                    std::forward<Events>(events),
                                    [&](const ReplayEvent &event, const ReplayContext &replay) {
                                        const auto apply_lifecycle =
                                                [&](const ReplayEvent &delivered,
                                                    const ReplayContext &context) {
                                                    using Outcome =
                                                            Result<void, AccountingReplayError>;
                                                    const auto *lifecycle =
                                                            std::get_if<LifecycleReplayEvent>(
                                                                    &delivered.payload());
                                                    if (!lifecycle) {
                                                        return Outcome::success();
                                                    }
                                                    const auto applied =
                                                            dispatch_instrument_lifecycle(
                                                                    *lifecycle, event_store, terms,
                                                                    lifecycle_model, ledger, orders,
                                                                    context, observe);
                                                    if (!applied) {
                                                        return Outcome::failure(
                                                                AccountingReplayError{
                                                                        std::move(applied).error()});
                                                    }
                                                    return Outcome::success();
                                                };
                                        return state.prepare_accounted(
                                                event, policy, quote_quality, replay, cash_model,
                                                fee_model, apply_lifecycle);
                                    },
                                    [&](const ReplayEvent &event, const ReplayContext &replay) {
                                        return state.notify_accounted(event, replay, policy,
                                                                      callback, cash_model,
                                                                      fee_model);
                                    },
                                    [](const ReplayEvent &historical) {
                                        using Outcome = Result<void, AccountingReplayError>;
                                        if (std::holds_alternative<Fill>(historical.payload())) {
                                            return Outcome::failure(
                                                    ExecutionReplayFailure::HistoricalFill);
                                        }
                                        return Outcome::success();
                                    },
                                    pending_capacity, true,
                                    [&](const std::optional<MarketTimestamp> run_ended_at,
                                        const ReplayContext &replay) {
                                        return state.finish_at_run_end<AccountingReplayError>(
                                                run_ended_at, replay);
                                    },
                                    std::forward<decltype(start)>(start),
                                    std::forward<Boundary>(result_boundary),
                                    historical_input_observer);
                        });
            } catch (...) {
                if constexpr (!std::same_as<OrderSnapshot, std::nullptr_t>) {
                    std::invoke(order_snapshot, state.order_submissions());
                }
                throw;
            }
        }();
        if constexpr (!std::same_as<OrderSnapshot, std::nullptr_t>) {
            std::invoke(order_snapshot, state.order_submissions());
        }
        return replay_result;
    }

    /// Canonical account result plus an optional typed accounting-replay failure.
    struct AccountingReplayCaptureOutcome {
        RunResult<> result;                                  ///< Completed or aborted run with retained account and valuation facts.
        std::optional<AccountingReplayError> replay_failure; ///< Present when replay returned a typed failure.
    };

    namespace detail {

        struct StrategyResultCaptureAbort {
            RunFailure failure;
        };

        template <typename Strategy, typename Capture>
        class ResultCapturingStrategy {
        public:
            ResultCapturingStrategy(Strategy &strategy, Capture &capture,
                                    const MarketTimestamp run_start) noexcept
                : strategy_{strategy}, capture_{capture}, run_start_{run_start} {
                if constexpr (requires(Strategy &candidate,
                                       const StrategyLifecycleContext &context) {
                                  { candidate.on_finish(context) } -> std::same_as<void>;
                              }) {
                    capture_.get().mark_finish_hook_not_run();
                }
            }

            void operator()(const ReplayEvent &event,
                            const ExecutionReplayContext &context) {
                try {
                    std::invoke(strategy_, event, context);
                } catch (const std::exception &) {
                    throw StrategyResultCaptureAbort{RunFailure{
                            .event_index = context.metadata().processing_sequence,
                            .effective_at = event.available_at(),
                            .callback = "strategy event callback",
                            .diagnostic = "strategy event callback threw"}};
                } catch (...) {
                    throw StrategyResultCaptureAbort{RunFailure{
                            .event_index = context.metadata().processing_sequence,
                            .effective_at = event.available_at(),
                            .callback = "strategy event callback",
                            .diagnostic = "strategy event callback threw a non-standard exception"}};
                }
            }

            void on_start(const StrategyLifecycleContext &context) {
                if constexpr (requires(Strategy &candidate,
                                       const StrategyLifecycleContext &hook_context) {
                                  { candidate.on_start(hook_context) } -> std::same_as<void>;
                              }) {
                    try {
                        strategy_.get().on_start(context);
                    } catch (const std::exception &) {
                        throw StrategyResultCaptureAbort{RunFailure{
                                .event_index = 0,
                                .effective_at = run_start_,
                                .callback = "strategy on_start",
                                .diagnostic = "strategy on_start threw"}};
                    } catch (...) {
                        throw StrategyResultCaptureAbort{RunFailure{
                                .event_index = 0,
                                .effective_at = run_start_,
                                .callback = "strategy on_start",
                                .diagnostic = "strategy on_start threw a non-standard exception"}};
                    }
                }
            }

            [[nodiscard]] StrategySubscriptions subscriptions() const {
                if constexpr (requires(const Strategy &candidate) {
                                  { candidate.subscriptions() } ->
                                          std::same_as<StrategySubscriptions>;
                              }) {
                    return std::as_const(strategy_.get()).subscriptions();
                } else {
                    return StrategySubscriptions::all();
                }
            }

            [[nodiscard]] StrategyInputRequirements required_input_capabilities() const {
                if constexpr (requires(const Strategy &candidate) {
                                  { candidate.required_input_capabilities() } ->
                                          std::same_as<StrategyInputRequirements>;
                              }) {
                    return std::as_const(strategy_.get()).required_input_capabilities();
                } else {
                    return StrategyInputRequirements::none();
                }
            }

            void on_finish(const StrategyLifecycleContext &context) noexcept {
                if constexpr (requires(Strategy &candidate,
                                       const StrategyLifecycleContext &hook_context) {
                                  { candidate.on_finish(hook_context) } -> std::same_as<void>;
                              }) {
                    try {
                        strategy_.get().on_finish(context);
                        capture_.get().record_finish_hook_success();
                    } catch (const std::exception &) {
                        capture_.get().record_finish_hook_failure(
                                FinishHookIssue::StandardException);
                    } catch (...) {
                        capture_.get().record_finish_hook_failure(
                                FinishHookIssue::NonStandardException);
                    }
                }
            }

        private:
            std::reference_wrapper<Strategy> strategy_;
            std::reference_wrapper<Capture> capture_;
            MarketTimestamp run_start_;
        };

    } // namespace detail

    /** @brief Runs accounting replay and captures the canonical portfolio result.
     * @tparam Events Ordered historical replay range.
     * @tparam Schedule Named observation cadence selected for the run.
     * @tparam ValuationProvider Read-only source of marks, conversions, and equity components.
     * @tparam Sink Optional finalized-result sink; sink failures are independent of replay.
     * @param events Historical market, lifecycle, cash-transfer, and report events.
     * @param policy Selected execution policy.
     * @param cash_model Trade cash calculation model.
     * @param fee_model Fill and lifecycle fee model.
     * @param lifecycle_model Instrument-specific settlement model.
     * @param event_store Storage referenced by lifecycle replay events.
     * @param terms Point-in-time instrument terms catalog.
     * @param ledger Owner-thread cash, positions, and committed accounting history.
     * @param orders Accepted and terminal order history.
     * @param observe Lifecycle announcement observer.
     * @param strategy User strategy, including its optional lifecycle hooks.
     * @param metadata Stable run identity and simulation interval.
     * @param schedule Owned observation schedule whose descriptor matches metadata.
     * @param valuation_provider Caller-selected mark and conversion policy.
     * @param pending_capacity Initial reservation for generated replay events.
     * @param quote_quality Quote validation and stale-observation policy.
     * @param input_capabilities Feed-declared observation capabilities.
     * @param session_calendar Borrowed calendar used for DAY order expiry.
     * @param order_validation Request validation policy.
     * @param hard_risk_gate Synchronous pre-admission risk gate.
     * @param order_eligibility Order-path latency policy.
     * @param report_delivery Report visibility policy.
     * @param sink Optional sink receiving the finalized immutable result.
     * @param capital_policy Optional caller-defined execution-capital decision policy.
     * @return Completed or aborted account result, or a capture setup failure.
     *
     * Account and committed facts are snapshotted at the opening and after the
     * run-end hook. Observation boundaries bracket complete effective-time
     * groups. A finish-hook exception is recorded as a typed hook outcome and
     * does not change simulation completion. A sink failure does not change
     * replay or the retained in-memory result.
     */
    template <ReplayEventRange Events, typename Policy, typename CashModel,
              typename FeeModelType, InstrumentLifecycleModel LifecycleModel,
              typename Observer, typename Strategy, EquityObservationSchedule Schedule,
              typename ValuationProvider, typename ValidationPolicy = DefaultOrderValidationPolicy,
              typename HardRiskGateType = detail::NoHardRiskGate,
              typename OrderEligibilityPolicyType = ZeroLatencyOrderEligibility,
              typename ReportDeliveryPolicyType = ImmediateReportDeliveryPolicy,
              typename Sink = NoRunResultSink,
              typename ExecutionCapitalPolicyType = UnrestrictedExecutionCapitalPolicy>
        requires ReplayExecutionPolicy<Policy> &&
                 OrderRequestValidationPolicy<ValidationPolicy> &&
                 ReplayHardRiskGate<HardRiskGateType> &&
                 OrderEligibilityPolicy<OrderEligibilityPolicyType> &&
                 ReportDeliveryPolicy<ReportDeliveryPolicyType> &&
                 CapitalExecutionPolicy<ExecutionCapitalPolicyType> &&
                 CashPostingModel<std::remove_reference_t<CashModel>> &&
                 FeeModel<std::remove_reference_t<FeeModelType>> &&
                 InstrumentLifecycleModel<LifecycleModel> &&
                 std::invocable<Observer &, const InstrumentLifecycleEvent &> &&
                 StrategyLifecycleHooks<Strategy> &&
                 StrategySubscriptionDeclaration<Strategy> &&
                 StrategyInputRequirementDeclaration<Strategy> &&
                 StrategyEventHandler<Strategy> &&
                 EquityObservationSchedule<Schedule> &&
                 EquityObservationProvider<ValuationProvider> &&
                 std::move_constructible<ValuationProvider> &&
                 (std::same_as<Sink, NoRunResultSink> || RunResultSink<Sink>)
    [[nodiscard]] Result<AccountingReplayCaptureOutcome, RunResultCaptureError>
    replay_with_accounting_and_instrument_lifecycle_capture(
            Events &&events, Policy &&policy, CashModel &&cash_model,
            FeeModelType &&fee_model, LifecycleModel &lifecycle_model,
            InstrumentLifecycleEventStore &event_store, const InstrumentTermsCatalog &terms,
            PortfolioLedger &ledger, OrderSubmissions &orders,
            Observer &&observe,  // NOLINT(cppcoreguidelines-missing-std-forward):
                                 // observer is borrowed by the run-scoped pipeline.
            Strategy &&strategy, // NOLINT(cppcoreguidelines-missing-std-forward):
                                 // strategy is retained by reference in the capture wrapper.
            RunMetadata metadata, Schedule schedule,
            ValuationProvider valuation_provider, const std::size_t pending_capacity = 0,
            const QuoteQualityPolicy quote_quality = {},
            const ReplayInputCapabilities input_capabilities = {},
            const OrderSessionCalendar session_calendar = {},
            ValidationPolicy &&order_validation = {},
            const HardRiskGateType &hard_risk_gate = {},
            const OrderEligibilityPolicyType &order_eligibility = {},
            const ReportDeliveryPolicyType &report_delivery = {}, Sink sink = {},
            const ExecutionCapitalPolicyType &capital_policy = {}) {
        using Provider = PortfolioRunResultProvider<ValuationProvider>;
        using Capture = RunResultCapture<Schedule, Provider>;
        using Outcome = Result<AccountingReplayCaptureOutcome, RunResultCaptureError>;

        const auto run_start = metadata.simulation_start;
        const auto run_end = metadata.simulation_end;
        std::vector<RunOrderRecord> replay_order_records;
        bool replay_orders_captured = false;
        auto provider = Provider{ledger, orders, std::move(valuation_provider), false, &terms};
        auto created = Capture::create(std::move(metadata), std::move(schedule),
                                       std::move(provider));
        if (!created) {
            return Outcome::failure(created.error());
        }
        auto capture = std::move(created).value();
        using StrategyValue = std::remove_reference_t<Strategy>;
        detail::ResultCapturingStrategy<StrategyValue, Capture> captured_strategy{
                strategy, capture, run_start};

        auto effective_at = run_start;
        const auto boundary = [&](const detail::ReplayTimeGroupPhase phase,
                                  const MarketTimestamp group_time) {
            using ReplayOutcome = Result<void, AccountingReplayError>;
            effective_at = group_time;
            if (phase == detail::ReplayTimeGroupPhase::Before && group_time > run_end) {
                return ReplayOutcome::failure(ReplayScheduleError::OutsideRunInterval);
            }
            const auto advanced = phase == detail::ReplayTimeGroupPhase::Before
                                          ? capture.before_effective_time(group_time)
                                          : capture.after_effective_time(group_time);
            if (!advanced) {
                capture.stop_after_capture_error(advanced.error(), group_time);
            }
            return ReplayOutcome::success();
        };
        const auto historical_input = [&](const ReplayEvent &event) {
            using ReplayOutcome = Result<void, AccountingReplayError>;
            effective_at = event.available_at();
            if (event.available_at() > run_end) {
                return ReplayOutcome::failure(ReplayScheduleError::OutsideRunInterval);
            }
            return ReplayOutcome::success();
        };

        std::optional<AccountingReplayError> replay_failure;
        std::optional<RunFailure> callback_failure;
        const auto capture_replay_orders = [&replay_order_records, &replay_orders_captured, &terms](
                                                   const OrderSubmissions &replay_orders) {
            replay_orders_captured = true;
            replay_order_records.clear();
            replay_orders.visit_orders_with_acceptance(
                    [&replay_order_records, &terms](const OrderSubmissionId &submission_id,
                                                    const WorkingOrder &order,
                                                    const std::optional<MarketTimestamp> &accepted_at) {
                        std::optional<PriceScale> price_scale;
                        std::optional<std::uint8_t> quantity_scale;
                        if (accepted_at) {
                            const auto selected = terms.find(order.request().instrument_id(),
                                                             *accepted_at, *accepted_at);
                            if (selected) {
                                price_scale = selected.value()->terms.price_scale;
                                quantity_scale = selected.value()->terms.quantity_decimal_places;
                            }
                        }
                        replay_order_records.push_back(RunOrderRecord{
                                .submission_id = submission_id, .order = order, .price_scale = price_scale, .quantity_decimal_places = quantity_scale});
                    });
        };
        try {
            auto replayed = replay_with_accounting_and_instrument_lifecycle(
                    std::forward<Events>(events), std::forward<Policy>(policy),
                    std::forward<CashModel>(cash_model), std::forward<FeeModelType>(fee_model),
                    lifecycle_model, event_store, terms, ledger, orders, observe,
                    captured_strategy, pending_capacity, quote_quality, input_capabilities,
                    session_calendar, std::forward<ValidationPolicy>(order_validation),
                    hard_risk_gate, order_eligibility,
                    report_delivery, boundary, capture_replay_orders, historical_input,
                    capital_policy);
            if (!replayed) {
                replay_failure.emplace(std::move(replayed).error());
            }
        } catch (const detail::StrategyResultCaptureAbort &abort) {
            callback_failure = abort.failure;
        } catch (const std::bad_alloc &) {
            throw;
        } catch (const std::length_error &) {
            throw;
        } catch (const std::exception &) {
            callback_failure = RunFailure{
                    .event_index = 0,
                    .effective_at = effective_at,
                    .callback = "replay processing",
                    .diagnostic = "replay processing threw"};
        } catch (...) {
            callback_failure = RunFailure{
                    .event_index = 0,
                    .effective_at = effective_at,
                    .callback = "replay processing",
                    .diagnostic = "replay processing threw a non-standard exception"};
        }

        if (callback_failure || replay_failure) {
            const auto failure = callback_failure.value_or(RunFailure{
                    .event_index = 0,
                    .effective_at = effective_at,
                    .callback = "accounting replay",
                    .diagnostic = "accounting replay returned a typed failure"});
            const auto snapshot_at = failure.effective_at > run_end
                                             ? run_end
                                             : failure.effective_at;
            auto aborted = capture.abort(failure, snapshot_at);
            if (!aborted) {
                capture.stop_after_capture_error(aborted.error(), failure.effective_at);
                aborted = capture.abort(failure, snapshot_at);
            }
            if (!aborted) {
                return Outcome::failure(aborted.error());
            }
        } else if (const auto finished = capture.finish(); !finished) {
            capture.stop_after_capture_error(finished.error(), effective_at);
            if (const auto finalized = capture.finish(); !finalized) {
                return Outcome::failure(finalized.error());
            }
        }

        auto released = std::move(capture).release();
        if (!released) {
            return Outcome::failure(released.error());
        }
        auto result = std::move(released).value();
        if (replay_orders_captured) {
            result.committed_facts.orders = std::move(replay_order_records);
        }
        deliver_run_result(result, sink);
        return Outcome::success(AccountingReplayCaptureOutcome{
                .result = std::move(result), .replay_failure = std::move(replay_failure)});
    }

} // namespace orvyquant

#endif
