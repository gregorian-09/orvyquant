#ifndef ORVYQUANT_DOMAIN_EXPERIMENT_RESULT_HPP
#define ORVYQUANT_DOMAIN_EXPERIMENT_RESULT_HPP

#include "orvyquant/domain/headers/results/portfolio_return_series.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace orvyquant {

    /// Explicit material run assumptions used to decide trial comparability.
    struct ExperimentComparabilityKey {
        ResultComponentDescriptor strategy;              ///< Strategy family and implementation version.
        MarketTimestamp simulation_start;                ///< Inclusive data-window beginning.
        MarketTimestamp simulation_end;                  ///< Inclusive data-window end.
        CurrencyId reporting_currency{};                 ///< Currency shared by periodic return values.
        ResultComponentDescriptor observation_schedule;  ///< Period grid identity and configuration.
        std::vector<RunInputDescriptor> inputs;          ///< Dataset and normalized input-capability identities.
        std::vector<InstrumentId> instrument_universe;   ///< Instruments exposed to every trial.
        std::vector<ResultComponentDescriptor> policies; ///< Execution, fee, latency, valuation, and conversion policies.

        /// Checks required identities, ordered universe, and all nested descriptors.
        [[nodiscard]] bool is_valid() const noexcept {
            return strategy.is_valid() && simulation_start <= simulation_end &&
                   observation_schedule.is_valid() &&
                   std::ranges::all_of(inputs, &RunInputDescriptor::is_valid) &&
                   std::ranges::all_of(instrument_universe, [](const InstrumentId id) {
                       return static_cast<std::uint32_t>(id) != 0;
                   }) &&
                   std::ranges::is_sorted(instrument_universe) && std::ranges::adjacent_find(instrument_universe) == instrument_universe.end() && std::ranges::all_of(policies, &ResultComponentDescriptor::is_valid);
        }
    };

    struct ExperimentTrial;
    namespace experiment_detail {
        [[nodiscard]] bool same_descriptor(const ResultComponentDescriptor &left,
                                           const ResultComponentDescriptor &right) noexcept;
        [[nodiscard]] bool same_key(const ExperimentComparabilityKey &left,
                                    const ExperimentComparabilityKey &right) noexcept;
        [[nodiscard]] bool same_period_grid(const PortfolioReturnSeries &left,
                                            const PortfolioReturnSeries &right) noexcept;
    } // namespace experiment_detail

    /// Whether an attempted strategy configuration can participate in selection metrics.
    enum class ExperimentTrialStatus : std::uint8_t {
        Eligible,   ///< Completed with a complete, aligned return series.
        Failed,     ///< The run or a required metric failed; `reason` explains why.
        Incomplete, ///< The run or return series is incomplete and excluded from selection.
        Excluded,   ///< The caller intentionally excluded this attempt with a recorded reason.
    };

    /// One attempted strategy/configuration and its retained result or exclusion reason.
    struct ExperimentTrial {
        std::string trial_id;                                        ///< Stable unique ID for the attempt.
        std::string run_id;                                          ///< Run identity when replay started; empty for pre-run failures.
        std::string configuration_digest;                            ///< Stable digest of strategy parameters and trial-specific settings.
        ExperimentTrialStatus status{ExperimentTrialStatus::Failed}; ///< Explicit selection disposition.
        std::string reason;                                          ///< Required for failed, incomplete, or excluded attempts.
        ExperimentComparabilityKey comparability;                    ///< Material input contract observed by this attempt.
        std::optional<PortfolioReturnSeries> returns;                ///< Retained series; only complete eligible series can be selected.

        /// Checks the attempt identity, disposition, and any retained return series.
        [[nodiscard]] bool is_consistent() const noexcept;
    };

    /// Typed preflight failures when recording a trial against its run contract.
    enum class ExperimentTrialError : std::uint8_t {
        InvalidRunMetadata,
        InvalidInstrumentUniverse,
        InvalidReturnSeries,
        IncompatibleRun,
        InvalidTrialIdentity,
    };

    /// Complete attempted search history and a common trial-comparison contract.
    struct ExperimentResult {
        ResultComponentDescriptor identity;       ///< Stable experiment name and result version.
        ExperimentComparabilityKey comparability; ///< Required common contract for every attempt.
        bool search_history_complete{};           ///< Caller assertion that all known attempts are represented.
        std::vector<ExperimentTrial> attempts;    ///< All eligible and ineligible configurations, in recorded order.

        /// Checks attempt identity, comparability, disposition, and aligned eligible period grids.
        /**
         * @brief Validates the attempt ledger and its rectangular eligible return matrix.
         * @return `true` when identities, dispositions, and period grids agree.
         * @throws std::bad_alloc If temporary trial-ID validation storage is unavailable.
         */
        [[nodiscard]] bool is_consistent() const {
            if (!identity.is_valid() || !comparability.is_valid() ||
                !std::ranges::all_of(attempts, &ExperimentTrial::is_consistent)) {
                return false;
            }
            auto trial_ids = std::vector<std::string_view>{};
            trial_ids.reserve(attempts.size());
            const PortfolioReturnSeries *reference_returns = nullptr;
            for (const auto &attempt : attempts) {
                if (attempt.trial_id.empty() || attempt.configuration_digest.empty() ||
                    !experiment_detail::same_key(attempt.comparability, comparability)) {
                    return false;
                }
                trial_ids.push_back(attempt.trial_id);
                if (attempt.status == ExperimentTrialStatus::Eligible) {
                    if (!attempt.returns.has_value()) {
                        return false;
                    }
                    if (reference_returns == nullptr) {
                        reference_returns = std::addressof(attempt.returns.value());
                    } else if (!experiment_detail::same_period_grid(attempt.returns.value(),
                                                                    *reference_returns)) {
                        return false;
                    }
                }
            }
            std::ranges::sort(trial_ids);
            return std::ranges::adjacent_find(trial_ids) == trial_ids.end();
        }
    };

    namespace experiment_detail {

        [[nodiscard]] inline bool same_descriptor(const ResultComponentDescriptor &left,
                                                  const ResultComponentDescriptor &right) noexcept {
            return left.name == right.name && left.version == right.version &&
                   left.configuration == right.configuration;
        }

        [[nodiscard]] inline bool same_input(const RunInputDescriptor &left,
                                             const RunInputDescriptor &right) noexcept {
            return same_descriptor(left.source, right.source) && left.content_id == right.content_id &&
                   std::ranges::equal(left.capabilities, right.capabilities);
        }

        [[nodiscard]] inline bool same_key(const ExperimentComparabilityKey &left,
                                           const ExperimentComparabilityKey &right) noexcept {
            return same_descriptor(left.strategy, right.strategy) &&
                   left.simulation_start == right.simulation_start &&
                   left.simulation_end == right.simulation_end &&
                   left.reporting_currency == right.reporting_currency &&
                   same_descriptor(left.observation_schedule, right.observation_schedule) &&
                   std::ranges::equal(left.inputs, right.inputs, same_input) &&
                   std::ranges::equal(left.instrument_universe, right.instrument_universe) &&
                   std::ranges::equal(left.policies, right.policies, same_descriptor);
        }

        [[nodiscard]] inline bool same_period_grid(const PortfolioReturnSeries &left,
                                                   const PortfolioReturnSeries &right) noexcept {
            if (left.status != MetricStatus::Valid || right.status != MetricStatus::Valid ||
                left.reporting_currency != right.reporting_currency ||
                left.policy.name != right.policy.name || left.policy.version != right.policy.version ||
                left.periods.size() != right.periods.size()) {
                return false;
            }
            for (std::size_t index = 0; index < left.periods.size(); ++index) {
                if (left.periods.at(index).start_at != right.periods.at(index).start_at ||
                    left.periods.at(index).end_at != right.periods.at(index).end_at) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] inline bool matches_metadata(const ExperimentComparabilityKey &key,
                                                   const RunMetadata &metadata) noexcept {
            return key.strategy.name == metadata.strategy.name &&
                   key.strategy.version == metadata.strategy.version &&
                   key.simulation_start == metadata.simulation_start &&
                   key.simulation_end == metadata.simulation_end &&
                   key.reporting_currency == metadata.reporting_currency &&
                   same_descriptor(key.observation_schedule, metadata.observation_schedule) &&
                   std::ranges::equal(key.inputs, metadata.inputs, same_input) &&
                   std::ranges::equal(key.policies, metadata.policies, same_descriptor);
        }

    } // namespace experiment_detail

    /**
     * @brief Derives the common comparison contract from validated run metadata.
     * @param metadata Run identity, data provenance, interval, and policy assumptions.
     * @param instrument_universe Complete normalized instrument set shared by trials.
     * @return A validated key or the specific invalid metadata/universe error.
     *
     * Strategy configuration is intentionally omitted from the common key; each
     * attempted parameterization records its own `configuration_digest`.
     */
    [[nodiscard]] inline Result<ExperimentComparabilityKey, ExperimentTrialError>
    make_experiment_comparability_key(const RunMetadata &metadata,
                                      const std::span<const InstrumentId> instrument_universe) {
        using Outcome = Result<ExperimentComparabilityKey, ExperimentTrialError>;
        if (!metadata.is_valid()) {
            return Outcome::failure(ExperimentTrialError::InvalidRunMetadata);
        }
        if (!std::ranges::is_sorted(instrument_universe) ||
            std::ranges::adjacent_find(instrument_universe) != instrument_universe.end() ||
            std::ranges::any_of(instrument_universe, [](const InstrumentId id) {
                return static_cast<std::uint32_t>(id) == 0;
            })) {
            return Outcome::failure(ExperimentTrialError::InvalidInstrumentUniverse);
        }
        auto key = ExperimentComparabilityKey{
                .strategy = {.name = metadata.strategy.name,
                             .version = metadata.strategy.version,
                             .configuration = {}},
                .simulation_start = metadata.simulation_start,
                .simulation_end = metadata.simulation_end,
                .reporting_currency = metadata.reporting_currency,
                .observation_schedule = metadata.observation_schedule,
                .inputs = metadata.inputs,
                .instrument_universe = std::vector<InstrumentId>(instrument_universe.begin(),
                                                                 instrument_universe.end()),
                .policies = metadata.policies};
        return key.is_valid() ? Outcome::success(std::move(key))
                              : Outcome::failure(ExperimentTrialError::InvalidRunMetadata);
    }

    /**
     * @brief Records a completed trial only when its run matches the shared key.
     * @param trial_id Stable unique attempt identity.
     * @param configuration_digest Stable digest of candidate-specific parameters.
     * @param run_metadata Validated metadata returned by the completed run.
     * @param instrument_universe Instruments actually exposed to the trial.
     * @param returns Complete periodic returns for the same configured interval.
     * @param expected_key Shared experiment contract derived from the baseline run.
     * @return An eligible trial or a typed identity, metadata, or return mismatch.
     */
    [[nodiscard]] inline Result<ExperimentTrial, ExperimentTrialError> make_eligible_experiment_trial(
            const std::string &trial_id, const std::string &configuration_digest,
            const RunMetadata &run_metadata,
            const std::span<const InstrumentId> instrument_universe,
            PortfolioReturnSeries returns,
            const ExperimentComparabilityKey &expected_key) {
        using Outcome = Result<ExperimentTrial, ExperimentTrialError>;
        if (trial_id.empty() || configuration_digest.empty()) {
            return Outcome::failure(ExperimentTrialError::InvalidTrialIdentity);
        }
        const auto observed_key = make_experiment_comparability_key(run_metadata, instrument_universe);
        if (!observed_key) {
            return Outcome::failure(observed_key.error());
        }
        if (!experiment_detail::same_key(observed_key.value(), expected_key)) {
            return Outcome::failure(ExperimentTrialError::IncompatibleRun);
        }
        if (!returns.is_consistent() || returns.status != MetricStatus::Valid ||
            returns.source_run_id != run_metadata.run_id ||
            returns.reporting_currency != expected_key.reporting_currency ||
            !experiment_detail::same_descriptor(returns.observation_schedule,
                                                expected_key.observation_schedule) ||
            returns.periods.empty() ||
            returns.periods.at(0).start_at != expected_key.simulation_start ||
            returns.periods.at(returns.periods.size() - 1).end_at != expected_key.simulation_end) {
            return Outcome::failure(ExperimentTrialError::InvalidReturnSeries);
        }
        return Outcome::success({.trial_id = trial_id,
                                 .run_id = run_metadata.run_id,
                                 .configuration_digest = configuration_digest,
                                 .status = ExperimentTrialStatus::Eligible,
                                 .reason = {},
                                 .comparability = expected_key,
                                 .returns = std::move(returns)});
    }

    /**
     * @brief Checks one attempt's identity, disposition, and retained return series.
     * @return `true` when required fields agree with the attempt disposition.
     *
     * Eligible attempts require complete, schedule-compatible returns covering
     * the whole configured window. Other dispositions require an explanation.
     */
    inline bool ExperimentTrial::is_consistent() const noexcept {
        if (trial_id.empty() || configuration_digest.empty() ||
            (status != ExperimentTrialStatus::Eligible && reason.empty()) ||
            (returns && !returns->is_consistent()) ||
            (status == ExperimentTrialStatus::Incomplete && returns &&
             returns->status != MetricStatus::Incomplete) ||
            (status == ExperimentTrialStatus::Eligible && (run_id.empty() || !returns ||
                                                           returns->source_run_id != run_id ||
                                                           returns->status != MetricStatus::Valid ||
                                                           !returns->is_consistent() ||
                                                           returns->reporting_currency !=
                                                                   comparability.reporting_currency ||
                                                           !experiment_detail::same_descriptor(
                                                                   returns->observation_schedule,
                                                                   comparability.observation_schedule) ||
                                                           returns->periods.empty() ||
                                                           returns->periods.at(0).start_at !=
                                                                   comparability.simulation_start ||
                                                           returns->periods.at(returns->periods.size() - 1).end_at !=
                                                                   comparability.simulation_end))) {
            return false;
        }
        switch (status) {
        case ExperimentTrialStatus::Eligible:
        case ExperimentTrialStatus::Failed:
        case ExperimentTrialStatus::Incomplete:
        case ExperimentTrialStatus::Excluded:
            return true;
        }
        return false;
    }

} // namespace orvyquant

#endif
