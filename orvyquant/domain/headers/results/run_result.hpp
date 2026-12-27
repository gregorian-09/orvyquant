#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/results/run_result_facts.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace orvyquant {

    /// Identifies one value of a strategy, policy, data source, or schedule.
    struct ResultComponentDescriptor {
        std::string name;          ///< Stable caller-selected component name.
        std::string version;       ///< Implementation or contract version.
        std::string configuration; ///< Caller-provided configuration summary.

        /// Returns whether this descriptor can identify a component version.
        [[nodiscard]] bool is_valid() const noexcept {
            return !name.empty() && !version.empty();
        }
    };

    /// Provenance for one caller-provided data input, excluding vendor assumptions.
    struct RunInputDescriptor {
        ResultComponentDescriptor source;      ///< Provider, adapter, or dataset identity.
        std::string content_id;                ///< Optional caller-defined checksum or immutable dataset key.
        std::vector<std::string> capabilities; ///< Normalized capabilities made available to this run.

        /// Returns whether its source and declared capability names are usable.
        [[nodiscard]] bool is_valid() const noexcept {
            return source.is_valid() && std::ranges::all_of(capabilities, [](const std::string &capability) {
                       return !capability.empty();
                   });
        }
    };

    /// Reproducibility and assumption metadata for one simulation run.
    struct RunMetadata {
        std::uint32_t schema_version;                    ///< Version of the stored result contract.
        std::string run_id;                              ///< Caller or runner supplied stable run identifier.
        std::string engine_version;                      ///< OrvyQuant version used by the run.
        MarketTimestamp simulation_start;                ///< Configured lower simulation boundary.
        MarketTimestamp simulation_end;                  ///< Configured upper simulation boundary.
        CurrencyId reporting_currency;                   ///< Currency used by consolidated equity values.
        ResultComponentDescriptor strategy;              ///< Strategy identity and recorded configuration.
        ResultComponentDescriptor observation_schedule;  ///< Selected schedule identity and parameters.
        std::vector<ResultComponentDescriptor> policies; ///< Execution, fee, risk, latency, mark, and conversion choices.
        std::vector<RunInputDescriptor> inputs;          ///< Data provenance and declared feed capabilities.

        /// Reports whether required identities and the configured time interval are valid.
        [[nodiscard]] bool is_valid() const noexcept {
            return schema_version > 0 && !run_id.empty() && !engine_version.empty() &&
                   simulation_start <= simulation_end && strategy.is_valid() &&
                   observation_schedule.is_valid() &&
                   std::ranges::all_of(policies, [](const ResultComponentDescriptor &policy) {
                       return policy.is_valid();
                   }) &&
                   std::ranges::all_of(inputs, [](const RunInputDescriptor &input) {
                       return input.is_valid();
                   });
        }
    };

    /// Whether replay returned normally or stopped before its configured end.
    enum class SimulationCompletion : std::uint8_t {
        Completed, ///< Replay returned normally under the configured termination rule.
        Aborted,   ///< Replay stopped before completion and has a committed prefix.
    };

    /// Availability of authoritative account and committed-fact snapshots.
    enum class RunAccountingCaptureStatus : std::uint8_t {
        NotProvided, ///< The replay used an equity-only observation provider.
        Complete,    ///< Initial/final account snapshots and committed facts were captured.
        Incomplete,  ///< Account or committed-fact capture failed; retained snapshots remain valid.
    };

    /// Whether the result recorder retained all requested observations and details.
    enum class RunCaptureStatus : std::uint8_t {
        Complete,   ///< Capture reached its boundary without provider or sink failure.
        Incomplete, ///< A capture-side failure stopped new detail collection; retained records remain valid.
    };

    /// Stable fixed-size capture diagnostic; it does not change simulation completion.
    enum class RunCaptureIssue : std::uint8_t {
        None,
        ScheduleFailed,
        InvalidObservation,
        ObservationProviderThrew,
        InvalidAccountSnapshot,
        AccountProviderThrew,
        CommittedFactsProviderThrew,
    };

    /// Delivery state for the optional finalized-result sink.
    enum class RunSinkDeliveryStatus : std::uint8_t { NotRequested,
                                                      Delivered,
                                                      Failed };

    /// Fixed-size reason for a failed result-sink write.
    enum class RunSinkIssue : std::uint8_t { None,
                                             Rejected,
                                             Threw };

    /// Outcome of the optional strategy finish hook, separate from replay completion.
    enum class FinishHookOutcome : std::uint8_t {
        NotConfigured, ///< The strategy has no finish hook.
        NotRun,        ///< Replay aborted before the finish hook could run.
        Succeeded,     ///< The finish hook returned normally.
        Failed,        ///< The finish hook threw; completed run facts remain valid.
    };

    /// Typed reason a configured finish hook failed.
    enum class FinishHookIssue : std::uint8_t { None,
                                                StandardException,
                                                NonStandardException };

    /// Location and explanation for an aborted simulation.
    struct RunFailure {
        std::uint64_t event_index{};  ///< Zero-based position in the delivered run sequence.
        MarketTimestamp effective_at; ///< Effective time of the event at the failure boundary.
        std::string callback;         ///< Callback or processing stage that failed.
        std::string diagnostic;       ///< Normalized exception or failure explanation.
    };

    /// A run-level diagnostic that does not itself change completion status.
    struct RunDiagnostic {
        std::string code;                            ///< Stable diagnostic code.
        std::string message;                         ///< Human-readable explanation.
        std::optional<MarketTimestamp> effective_at; ///< Time associated with the diagnostic, when known.
        std::optional<InstrumentId> instrument_id;   ///< Instrument associated with the diagnostic, when known.
    };

    /// Whether all required components for a valuation observation are present.
    enum class EquityObservationStatus : std::uint8_t {
        Complete,   ///< Every required component converted and total equity is available.
        Incomplete, ///< One or more components are missing; known components remain available.
    };

    /// Kind of account component contributing to an equity observation.
    enum class EquityComponentKind : std::uint8_t {
        Cash,     ///< Cash balance in its source currency.
        Position, ///< Marked instrument position in its pricing currency.
    };

    /// Direction used by an FX rate to convert one component.
    enum class EquityRateOrientation : std::uint8_t { Direct,
                                                      Inverse };

    /// Source and causal timing of the selected mark for one position value.
    struct EquityMarkEvidence {
        std::string source;           ///< Mark source or custom policy identity.
        MarketTimestamp observed_at;  ///< Source time used by the mark policy.
        MarketTimestamp available_at; ///< Earliest replay time the mark was visible.
        Price price;                  ///< Selected instrument price.
        PriceScale price_scale;       ///< Decimal scale required to interpret `price`.
    };

    /// Provenance of an FX rate used to convert one component.
    struct EquityConversionEvidence {
        InstrumentId source_instrument_id{};                              ///< FX instrument that supplied the rate.
        std::string route;                                                ///< Caller-defined route identity.
        CurrencyId base_currency{};                                       ///< Base side of the rate pair.
        CurrencyId quote_currency{};                                      ///< Quote side of the rate pair.
        EquityRateOrientation orientation{EquityRateOrientation::Direct}; ///< Applied conversion direction.
        MarketTimestamp observed_at;                                      ///< Source time of the selected rate.
        MarketTimestamp available_at;                                     ///< Earliest replay time the rate was visible.
        Price rate;                                                       ///< Quote-currency units per one base-currency unit.
        PriceScale rate_scale;                                            ///< Decimal scale required to interpret `rate`.
    };

    /// One source-currency cash or position contribution at an observation time.
    struct EquityObservationComponent {
        EquityComponentKind kind{EquityComponentKind::Cash}; ///< Cash or marked position.
        std::optional<InstrumentId> instrument_id;           ///< Empty for a cash component.
        CurrencyId source_currency{};                        ///< Currency of `source_value`, when available.
        std::optional<Money> source_value;                   ///< Known value before reporting-currency conversion.
        std::optional<Money> reporting_value;                ///< Converted value; absent when conversion is unavailable.
        std::optional<EquityMarkEvidence> mark;              ///< Selected position mark; absent for cash or a missing mark.
        std::optional<EquityConversionEvidence> conversion;  ///< Selected conversion provenance, if required.
        std::string diagnostic;                              ///< Why this component is unavailable, if applicable.
    };

    /// A timestamped equity sample that preserves known source-currency components.
    struct EquityObservation {
        MarketTimestamp effective_at;                                        ///< Time after which the observation is valid.
        EquityObservationStatus status{EquityObservationStatus::Incomplete}; ///< Complete or explicitly incomplete.
        std::optional<Money> reporting_equity;                               ///< Unset when any required component is unavailable.
        std::vector<EquityObservationComponent> components;                  ///< Known and unavailable components in deterministic order.

        /**
         * @brief Checks component identity, currency, timing, and completeness.
         * @param reporting_currency Currency required for every converted component and total.
         * @return Whether values are consistently scaled and valuation evidence is available by observation time.
         */
        [[nodiscard]] bool is_consistent(const CurrencyId reporting_currency) const noexcept {
            for (const auto &component : components) {
                switch (component.kind) {
                case EquityComponentKind::Cash:
                    if (component.instrument_id.has_value() || component.mark.has_value()) {
                        return false;
                    }
                    break;
                case EquityComponentKind::Position:
                    if (!component.instrument_id.has_value() ||
                        (component.source_value.has_value() && !component.mark.has_value())) {
                        return false;
                    }
                    break;
                default:
                    return false;
                }
                if (component.mark.has_value() &&
                    (component.mark->source.empty() || component.mark->available_at < component.mark->observed_at ||
                     component.mark->available_at > effective_at ||
                     component.mark->observed_at > effective_at)) {
                    return false;
                }
                if ((component.source_value.has_value() &&
                     component.source_value->currency_id() != component.source_currency) ||
                    (component.reporting_value.has_value() &&
                     component.reporting_value->currency_id() != reporting_currency) ||
                    (component.reporting_value.has_value() && !component.source_value.has_value())) {
                    return false;
                }
                if (component.conversion.has_value() &&
                    (component.conversion->available_at < component.conversion->observed_at ||
                     component.conversion->available_at > effective_at ||
                     component.conversion->observed_at > effective_at ||
                     component.conversion->rate.scaled_units() <= 0 ||
                     (component.conversion->orientation != EquityRateOrientation::Direct &&
                      component.conversion->orientation != EquityRateOrientation::Inverse) ||
                     (component.conversion->orientation == EquityRateOrientation::Direct &&
                      (component.conversion->base_currency != component.source_currency ||
                       component.conversion->quote_currency != reporting_currency)) ||
                     (component.conversion->orientation == EquityRateOrientation::Inverse &&
                      (component.conversion->quote_currency != component.source_currency ||
                       component.conversion->base_currency != reporting_currency)))) {
                    return false;
                }
                if (component.source_value.has_value() && component.reporting_value.has_value() &&
                    component.source_currency != reporting_currency && !component.conversion.has_value()) {
                    return false;
                }
            }
            if (status == EquityObservationStatus::Incomplete) {
                return !reporting_equity.has_value() &&
                       std::ranges::any_of(components, [](const EquityObservationComponent &component) noexcept {
                           return !component.source_value.has_value() ||
                                  !component.reporting_value.has_value();
                       });
            }
            if (status != EquityObservationStatus::Complete || !reporting_equity.has_value() ||
                reporting_equity->currency_id() != reporting_currency) {
                return false;
            }
            auto total = Money::from_scaled_units(reporting_currency, std::int64_t{0}, reporting_equity->decimal_places());
            if (!total) {
                return false;
            }
            for (const auto &component : components) {
                if (!component.source_value || !component.reporting_value) {
                    return false;
                }
                total = total->checked_add(*component.reporting_value);
                if (!total) {
                    return false;
                }
            }
            return *total == *reporting_equity;
        }
    };

    /// Canonical owned result for one run, with an optional compile-time metric bundle.
    template <typename MetricBundle = std::tuple<>>
    struct RunResult {
        RunMetadata metadata{};                                                                 ///< Run identity, interval, inputs, and assumptions.
        SimulationCompletion completion{SimulationCompletion::Completed};                       ///< Simulation outcome, independent of finish-hook outcome.
        FinishHookOutcome finish_hook{FinishHookOutcome::NotConfigured};                        ///< Hook outcome; failure does not erase completed facts.
        FinishHookIssue finish_hook_issue{FinishHookIssue::None};                               ///< Fixed-size finish-hook diagnostic.
        std::optional<RunFailure> failure;                                                      ///< Required for an aborted simulation; absent for a completed one.
        std::vector<EquityObservation> observations;                                            ///< Selected samples; no market-event trace is implied.
        std::vector<RunDiagnostic> diagnostics;                                                 ///< Run-level diagnostics, including finish-hook failures.
        RunCaptureStatus capture_status{RunCaptureStatus::Complete};                            ///< Capture completeness, separate from simulation completion.
        RunCaptureIssue capture_issue{RunCaptureIssue::None};                                   ///< Safe fixed-size capture-side diagnostic.
        RunSinkDeliveryStatus sink_delivery{RunSinkDeliveryStatus::NotRequested};               ///< Final result sink outcome.
        RunSinkIssue sink_issue{RunSinkIssue::None};                                            ///< Stable sink failure detail.
        RunAccountingCaptureStatus accounting_capture{RunAccountingCaptureStatus::NotProvided}; ///< Availability of account and audit facts.
        std::optional<EquityObservation> initial_equity;                                        ///< Opening valuation at simulation start, before replay events.
        std::optional<RunAccountSnapshot> initial_account;                                      ///< Authoritative opening account state, when provided.
        std::optional<RunAccountSnapshot> final_account;                                        ///< Last committed account state, including an aborted prefix.
        RunCommittedFacts committed_facts;                                                      ///< Accepted orders and posted accounting/lifecycle facts retained once.
        MetricBundle metrics{};                                                                 ///< Typed results; use a tuple for heterogeneous custom metric value shapes.

        /// Checks the completion/failure relationship without changing the result.
        [[nodiscard]] bool has_consistent_completion() const noexcept {
            if (completion == SimulationCompletion::Completed) {
                return !failure.has_value() &&
                       (finish_hook == FinishHookOutcome::NotConfigured ||
                        finish_hook == FinishHookOutcome::Succeeded ||
                        finish_hook == FinishHookOutcome::Failed);
            }
            if (completion == SimulationCompletion::Aborted) {
                return failure.has_value() &&
                       (finish_hook == FinishHookOutcome::NotConfigured ||
                        finish_hook == FinishHookOutcome::NotRun);
            }
            return false;
        }
    };

    /// Read-only borrowed view for metric evaluation over a completed result.
    template <typename MetricBundle = std::tuple<>>
    class RunResultView {
    public:
        /// Borrows immutable result data; the source result must outlive this view.
        explicit RunResultView(const RunResult<MetricBundle> &result) noexcept
            : result_{std::cref(result)} {}
        explicit RunResultView(RunResult<MetricBundle> &&) = delete;
        explicit RunResultView(const RunResult<MetricBundle> &&) = delete;

        /// Returns immutable run metadata.
        [[nodiscard]] const RunMetadata &metadata() const noexcept { return result_.get().metadata; }
        /// Returns whether replay completed, independently of hook or metric status.
        [[nodiscard]] SimulationCompletion completion() const noexcept { return result_.get().completion; }
        /// Returns the optional failure point for an aborted run.
        [[nodiscard]] const std::optional<RunFailure> &failure() const noexcept { return result_.get().failure; }
        /// Returns the finish-hook outcome independently of replay completion.
        [[nodiscard]] FinishHookOutcome finish_hook() const noexcept { return result_.get().finish_hook; }
        /// Returns the typed reason for a finish-hook failure.
        [[nodiscard]] FinishHookIssue finish_hook_issue() const noexcept {
            return result_.get().finish_hook_issue;
        }
        /// Returns the selected equity observations in capture order.
        [[nodiscard]] std::span<const EquityObservation> observations() const noexcept {
            return result_.get().observations;
        }
        /// Returns immutable run diagnostics.
        [[nodiscard]] std::span<const RunDiagnostic> diagnostics() const noexcept {
            return result_.get().diagnostics;
        }
        /// Returns whether observation and detail capture completed.
        [[nodiscard]] RunCaptureStatus capture_status() const noexcept {
            return result_.get().capture_status;
        }
        /// Returns the stable capture-side issue code, if capture is incomplete.
        [[nodiscard]] RunCaptureIssue capture_issue() const noexcept {
            return result_.get().capture_issue;
        }
        /// Returns whether authoritative account state and committed facts were captured.
        [[nodiscard]] RunAccountingCaptureStatus accounting_capture() const noexcept {
            return result_.get().accounting_capture;
        }
        /// Returns the pre-replay opening valuation at the simulation start.
        [[nodiscard]] const std::optional<EquityObservation> &initial_equity() const noexcept {
            return result_.get().initial_equity;
        }
        /// Returns the opening account snapshot, when the provider supplied one.
        [[nodiscard]] const std::optional<RunAccountSnapshot> &initial_account() const noexcept {
            return result_.get().initial_account;
        }
        /// Returns the latest committed account snapshot retained by the run.
        [[nodiscard]] const std::optional<RunAccountSnapshot> &final_account() const noexcept {
            return result_.get().final_account;
        }
        /// Returns immutable accepted orders and committed accounting facts.
        [[nodiscard]] const RunCommittedFacts &committed_facts() const noexcept {
            return result_.get().committed_facts;
        }
        /// Returns the independent result-sink delivery status.
        [[nodiscard]] RunSinkDeliveryStatus sink_delivery() const noexcept {
            return result_.get().sink_delivery;
        }
        /// Returns the stable failure reason for a requested sink write.
        [[nodiscard]] RunSinkIssue sink_issue() const noexcept {
            return result_.get().sink_issue;
        }
        /// Returns the immutable compile-time metric bundle.
        [[nodiscard]] const MetricBundle &metrics() const noexcept { return result_.get().metrics; }

    private:
        std::reference_wrapper<const RunResult<MetricBundle>> result_; ///< Borrowed result; must outlive this view.
    };

} // namespace orvyquant

#endif
