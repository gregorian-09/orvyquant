#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_CAPTURE_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_CAPTURE_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/results/observation_schedule.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <concepts>
#include <cstdint>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace orvyquant {

    /// Supplies one immutable valuation snapshot at a selected replay time.
    template <typename Provider>
    concept EquityObservationProvider =
            !std::is_reference_v<Provider> &&
            requires(const Provider &provider, const MarketTimestamp effective_at) {
                { provider.observe(effective_at) } -> std::same_as<EquityObservation>;
            };

    /// Failures while constructing or completing an in-memory run result.
    enum class RunResultCaptureFailure : std::uint8_t {
        InvalidMetadata,    ///< Required run identity or interval metadata is invalid.
        ScheduleMismatch,   ///< Metadata does not identify the supplied schedule.
        InvalidObservation, ///< The provider returned a different time or inconsistent evidence.
        NotFinalized,       ///< The caller requested the result before its run-end checkpoint.
        AlreadyReleased,    ///< The completed or aborted result was already transferred.
    };

    /// Schedule or capture failure returned by the in-memory result recorder.
    using RunResultCaptureError =
            std::variant<RunResultCaptureFailure, ObservationScheduleError>;

    /** @brief Builds one canonical in-memory result from scheduled snapshots.
     * @tparam Schedule Observation cadence selected for this run.
     * @tparam Provider Read-only snapshot producer supplied by the caller.
     * Provider results must match their checkpoint and pass validation. This
     * type owns its schedule and provider; provider exceptions propagate. */
    template <EquityObservationSchedule Schedule, EquityObservationProvider Provider>
        requires std::move_constructible<Schedule> && std::move_constructible<Provider>
    class RunResultCapture {
    public:
        /** @brief Creates a recorder when metadata matches the selected schedule.
         * @param metadata Complete run identity and explicit observation interval.
         * @param schedule Schedule selected for the run.
         * @param provider Read-only source of valuation observations.
         * @return Recorder, or a metadata/schedule diagnostic. */
        // clang-format off
        [[nodiscard]] static Result<RunResultCapture, RunResultCaptureError> create(
                RunMetadata metadata, Schedule schedule, Provider provider) {
            // clang-format on
            using Outcome = Result<RunResultCapture, RunResultCaptureError>;
            if (!metadata.is_valid()) {
                return Outcome::failure(RunResultCaptureFailure::InvalidMetadata);
            }
            const auto descriptor = schedule.descriptor();
            if (metadata.observation_schedule.name != descriptor.name ||
                metadata.observation_schedule.version != descriptor.version ||
                metadata.observation_schedule.configuration != descriptor.configuration) {
                return Outcome::failure(RunResultCaptureFailure::ScheduleMismatch);
            }
            auto cursor = ObservationScheduleCursor<Schedule>::create(
                    std::move(schedule),
                    ObservationRunInterval{.start = metadata.simulation_start,
                                           .end = metadata.simulation_end});
            if (!cursor) {
                return Outcome::failure(RunResultCaptureFailure::InvalidMetadata);
            }
            return Outcome::success(
                    RunResultCapture{std::move(metadata), std::move(*cursor), std::move(provider)});
        }

        RunResultCapture(const RunResultCapture &) = delete;
        RunResultCapture &operator=(const RunResultCapture &) = delete;
        RunResultCapture(RunResultCapture &&) = default;
        RunResultCapture &operator=(RunResultCapture &&) = default;
        ~RunResultCapture() = default;

        /** @brief Captures synthetic points before an effective-time group.
         * @param effective_at Time of the next complete replay group.
         * @return Success or a schedule/provider observation error. */
        [[nodiscard]] Result<void, RunResultCaptureError> before_effective_time(
                const MarketTimestamp effective_at) {
            return advance([&]<typename Callback>(Callback callback) {
                return cursor_.before_effective_time(effective_at, callback);
            });
        }

        /** @brief Captures a selected sample after all work in a time group.
         * @param effective_at Time of the completed replay group.
         * @return Success or a schedule/provider observation error. */
        [[nodiscard]] Result<void, RunResultCaptureError> after_effective_time(
                const MarketTimestamp effective_at) {
            return advance([&]<typename Callback>(Callback callback) {
                return cursor_.after_effective_time(effective_at, callback);
            });
        }

        /** @brief Adds remaining interval samples and the unique run-end sample.
         * @return Success or a schedule/provider observation error. */
        [[nodiscard]] Result<void, RunResultCaptureError> finish() {
            if (finished_) {
                return Result<void, RunResultCaptureError>::failure(
                        ObservationScheduleError::RunAlreadyFinished);
            }
            const auto completed = advance([&]<typename Callback>(Callback callback) {
                return cursor_.finish(callback);
            });
            if (completed) {
                finished_ = true;
            }
            return completed;
        }

        /** @brief Ends capture without adding checkpoints and preserves its prefix.
         * @param failure Replay location and diagnostic for the committed prefix.
         * @return Success, or an error when capture already ended or was released. */
        [[nodiscard]] Result<void, RunResultCaptureError> abort(RunFailure failure) {
            using Outcome = Result<void, RunResultCaptureError>;
            if (capture_failure_) {
                return Outcome::failure(*capture_failure_);
            }
            if (finished_) {
                return Outcome::failure(ObservationScheduleError::RunAlreadyFinished);
            }
            result_.completion = SimulationCompletion::Aborted;
            result_.failure = std::move(failure);
            finished_ = true;
            cursor_.cancel();
            return Outcome::success();
        }

        /** @brief Transfers the completed result to its caller.
         * @return The owned result, or an incomplete/failure diagnostic. */
        [[nodiscard]] Result<RunResult<>, RunResultCaptureError> release() && {
            using Outcome = Result<RunResult<>, RunResultCaptureError>;
            if (capture_failure_) {
                return Outcome::failure(*capture_failure_);
            }
            if (!finished_) {
                return Outcome::failure(RunResultCaptureFailure::NotFinalized);
            }
            auto result = std::move(result_);
            capture_failure_ = RunResultCaptureFailure::AlreadyReleased;
            return Outcome::success(std::move(result));
        }

    private:
        RunResultCapture(RunMetadata metadata, ObservationScheduleCursor<Schedule> cursor,
                         Provider provider)
            : cursor_{std::move(cursor)}, provider_{std::move(provider)} {
            result_.metadata = std::move(metadata);
        }

        template <typename Advance>
        [[nodiscard]] Result<void, RunResultCaptureError> advance(Advance &&step) {
            using Outcome = Result<void, RunResultCaptureError>;
            if (capture_failure_) {
                return Outcome::failure(*capture_failure_);
            }
            if (finished_) {
                return Outcome::failure(ObservationScheduleError::RunAlreadyFinished);
            }
            const auto scheduled = std::invoke(
                    std::forward<Advance>(step), [this](const MarketTimestamp effective_at) {
                        record(effective_at);
                    });
            if (capture_failure_) {
                return Outcome::failure(*capture_failure_);
            }
            if (!scheduled) {
                return Outcome::failure(scheduled.error());
            }
            return Outcome::success();
        }

        void record(const MarketTimestamp effective_at) {
            auto observation = provider_.observe(effective_at);
            if (observation.effective_at != effective_at ||
                !observation.is_consistent(result_.metadata.reporting_currency)) {
                capture_failure_ = RunResultCaptureFailure::InvalidObservation;
                cursor_.cancel();
                return;
            }
            result_.observations.push_back(std::move(observation));
        }

        RunResult<> result_;
        ObservationScheduleCursor<Schedule> cursor_;
        Provider provider_;
        std::optional<RunResultCaptureFailure> capture_failure_;
        bool finished_{};
    };

} // namespace orvyquant

#endif
