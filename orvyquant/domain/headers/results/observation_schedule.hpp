#ifndef ORVYQUANT_DOMAIN_OBSERVATION_SCHEDULE_HPP
#define ORVYQUANT_DOMAIN_OBSERVATION_SCHEDULE_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <chrono>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /// Explicit inclusive interval in which a result may record observations.
    struct ObservationRunInterval {
        MarketTimestamp start; ///< First permitted observation time.
        MarketTimestamp end;   ///< Final observation time.

        /// Returns whether its first timestamp does not follow its last.
        [[nodiscard]] constexpr bool is_valid() const noexcept { return start <= end; }
    };

    /// Built-in, named schedule that records only the run-end observation.
    class FinalOnlyObservationSchedule {
    public:
        // clang-format off
        /// Returns stable schedule provenance for result metadata.
        [[nodiscard]] static ResultComponentDescriptor descriptor() {
            return {.name = "orvyquant.final-only", .version = "1", .configuration = "run-end"};
        }

        /// Reports that no event-time observations are requested.
        [[nodiscard]] static constexpr bool includes_effective_event_times() noexcept { return false; }

        /// Returns the run-end checkpoint once; capture adapters deduplicate it with finalization.
        [[nodiscard]] static constexpr std::optional<MarketTimestamp> next_checkpoint(
                const std::optional<MarketTimestamp> previous,
                const ObservationRunInterval interval) noexcept {
            return !previous && interval.is_valid() ? std::optional{interval.end} : std::nullopt;
        }
        // clang-format on
    };

    /// Built-in schedule that samples each distinct replay event time and run end.
    class EveryEffectiveTimestampObservationSchedule {
    public:
        // clang-format off
        /// Returns stable schedule provenance for result metadata.
        [[nodiscard]] static ResultComponentDescriptor descriptor() {
            return {.name = "orvyquant.every-effective-timestamp", .version = "1", .configuration = "distinct replay times plus run-end"};
        }

        /// Reports that each closed effective-time group is an observation point.
        [[nodiscard]] static constexpr bool includes_effective_event_times() noexcept { return true; }

        /// Has no synthetic checkpoints; the capture adapter adds the run-end checkpoint.
        [[nodiscard]] static constexpr std::optional<MarketTimestamp> next_checkpoint(
                const std::optional<MarketTimestamp> previous,
                const ObservationRunInterval interval) noexcept {
            static_cast<void>(previous);
            static_cast<void>(interval);
            return std::nullopt;
        }
        // clang-format on
    };

    /// Fixed-duration checkpoints from an explicit Unix-time anchor, with run end added separately.
    class IntervalObservationSchedule {
    public:
        /// Creates a positive interval and explicit Unix-time anchor; invalid intervals are rejected.
        // clang-format off
        [[nodiscard]] static std::optional<IntervalObservationSchedule> from_interval(
                const std::chrono::nanoseconds interval, const MarketTimestamp anchor) {
            if (interval.count() <= 0) {
                return std::nullopt;
            }
            return IntervalObservationSchedule{interval, anchor};
        }
        // clang-format on

        /// Returns stable provenance including the exact nanosecond cadence and anchor.
        [[nodiscard]] ResultComponentDescriptor descriptor() const {
            return {.name = "orvyquant.interval", .version = "1", .configuration = "anchor-ns=" + std::to_string(anchor_.time_since_epoch().count()) + ";interval-ns=" + std::to_string(interval_.count())};
        }

        /// Reports that only configured interval and run-end checkpoints are requested.
        [[nodiscard]] static constexpr bool includes_effective_event_times() noexcept { return false; }

        /** @brief Returns the next anchored checkpoint, empty when none remains.
         * @param previous Last emitted checkpoint, or empty before the first.
         * @param interval Inclusive run bounds. */
        [[nodiscard]] constexpr std::optional<MarketTimestamp> next_checkpoint(
                const std::optional<MarketTimestamp> previous,
                const ObservationRunInterval interval) const noexcept {
            if (!interval.is_valid() || (previous && *previous >= interval.end)) {
                return std::nullopt;
            }
            auto lower = interval.start;
            if (previous && *previous >= interval.start) {
                const auto previous_count = previous->time_since_epoch().count();
                lower = MarketTimestamp{std::chrono::nanoseconds{previous_count + 1}};
            }
            return checkpoint_at_or_after(CheckpointBounds{.lower = lower, .end = interval.end});
        }

    private:
        explicit IntervalObservationSchedule(const std::chrono::nanoseconds interval,
                                             const MarketTimestamp anchor) noexcept
            : interval_{interval}, anchor_{anchor} {}

        struct CheckpointBounds {
            MarketTimestamp lower;
            MarketTimestamp end;
        };

        struct NonnegativeAddition {
            std::int64_t base;
            std::uint64_t offset;
        };

        [[nodiscard]] constexpr std::optional<MarketTimestamp> checkpoint_at_or_after(
                const CheckpointBounds bounds) const noexcept {
            const auto anchor_count = anchor_.time_since_epoch().count();
            const auto lower_count = bounds.lower.time_since_epoch().count();
            const auto step = static_cast<std::uint64_t>(interval_.count());
            std::uint64_t steps = 0;
            if (anchor_count < lower_count) {
                const auto distance = static_cast<std::uint64_t>(lower_count) - static_cast<std::uint64_t>(anchor_count);
                steps = (distance / step) + (distance % step == 0 ? 0 : 1);
            }
            if (steps > std::numeric_limits<std::uint64_t>::max() / step) {
                return std::nullopt;
            }
            const auto candidate = add_nonnegative(
                    NonnegativeAddition{.base = anchor_count, .offset = steps * step});
            if (!candidate) {
                return std::nullopt;
            }
            const MarketTimestamp next{std::chrono::nanoseconds{*candidate}};
            return next <= bounds.end ? std::optional{next} : std::nullopt;
        }

        // clang-format off
        [[nodiscard]] static std::optional<std::int64_t> add_nonnegative(
                const NonnegativeAddition addition) noexcept {
            const auto base = addition.base;
            const auto offset = addition.offset;
            if (base >= 0) {
                const auto positive_base = static_cast<std::uint64_t>(base);
                if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - positive_base) {
                    return std::nullopt;
                }
                return static_cast<std::int64_t>(positive_base + offset);
            }
            const auto magnitude = static_cast<std::uint64_t>(-(base + 1)) + 1;
            if (offset < magnitude) {
                const auto negative_magnitude = magnitude - offset;
                if (negative_magnitude == (std::uint64_t{1} << 63U)) {
                    return std::numeric_limits<std::int64_t>::min();
                }
                return -static_cast<std::int64_t>(negative_magnitude);
            }
            const auto positive = offset - magnitude;
            return positive <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                           ? std::optional{static_cast<std::int64_t>(positive)}
                           : std::nullopt;
        }
        // clang-format on

        std::chrono::nanoseconds interval_;
        MarketTimestamp anchor_;
    };

    /** @brief Compile-time contract for built-in or custom observation schedules.
     * @tparam Schedule Schedule object reused for the run.
     * Checkpoints must increase within the run interval; capture validates each
     * timestamp, waits for same-time work to finish, and always adds run end. */
    template <typename Schedule>
    concept EquityObservationSchedule =
            !std::is_reference_v<Schedule> &&
            requires(const Schedule &schedule,
                     const std::optional<MarketTimestamp> previous,
                     const ObservationRunInterval interval) {
                { schedule.descriptor() } -> std::same_as<ResultComponentDescriptor>;
                { schedule.includes_effective_event_times() } -> std::same_as<bool>;
                { schedule.next_checkpoint(previous, interval) }
                  -> std::same_as<std::optional<MarketTimestamp>>;
            };

    static_assert(EquityObservationSchedule<FinalOnlyObservationSchedule>);
    static_assert(EquityObservationSchedule<EveryEffectiveTimestampObservationSchedule>);
    static_assert(EquityObservationSchedule<IntervalObservationSchedule>);

    /// Failures from invalid run bounds or a malformed caller-defined schedule.
    enum class ObservationScheduleError : std::uint8_t {
        EffectiveTimeOutsideRun, ///< An event-time boundary lies outside the configured run.
        EffectiveTimeOutOfOrder, ///< An event-time boundary precedes a previously closed boundary.
        BoundaryAlreadyOpen,     ///< A new boundary was started before the previous one closed.
        BoundaryNotOpen,         ///< A boundary was closed without first being started.
        BoundaryMismatch,        ///< The close timestamp differs from the opened timestamp.
        NonIncreasingCheckpoint, ///< A schedule repeated or moved its synthetic checkpoint backward.
        CheckpointOutsideRun,    ///< A schedule returned a checkpoint outside the configured interval.
        RunAlreadyFinished,      ///< The caller attempted to process after the final checkpoint.
    };

    /** @brief Enforces ordered checkpoints around complete replay time groups.
     * @tparam Schedule Built-in or user-defined observation schedule.
     * Call `before_effective_time`, deliver the whole timestamp group, then call
     * `after_effective_time`. `finish` emits remaining points and run end once.
     * The cursor owns its schedule value. */
    template <EquityObservationSchedule Schedule>
    class ObservationScheduleCursor {
    public:
        /// Stops future checkpoint delivery after a capture callback fails.
        void cancel() noexcept {
            finished_ = true;
            open_boundary_.reset();
        }

        /// Creates a cursor only for a non-reversed explicit run interval.
        // clang-format off
        [[nodiscard]] static std::optional<ObservationScheduleCursor> create(
                Schedule schedule, const ObservationRunInterval interval) {
            if (!interval.is_valid()) {
                return std::nullopt;
            }
            return ObservationScheduleCursor{std::move(schedule), interval};
        }
        // clang-format on

        /** @brief Emits synthetic checkpoints before the next complete time group.
         * @tparam Callback Nonthrowing or throwing callback receiving each checkpoint.
         * @param effective_at Time of the next replay group.
         * @param callback Receives checkpoints in timestamp order.
         * @return Schedule error, or success after opening the group boundary. */
        template <typename Callback>
            requires std::invocable<Callback &, MarketTimestamp> &&
                     std::same_as<std::invoke_result_t<Callback &, MarketTimestamp>, void>
        [[nodiscard]] Result<void, ObservationScheduleError> before_effective_time(
                const MarketTimestamp effective_at, Callback callback) {
            using Outcome = Result<void, ObservationScheduleError>;
            if (finished_) {
                return failure(ObservationScheduleError::RunAlreadyFinished);
            }
            if (open_boundary_) {
                return failure(ObservationScheduleError::BoundaryAlreadyOpen);
            }
            if (effective_at < interval_.start || effective_at > interval_.end) {
                return failure(ObservationScheduleError::EffectiveTimeOutsideRun);
            }
            if (last_effective_time_ && effective_at < *last_effective_time_) {
                return failure(ObservationScheduleError::EffectiveTimeOutOfOrder);
            }
            while (true) {
                const auto next = next_synthetic_checkpoint();
                if (!next) {
                    break;
                }
                if (*next < interval_.start || *next > interval_.end) {
                    return failure(ObservationScheduleError::CheckpointOutsideRun);
                }
                if (last_scheduled_checkpoint_ && *next <= *last_scheduled_checkpoint_) {
                    return failure(ObservationScheduleError::NonIncreasingCheckpoint);
                }
                if (*next >= effective_at) {
                    break;
                }
                if (last_observation_ && *next < *last_observation_) {
                    return failure(ObservationScheduleError::NonIncreasingCheckpoint);
                }
                if (!last_observation_ || *last_observation_ != *next) {
                    std::invoke(callback, *next);
                    last_observation_ = *next;
                }
                last_scheduled_checkpoint_ = *next;
            }
            if (!finished_) {
                open_boundary_ = effective_at;
            }
            return Outcome::success();
        }

        /** @brief Closes a delivered time group and emits its selected sample.
         * @tparam Callback Nonthrowing or throwing callback receiving each checkpoint.
         * @param effective_at Time of the completed replay group.
         * @param callback Receives a selected checkpoint after all group work.
         * @return Schedule error, or success after closing the boundary. */
        template <typename Callback>
            requires std::invocable<Callback &, MarketTimestamp> &&
                     std::same_as<std::invoke_result_t<Callback &, MarketTimestamp>, void>
        [[nodiscard]] Result<void, ObservationScheduleError> after_effective_time(
                const MarketTimestamp effective_at, Callback callback) {
            using Outcome = Result<void, ObservationScheduleError>;
            if (!open_boundary_) {
                return failure(ObservationScheduleError::BoundaryNotOpen);
            }
            if (*open_boundary_ != effective_at) {
                return failure(ObservationScheduleError::BoundaryMismatch);
            }
            const auto next = next_synthetic_checkpoint();
            if (next && *next < effective_at) {
                return failure(ObservationScheduleError::NonIncreasingCheckpoint);
            }
            if (next && *next == effective_at) {
                if (!last_observation_ || *last_observation_ != effective_at) {
                    std::invoke(callback, effective_at);
                    last_observation_ = effective_at;
                }
                last_scheduled_checkpoint_ = effective_at;
            }
            if (schedule_.includes_effective_event_times() &&
                (!last_observation_ || *last_observation_ != effective_at)) {
                std::invoke(callback, effective_at);
                last_observation_ = effective_at;
            }
            last_effective_time_ = effective_at;
            open_boundary_.reset();
            return Outcome::success();
        }

        /** @brief Emits remaining synthetic samples and run end once.
         * @tparam Callback Nonthrowing or throwing callback receiving each checkpoint.
         * @param callback Receives checkpoints in timestamp order.
         * @return Schedule error, or success after finalization. */
        template <typename Callback>
            requires std::invocable<Callback &, MarketTimestamp> &&
                     std::same_as<std::invoke_result_t<Callback &, MarketTimestamp>, void>
        [[nodiscard]] Result<void, ObservationScheduleError> finish(Callback callback) {
            using Outcome = Result<void, ObservationScheduleError>;
            if (finished_) {
                return failure(ObservationScheduleError::RunAlreadyFinished);
            }
            if (open_boundary_) {
                return failure(ObservationScheduleError::BoundaryAlreadyOpen);
            }
            while (true) {
                const auto next = next_synthetic_checkpoint();
                if (!next) {
                    break;
                }
                if (*next < interval_.start || *next > interval_.end) {
                    return failure(ObservationScheduleError::CheckpointOutsideRun);
                }
                if (last_scheduled_checkpoint_ && *next <= *last_scheduled_checkpoint_) {
                    return failure(ObservationScheduleError::NonIncreasingCheckpoint);
                }
                if (last_observation_ && *next < *last_observation_) {
                    return failure(ObservationScheduleError::NonIncreasingCheckpoint);
                }
                if (!last_observation_ || *last_observation_ != *next) {
                    std::invoke(callback, *next);
                    last_observation_ = *next;
                }
                last_scheduled_checkpoint_ = *next;
            }
            if (!finished_ && (!last_observation_ || *last_observation_ != interval_.end)) {
                std::invoke(callback, interval_.end);
                last_observation_ = interval_.end;
            }
            finished_ = true;
            return Outcome::success();
        }

    private:
        [[nodiscard]] static Result<void, ObservationScheduleError> failure(
                const ObservationScheduleError error) {
            return Result<void, ObservationScheduleError>::failure(error);
        }

        ObservationScheduleCursor(Schedule schedule, const ObservationRunInterval interval)
            : schedule_{std::move(schedule)}, interval_{interval} {}

        [[nodiscard]] std::optional<MarketTimestamp> next_synthetic_checkpoint() const {
            if (finished_) {
                return std::nullopt;
            }
            return schedule_.next_checkpoint(last_scheduled_checkpoint_, interval_);
        }

        Schedule schedule_;
        ObservationRunInterval interval_;
        std::optional<MarketTimestamp> open_boundary_;
        std::optional<MarketTimestamp> last_effective_time_;
        std::optional<MarketTimestamp> last_scheduled_checkpoint_;
        std::optional<MarketTimestamp> last_observation_;
        bool finished_{};
    };

} // namespace orvyquant

#endif
