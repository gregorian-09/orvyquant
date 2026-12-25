#ifndef ORVYQUANT_DOMAIN_METRIC_RESULT_HPP
#define ORVYQUANT_DOMAIN_METRIC_RESULT_HPP

#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace orvyquant {

    /// Whether a metric produced an interpretable result for this run.
    enum class MetricStatus : std::uint8_t {
        Valid,             ///< The metric value is complete under its declared definition.
        Incomplete,        ///< Some required observations or components were unavailable.
        InsufficientInput, ///< The available sample does not meet the metric's requirements.
        NotApplicable,     ///< The metric definition does not apply to this run.
        Failed,            ///< Evaluation failed; other metrics and the run remain usable.
    };

    /// Identifies a metric implementation and its result-definition version.
    struct MetricIdentity {
        std::string name;    ///< Stable metric name chosen by the provider.
        std::string version; ///< Version of the formula or result definition.
    };

    /// Describes the unit of a metric value without imposing a numeric shape.
    enum class MetricUnitKind : std::uint8_t {
        Currency,   ///< Monetary value; `currency` must identify its units.
        Ratio,      ///< Dimensionless ratio.
        Percentage, ///< Percentage-like value; `label` records its representation.
        Count,      ///< Nonnegative or signed count as defined by the metric.
        Duration,   ///< Duration; `label` defines the time unit.
        Custom,     ///< Provider-defined unit described by `label`.
    };

    /// Unit metadata for scalar, series, or structured metric values.
    struct MetricUnit {
        MetricUnitKind kind{MetricUnitKind::Custom}; ///< Interpretation of the metric's values.
        std::optional<CurrencyId> currency;          ///< Required for currency units; absent otherwise.
        std::string label;                           ///< Percentage representation, duration unit, or custom unit.

        /// Checks the unit fields against the selected unit category.
        [[nodiscard]] bool is_valid() const noexcept {
            switch (kind) {
            case MetricUnitKind::Currency:
                return currency.has_value();
            case MetricUnitKind::Ratio:
            case MetricUnitKind::Count:
                return !currency.has_value();
            case MetricUnitKind::Percentage:
            case MetricUnitKind::Duration:
            case MetricUnitKind::Custom:
                return !currency.has_value() && !label.empty();
            }
            return false;
        }
    };

    /// Scope to which a metric value applies.
    enum class MetricScopeKind : std::uint8_t {
        Run,        ///< One value for the whole run.
        Instrument, ///< One value for one instrument.
        Currency,   ///< One value for one currency.
        Custom,     ///< Provider-defined scope described by `label`.
    };

    /// Identifies a metric's run, instrument, currency, or provider-defined scope.
    struct MetricScope {
        MetricScopeKind kind{MetricScopeKind::Custom}; ///< Scope category.
        std::optional<InstrumentId> instrument_id;     ///< Set for instrument scope.
        std::optional<CurrencyId> currency_id;         ///< Set for currency scope.
        std::string label;                             ///< Provider-defined scope identity.

        /// Checks that typed scope identity fields match the selected category.
        [[nodiscard]] bool is_valid() const noexcept {
            switch (kind) {
            case MetricScopeKind::Run:
                return !instrument_id.has_value() && !currency_id.has_value() && label.empty();
            case MetricScopeKind::Instrument:
                return instrument_id.has_value() && !currency_id.has_value() && label.empty();
            case MetricScopeKind::Currency:
                return !instrument_id.has_value() && currency_id.has_value() && label.empty();
            case MetricScopeKind::Custom:
                return !instrument_id.has_value() && !currency_id.has_value() && !label.empty();
            }
            return false;
        }
    };

    /// One named parameter that records a metric's calculation assumptions.
    struct MetricParameter {
        std::string name;  ///< Stable parameter name.
        std::string value; ///< Explicit parameter value in a presentation-neutral form.
    };

    /// Explanation local to one metric calculation or validity decision.
    struct MetricDiagnostic {
        std::string code;    ///< Stable provider-defined diagnostic code.
        std::string message; ///< Human-readable explanation.
    };

    /// A typed metric outcome whose value shape is selected at compile time.
    template <typename Value>
    struct MetricResult {
        MetricIdentity identity{};                            ///< Metric name and formula version.
        MetricUnit unit{};                                    ///< Unit shared by the metric's values.
        MetricScope scope{};                                  ///< Portfolio or narrower result scope.
        MetricStatus status{MetricStatus::InsufficientInput}; ///< Validity independent of simulation completion.
        std::optional<Value> value{};                         ///< Present for a complete value; may hold partial data when incomplete.
        std::vector<MetricParameter> parameters;              ///< Inputs and conventions needed to interpret the value.
        std::vector<MetricDiagnostic> diagnostics;            ///< Metric-local explanations; never invalidate the run.

        /// Returns whether this result claims validity and contains a value.
        [[nodiscard]] bool is_valid() const noexcept {
            return status == MetricStatus::Valid && value.has_value() && !identity.name.empty() &&
                   !identity.version.empty() && unit.is_valid() && scope.is_valid();
        }
    };

} // namespace orvyquant

#endif
