#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_CAPTURE_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_CAPTURE_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/results/observation_schedule.hpp"
#include "orvyquant/domain/headers/results/portfolio_result_provider.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <concepts>
#include <cstdint>
#include <functional>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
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
        InvalidMetadata,             ///< Required run identity or interval metadata is invalid.
        ScheduleMismatch,            ///< Metadata does not identify the supplied schedule.
        InvalidObservation,          ///< The provider returned a different time or inconsistent evidence.
        ObservationProviderThrew,    ///< The observation provider threw before producing a sample.
        InvalidAccountSnapshot,      ///< The accounting provider returned mismatched or invalid state.
        AccountProviderThrew,        ///< The account provider threw while producing an account snapshot.
        CommittedFactsProviderThrew, ///< The account provider threw while copying committed facts.
        NotFinalized,                ///< The caller requested the result before its run-end checkpoint.
        AlreadyReleased,             ///< The completed or aborted result was already transferred.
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
            RunResultCapture recorder{std::move(metadata), std::move(*cursor),
                                      std::move(provider)};
            recorder.capture_initial_observation();
            if constexpr (RunAccountingCaptureProvider<Provider>) {
                recorder.capture_initial_state();
            }
            return Outcome::success(std::move(recorder));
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
            auto advanced = advance([&]<typename Callback>(Callback callback) {
                return cursor_.after_effective_time(effective_at, callback);
            });
            if (advanced) {
                last_committed_at_ = effective_at;
            }
            return advanced;
        }

        /** @brief Adds remaining interval samples and the unique run-end sample.
         * @return Success or a schedule/provider observation error. */
        [[nodiscard]] Result<void, RunResultCaptureError> finish() {
            if (finished_) {
                return Result<void, RunResultCaptureError>::failure(
                        ObservationScheduleError::RunAlreadyFinished);
            }
            const auto completed =
                    capture_stopped_
                            ? Result<void, RunResultCaptureError>::success()
                            : advance([&]<typename Callback>(Callback callback) {
                                  return cursor_.finish(callback);
                              });
            if (completed) {
                capture_final_state(result_.metadata.simulation_end);
                finished_ = true;
            }
            return completed;
        }

        /**
         * @brief Ends capture without adding checkpoints and preserves its prefix.
         * @param failure Replay location and diagnostic for the committed prefix.
         * @param committed_at Optional timestamp for the final state snapshot,
         *         defaulting to the last committed timestamp.
         * @return Success, or an error when capture already ended or was released.
         */
        [[nodiscard]] Result<void, RunResultCaptureError> abort(
                RunFailure failure,
                const std::optional<MarketTimestamp> committed_at = std::nullopt) {
            using Outcome = Result<void, RunResultCaptureError>;
            if (capture_failure_) {
                return Outcome::failure(*capture_failure_);
            }
            if (finished_) {
                return Outcome::failure(ObservationScheduleError::RunAlreadyFinished);
            }
            const auto snapshot_time = committed_at.value_or(last_committed_at_);
            capture_final_state(snapshot_time);
            result_.completion = SimulationCompletion::Aborted;
            result_.failure = std::move(failure);
            finished_ = true;
            cursor_.cancel();
            return Outcome::success();
        }

        /**
         * @brief Keeps the replay running after observation capture fails.
         * @param error Typed schedule or provider failure that stopped capture.
         * @param effective_at Time of the failed capture operation.
         *
         * The recorder retains its validated prefix, records a diagnostic, and
         * disables further observation calls. This does not stop or mutate replay.
         */
        void stop_after_capture_error(const RunResultCaptureError &error,
                                      const MarketTimestamp effective_at) {
            if (capture_stopped_) {
                return;
            }
            capture_stopped_ = true;
            capture_failure_.reset();
            result_.capture_status = RunCaptureStatus::Incomplete;
            static_cast<void>(effective_at);
            result_.capture_issue = std::visit(
                    []<typename Error>(const Error issue) {
                        if constexpr (std::same_as<Error, RunResultCaptureFailure>) {
                            switch (issue) {
                            case RunResultCaptureFailure::InvalidObservation:
                                return RunCaptureIssue::InvalidObservation;
                            case RunResultCaptureFailure::ObservationProviderThrew:
                                return RunCaptureIssue::ObservationProviderThrew;
                            case RunResultCaptureFailure::InvalidAccountSnapshot:
                                return RunCaptureIssue::InvalidAccountSnapshot;
                            case RunResultCaptureFailure::AccountProviderThrew:
                                return RunCaptureIssue::AccountProviderThrew;
                            case RunResultCaptureFailure::CommittedFactsProviderThrew:
                                return RunCaptureIssue::CommittedFactsProviderThrew;
                            default:
                                return RunCaptureIssue::ScheduleFailed;
                            }
                        } else {
                            return RunCaptureIssue::ScheduleFailed;
                        }
                    },
                    error);
            cursor_.cancel();
        }

        /// Records that a configured finish hook completed without throwing.
        void record_finish_hook_success() noexcept {
            result_.finish_hook = FinishHookOutcome::Succeeded;
            result_.finish_hook_issue = FinishHookIssue::None;
        }

        /// Records a finish-hook exception without changing simulation completion.
        void record_finish_hook_failure(const FinishHookIssue issue) noexcept {
            result_.finish_hook = FinishHookOutcome::Failed;
            result_.finish_hook_issue = issue;
        }

        /// Marks an existing finish hook as not run because replay aborted first.
        void mark_finish_hook_not_run() noexcept {
            result_.finish_hook = FinishHookOutcome::NotRun;
            result_.finish_hook_issue = FinishHookIssue::None;
        }

        /// Returns the latest fully completed effective-time group.
        [[nodiscard]] MarketTimestamp last_committed_at() const noexcept {
            return last_committed_at_;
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
            : cursor_{std::move(cursor)}, provider_{std::move(provider)},
              last_committed_at_{metadata.simulation_start} {
            result_.metadata = std::move(metadata);
        }

        void capture_initial_state() {
            if constexpr (RunAccountingCaptureProvider<Provider>) {
                const auto effective_at = result_.metadata.simulation_start;
                try {
                    auto snapshot = provider_.account_snapshot(effective_at);
                    if (snapshot.effective_at != effective_at || !snapshot.is_consistent()) {
                        set_account_capture_failure(RunCaptureIssue::InvalidAccountSnapshot);
                        return;
                    }
                    result_.initial_account = std::move(snapshot);
                    result_.accounting_capture = RunAccountingCaptureStatus::Complete;
                    last_committed_at_ = effective_at;
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const std::length_error &) {
                    throw;
                } catch (...) {
                    set_account_capture_failure(RunCaptureIssue::AccountProviderThrew);
                }
            }
        }

        void capture_initial_observation() {
            if constexpr (requires(const Provider &provider,
                                   const MarketTimestamp effective_at) {
                              { provider.observe(effective_at) } -> std::same_as<EquityObservation>;
                          }) {
                const auto effective_at = result_.metadata.simulation_start;
                try {
                    auto observation = provider_.observe(effective_at);
                    if (observation.effective_at != effective_at ||
                        !observation.is_consistent(result_.metadata.reporting_currency)) {
                        set_initial_observation_failure(RunCaptureIssue::InvalidObservation);
                        return;
                    }
                    result_.initial_equity = std::move(observation);
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const std::length_error &) {
                    throw;
                } catch (...) {
                    set_initial_observation_failure(RunCaptureIssue::ObservationProviderThrew);
                }
            }
        }

        void capture_final_state(const MarketTimestamp effective_at) {
            if (final_state_attempted_) {
                return;
            }
            final_state_attempted_ = true;
            if constexpr (RunAccountingCaptureProvider<Provider>) {
                try {
                    auto snapshot = provider_.account_snapshot(effective_at);
                    if (snapshot.effective_at != effective_at || !snapshot.is_consistent()) {
                        set_account_capture_failure(RunCaptureIssue::InvalidAccountSnapshot);
                        return;
                    }
                    result_.final_account = std::move(snapshot);
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const std::length_error &) {
                    throw;
                } catch (...) {
                    set_account_capture_failure(RunCaptureIssue::AccountProviderThrew);
                    return;
                }
                try {
                    result_.committed_facts = provider_.committed_facts();
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const std::length_error &) {
                    throw;
                } catch (...) {
                    set_account_capture_failure(RunCaptureIssue::CommittedFactsProviderThrew);
                    return;
                }
                if (result_.initial_account) {
                    result_.accounting_capture = RunAccountingCaptureStatus::Complete;
                }
            }
        }

        void set_account_capture_failure(const RunCaptureIssue issue) noexcept {
            result_.capture_status = RunCaptureStatus::Incomplete;
            result_.capture_issue = issue;
            result_.accounting_capture = RunAccountingCaptureStatus::Incomplete;
        }

        void set_initial_observation_failure(const RunCaptureIssue issue) noexcept {
            result_.capture_status = RunCaptureStatus::Incomplete;
            result_.capture_issue = issue;
            capture_stopped_ = true;
            cursor_.cancel();
        }

        template <typename Advance>
        [[nodiscard]] Result<void, RunResultCaptureError> advance(Advance &&step) {
            using Outcome = Result<void, RunResultCaptureError>;
            if (capture_stopped_) {
                return Outcome::success();
            }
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
            std::optional<EquityObservation> supplied;
            try {
                supplied.emplace(provider_.observe(effective_at));
            } catch (const std::bad_alloc &) {
                throw;
            } catch (const std::length_error &) {
                throw;
            } catch (...) {
                capture_failure_ = RunResultCaptureFailure::ObservationProviderThrew;
                result_.capture_issue = RunCaptureIssue::ObservationProviderThrew;
                cursor_.cancel();
                return;
            }
            auto &observation = *supplied;
            if (observation.effective_at != effective_at ||
                !observation.is_consistent(result_.metadata.reporting_currency)) {
                capture_failure_ = RunResultCaptureFailure::InvalidObservation;
                result_.capture_issue = RunCaptureIssue::InvalidObservation;
                cursor_.cancel();
                return;
            }
            result_.observations.push_back(std::move(observation));
        }

        RunResult<> result_;
        ObservationScheduleCursor<Schedule> cursor_;
        Provider provider_;
        std::optional<RunResultCaptureFailure> capture_failure_;
        MarketTimestamp last_committed_at_;
        bool final_state_attempted_{};
        bool capture_stopped_{};
        bool finished_{};
    };

} // namespace orvyquant

#endif
