#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_RETURN_SERIES_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_RETURN_SERIES_HPP

#include "orvyquant/domain/headers/results/metric_result.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Explicit valuations immediately before and after a same-time flow group.
    struct PortfolioFlowBoundary {
        MarketTimestamp effective_at;  ///< Timestamp shared by all flows in this boundary.
        EquityObservation before_flow; ///< Complete equity immediately before the flow group.
        EquityObservation after_flow;  ///< Complete equity immediately after the flow group.
    };

    /// Stable source of one return-period endpoint without copying run observations.
    enum class PortfolioReturnPointKind : std::uint8_t {
        OpeningEquity,
        ScheduledObservation,
        PreFlowBoundary,
        PostFlowBoundary,
    };

    /// Counts that bound the two collections referenced by a return endpoint.
    struct PortfolioReturnSourceBounds {
        std::size_t observations{};    ///< Number of source-run observations.
        std::size_t flow_boundaries{}; ///< Number of owned flow-boundary records.
    };

    /// Run observation or owned flow-boundary index that supplied an endpoint.
    struct PortfolioReturnPointSource {
        PortfolioReturnPointKind kind{PortfolioReturnPointKind::OpeningEquity};
        std::size_t index{};

        /// Checks that the point reference resolves within its owning source collection.
        [[nodiscard]] bool is_consistent(const PortfolioReturnSourceBounds &bounds) const noexcept {
            switch (kind) {
            case PortfolioReturnPointKind::OpeningEquity:
                return index == 0;
            case PortfolioReturnPointKind::ScheduledObservation:
                return index < bounds.observations;
            case PortfolioReturnPointKind::PreFlowBoundary:
            case PortfolioReturnPointKind::PostFlowBoundary:
                return index < bounds.flow_boundaries;
            }
            return false;
        }
    };

    /// One simple time-weighted subperiod return with exact endpoint evidence.
    struct PortfolioReturnPeriod {
        MarketTimestamp start_at;                ///< Start of the interval after any preceding external flow.
        MarketTimestamp end_at;                  ///< End of the interval before any following external flow.
        Money start_equity;                      ///< Reporting-currency equity at the start.
        Money end_equity;                        ///< Reporting-currency equity at the end.
        double simple_return{};                  ///< End equity divided by start equity, minus one.
        PortfolioReturnPointSource start_source; ///< Run observation or flow valuation used at the start.
        PortfolioReturnPointSource end_source;   ///< Run observation or flow valuation used at the end.

        /// Checks positive start equity, matching currencies, increasing time, and finite return.
        [[nodiscard]] bool is_consistent() const noexcept {
            return start_at < end_at && start_equity.currency_id() == end_equity.currency_id() &&
                   start_equity.scaled_units() > 0 && std::isfinite(simple_return);
        }
    };

    /// Flow-adjusted return periods plus schedule, currency, and completeness provenance.
    struct PortfolioReturnSeries {
        MetricIdentity policy{.name = "time-weighted-flow-boundaries", .version = "1"};
        std::string source_run_id;              ///< Run whose scheduled observations are referenced.
        std::size_t source_observation_count{}; ///< Bounds for scheduled-observation references.
        ResultComponentDescriptor observation_schedule{};
        CurrencyId reporting_currency{};
        MetricStatus status{MetricStatus::Incomplete};
        std::vector<PortfolioReturnPeriod> periods;
        std::vector<PortfolioFlowBoundary> flow_boundaries; ///< Owned boundary observations referenced by periods.
        std::vector<MetricDiagnostic> diagnostics;

        /// Checks policy identity, sorted nonoverlapping periods, and finite inputs.
        [[nodiscard]] bool is_consistent() const noexcept {
            if (policy.name.empty() || policy.version.empty() || source_run_id.empty() ||
                !observation_schedule.is_valid() ||
                !std::ranges::all_of(periods, &PortfolioReturnPeriod::is_consistent) ||
                !std::ranges::is_sorted(flow_boundaries, {}, &PortfolioFlowBoundary::effective_at) ||
                std::ranges::adjacent_find(flow_boundaries, {}, &PortfolioFlowBoundary::effective_at) !=
                        flow_boundaries.end() ||
                (status != MetricStatus::Valid && status != MetricStatus::Incomplete &&
                 status != MetricStatus::InsufficientInput && status != MetricStatus::NotApplicable &&
                 status != MetricStatus::Failed)) {
                return false;
            }
            for (const auto &boundary : flow_boundaries) {
                if (boundary.before_flow.effective_at != boundary.effective_at ||
                    boundary.after_flow.effective_at != boundary.effective_at ||
                    !boundary.before_flow.is_consistent(reporting_currency) ||
                    boundary.before_flow.status != EquityObservationStatus::Complete ||
                    !boundary.after_flow.is_consistent(reporting_currency) ||
                    boundary.after_flow.status != EquityObservationStatus::Complete ||
                    !boundary.before_flow.reporting_equity ||
                    !boundary.after_flow.reporting_equity) {
                    return false;
                }
            }
            const auto source_bounds = PortfolioReturnSourceBounds{
                    .observations = source_observation_count,
                    .flow_boundaries = flow_boundaries.size()};
            for (std::size_t index = 0; index < periods.size(); ++index) {
                const auto &period = periods.at(index);
                const auto start_source_is_consistent =
                        period.start_source.is_consistent(source_bounds);
                const auto end_source_is_consistent =
                        period.end_source.is_consistent(source_bounds);
                const auto start_is_terminal_flow_point =
                        period.start_source.kind == PortfolioReturnPointKind::PreFlowBoundary;
                const auto end_is_initial_flow_point =
                        period.end_source.kind == PortfolioReturnPointKind::PostFlowBoundary ||
                        period.end_source.kind == PortfolioReturnPointKind::OpeningEquity;
                const auto start_flow_time_matches =
                        !start_source_is_consistent ||
                        period.start_source.kind != PortfolioReturnPointKind::PostFlowBoundary ||
                        flow_boundaries.at(period.start_source.index).effective_at == period.start_at;
                const auto end_flow_time_matches =
                        !end_source_is_consistent ||
                        period.end_source.kind != PortfolioReturnPointKind::PreFlowBoundary ||
                        flow_boundaries.at(period.end_source.index).effective_at == period.end_at;
                if (period.start_equity.currency_id() != reporting_currency ||
                    period.end_equity.currency_id() != reporting_currency ||
                    !start_source_is_consistent || !end_source_is_consistent ||
                    start_is_terminal_flow_point || end_is_initial_flow_point ||
                    !start_flow_time_matches || !end_flow_time_matches ||
                    (index > 0 && periods.at(index - 1).end_at > period.start_at)) {
                    return false;
                }
            }
            return true;
        }
    };

    /// Structural input errors distinct from a valid but incomplete return series.
    enum class PortfolioReturnError : std::uint8_t {
        InvalidRunMetadata,     ///< Run interval or schedule identity is invalid.
        InvalidFlowBoundary,    ///< Boundary is duplicated, unordered, out of interval, or malformed.
        OutOfOrderObservations, ///< Captured observations are not chronological.
        ArithmeticOutOfRange,   ///< Return cannot be represented as a finite double.
    };

    namespace portfolio_return_detail {

        struct EquityPoint {
            MarketTimestamp at;
            Money equity;
            PortfolioReturnPointSource source;
        };

        [[nodiscard]] inline bool same_currency(const EquityObservation &observation,
                                                const CurrencyId currency) noexcept {
            return observation.is_consistent(currency) &&
                   observation.status == EquityObservationStatus::Complete &&
                   observation.reporting_equity &&
                   observation.reporting_equity->currency_id() == currency;
        }

        [[nodiscard]] inline long double real_amount(const Money amount) noexcept {
            auto value = static_cast<long double>(amount.scaled_units());
            for (int place = 0; place < amount.decimal_places(); ++place) {
                value /= 10.0L;
            }
            return value;
        }

        inline void mark_incomplete(PortfolioReturnSeries &series,
                                    const std::string &code,
                                    const std::string &message) {
            series.status = MetricStatus::Incomplete;
            series.diagnostics.push_back({.code = code, .message = message});
        }

        [[nodiscard]] inline Result<void, PortfolioReturnError> append_period(
                PortfolioReturnSeries &series, const EquityPoint &start, const EquityPoint &finish) {
            using Outcome = Result<void, PortfolioReturnError>;
            if (finish.at < start.at ||
                finish.equity.currency_id() != start.equity.currency_id()) {
                return Outcome::failure(PortfolioReturnError::InvalidFlowBoundary);
            }
            if (finish.at == start.at) {
                if (finish.equity != start.equity) {
                    mark_incomplete(series, "zero-duration-equity-change",
                                    "Equity changed at one timestamp without a measurable return interval.");
                }
                return Outcome::success();
            }
            const auto start_value = real_amount(start.equity);
            const auto end_value = real_amount(finish.equity);
            if (start_value <= 0.0L) {
                mark_incomplete(series, "nonpositive-return-base",
                                "A time-weighted return period needs positive starting equity.");
                return Outcome::success();
            }
            const auto ratio = (end_value / start_value) - 1.0L;
            const auto simple_return = static_cast<double>(ratio);
            if (!std::isfinite(ratio) || !std::isfinite(simple_return)) {
                return Outcome::failure(PortfolioReturnError::ArithmeticOutOfRange);
            }
            series.periods.push_back({.start_at = start.at,
                                      .end_at = finish.at,
                                      .start_equity = start.equity,
                                      .end_equity = finish.equity,
                                      .simple_return = simple_return,
                                      .start_source = start.source,
                                      .end_source = finish.source});
            return Outcome::success();
        }

    } // namespace portfolio_return_detail

    /**
     * @brief Builds simple time-weighted subperiods from captured equity and flow boundaries.
     * @param view Canonical run observations and committed external cash transfers.
     * @param flow_boundaries Caller-provided pre-flow and post-flow valuations.
     * @return A complete or explicitly incomplete source series, or malformed-input error.
     * @throws std::bad_alloc If flow timestamps, periods, or diagnostics need storage.
     *
     * The caller supplies boundary valuations because an equity checkpoint at
     * the same timestamp does not reveal whether it was observed before or
     * after a deposit or withdrawal. Each external-flow timestamp must have
     * exactly one complete boundary. No flow amount is added to or subtracted
     * from equity by this policy.
     */
    [[nodiscard]] inline Result<PortfolioReturnSeries, PortfolioReturnError> make_portfolio_return_series(
            const RunResultView<> &view,
            const std::span<const PortfolioFlowBoundary> flow_boundaries) {
        using Outcome = Result<PortfolioReturnSeries, PortfolioReturnError>;
        if (!view.metadata().is_valid()) {
            return Outcome::failure(PortfolioReturnError::InvalidRunMetadata);
        }
        const auto observations = view.observations();
        auto result = PortfolioReturnSeries{.policy = {.name = "time-weighted-flow-boundaries",
                                                       .version = "1"},
                                            .source_run_id = view.metadata().run_id,
                                            .source_observation_count = observations.size(),
                                            .observation_schedule = view.metadata().observation_schedule,
                                            .reporting_currency = view.metadata().reporting_currency,
                                            .status = MetricStatus::Valid,
                                            .periods = {},
                                            .flow_boundaries = std::vector<PortfolioFlowBoundary>(
                                                    flow_boundaries.begin(), flow_boundaries.end()),
                                            .diagnostics = {}};
        if (!std::ranges::is_sorted(flow_boundaries, {}, &PortfolioFlowBoundary::effective_at) ||
            std::ranges::adjacent_find(flow_boundaries, {}, &PortfolioFlowBoundary::effective_at) !=
                    flow_boundaries.end()) {
            return Outcome::failure(PortfolioReturnError::InvalidFlowBoundary);
        }
        for (std::size_t boundary_index = 0; boundary_index < flow_boundaries.size(); ++boundary_index) {
            const auto &boundary = result.flow_boundaries.at(boundary_index);
            if (boundary.effective_at < view.metadata().simulation_start ||
                boundary.effective_at > view.metadata().simulation_end ||
                boundary.before_flow.effective_at != boundary.effective_at ||
                boundary.after_flow.effective_at != boundary.effective_at ||
                !portfolio_return_detail::same_currency(boundary.before_flow,
                                                        result.reporting_currency) ||
                !portfolio_return_detail::same_currency(boundary.after_flow,
                                                        result.reporting_currency)) {
                return Outcome::failure(PortfolioReturnError::InvalidFlowBoundary);
            }
        }
        if (!std::ranges::is_sorted(observations, {}, &EquityObservation::effective_at)) {
            return Outcome::failure(PortfolioReturnError::OutOfOrderObservations);
        }

        auto flow_times = std::vector<MarketTimestamp>{};
        flow_times.reserve(view.committed_facts().cash_transfers.size());
        for (const auto &transfer : view.committed_facts().cash_transfers) {
            if (transfer.posting_time < view.metadata().simulation_start ||
                transfer.posting_time > view.metadata().simulation_end) {
                return Outcome::failure(PortfolioReturnError::InvalidFlowBoundary);
            }
            flow_times.push_back(transfer.posting_time);
        }
        std::ranges::sort(flow_times);
        flow_times.erase(std::ranges::unique(flow_times).begin(), flow_times.end());
        for (const auto &flow_time : flow_times) {
            const auto boundary = std::ranges::lower_bound(
                    flow_boundaries, flow_time, {}, &PortfolioFlowBoundary::effective_at);
            if (boundary == flow_boundaries.end() || boundary->effective_at != flow_time) {
                portfolio_return_detail::mark_incomplete(
                        result, "flow-boundary-valuations-missing",
                        "An external cash-flow timestamp lacks explicit pre-flow and post-flow equity.");
                return Outcome::success(std::move(result));
            }
        }
        for (const auto &boundary : flow_boundaries) {
            if (!std::ranges::binary_search(flow_times, boundary.effective_at)) {
                return Outcome::failure(PortfolioReturnError::InvalidFlowBoundary);
            }
        }

        if (!view.initial_equity() ||
            !portfolio_return_detail::same_currency(*view.initial_equity(), result.reporting_currency) ||
            view.initial_equity()->effective_at != view.metadata().simulation_start) {
            portfolio_return_detail::mark_incomplete(
                    result, "opening-equity-unavailable",
                    "A complete reporting-currency opening equity observation is required.");
            return Outcome::success(std::move(result));
        }
        if (view.capture_status() != RunCaptureStatus::Complete ||
            view.completion() != SimulationCompletion::Completed) {
            portfolio_return_detail::mark_incomplete(
                    result, "run-capture-incomplete",
                    "Return periods use an aborted or capture-incomplete run prefix.");
        }

        auto anchor = std::optional{portfolio_return_detail::EquityPoint{
                .at = view.initial_equity()->effective_at,
                .equity = *view.initial_equity()->reporting_equity,
                .source = {.kind = PortfolioReturnPointKind::OpeningEquity, .index = 0}}};
        auto observation = observations.begin();
        const auto process_observation_group = [&](auto &cursor)
                -> std::optional<PortfolioReturnError> {
            if (cursor == observations.end()) {
                return std::nullopt;
            }
            const auto group_time = cursor->effective_at;
            auto group_end = cursor;
            const auto *last_sample = std::addressof(*cursor);
            auto sample_index = static_cast<std::size_t>(cursor - observations.begin());
            auto last_sample_index = sample_index;
            auto group_has_gap = false;
            while (group_end != observations.end() && group_end->effective_at == group_time) {
                last_sample = std::addressof(*group_end);
                last_sample_index = sample_index;
                if (!portfolio_return_detail::same_currency(*group_end, result.reporting_currency)) {
                    group_has_gap = true;
                }
                ++group_end;
                ++sample_index;
            }
            if (group_has_gap) {
                portfolio_return_detail::mark_incomplete(
                        result, "incomplete-equity-observation",
                        "An incomplete or incompatible observation occurred in this timestamp group.");
                anchor.reset();
            }
            const auto &last = *last_sample;
            if (!portfolio_return_detail::same_currency(last, result.reporting_currency)) {
                anchor.reset();
                cursor = group_end;
                return std::nullopt;
            }
            const auto point = portfolio_return_detail::EquityPoint{
                    .at = last.effective_at,
                    .equity = *last.reporting_equity,
                    .source = {.kind = PortfolioReturnPointKind::ScheduledObservation,
                               .index = last_sample_index}};
            if (anchor && !group_has_gap) {
                const auto appended = portfolio_return_detail::append_period(result, *anchor, point);
                if (!appended) {
                    return appended.error();
                }
            }
            anchor = point;
            cursor = group_end;
            return std::nullopt;
        };
        for (std::size_t boundary_index = 0; boundary_index < flow_boundaries.size(); ++boundary_index) {
            const auto &boundary = result.flow_boundaries.at(boundary_index);
            while (observation != observations.end() &&
                   observation->effective_at < boundary.effective_at) {
                const auto failure = process_observation_group(observation);
                if (failure) {
                    return Outcome::failure(*failure);
                }
            }
            while (observation != observations.end() &&
                   observation->effective_at == boundary.effective_at) {
                const auto &sample = *observation;
                if (!portfolio_return_detail::same_currency(sample, result.reporting_currency)) {
                    portfolio_return_detail::mark_incomplete(
                            result, "incomplete-equity-observation",
                            "An incomplete observation occurred at an external-flow timestamp.");
                } else if (*sample.reporting_equity != *boundary.before_flow.reporting_equity &&
                           *sample.reporting_equity != *boundary.after_flow.reporting_equity) {
                    portfolio_return_detail::mark_incomplete(
                            result, "ambiguous-same-time-flow-observation",
                            "A same-time sample matches neither explicit flow-boundary valuation.");
                }
                ++observation;
            }
            const auto before = portfolio_return_detail::EquityPoint{
                    .at = boundary.effective_at,
                    .equity = *boundary.before_flow.reporting_equity,
                    .source = {.kind = PortfolioReturnPointKind::PreFlowBoundary,
                               .index = boundary_index}};
            if (anchor) {
                const auto before_result = portfolio_return_detail::append_period(result, *anchor, before);
                if (!before_result) {
                    return Outcome::failure(before_result.error());
                }
            }
            anchor = portfolio_return_detail::EquityPoint{
                    .at = boundary.effective_at,
                    .equity = *boundary.after_flow.reporting_equity,
                    .source = {.kind = PortfolioReturnPointKind::PostFlowBoundary,
                               .index = boundary_index}};
        }
        while (observation != observations.end()) {
            const auto failure = process_observation_group(observation);
            if (failure) {
                return Outcome::failure(*failure);
            }
        }
        if (view.completion() == SimulationCompletion::Completed &&
            (!anchor || anchor->at != view.metadata().simulation_end)) {
            portfolio_return_detail::mark_incomplete(
                    result, "run-end-equity-unavailable",
                    "No complete equity checkpoint represents the configured run end.");
        }
        if (!result.is_consistent()) {
            return Outcome::failure(PortfolioReturnError::InvalidRunMetadata);
        }
        return Outcome::success(std::move(result));
    }

    /// Default compile-time policy that builds returns from explicit flow boundaries.
    class TimeWeightedPortfolioReturnPolicy {
    public:
        /**
         * @brief Computes a flow-adjusted period series from immutable run evidence.
         * @param view Canonical run observations and committed cash transfers.
         * @param flow_boundaries Explicit valuations surrounding each flow group.
         * @return Complete or incomplete source series, or a malformed-input error.
         * @throws std::bad_alloc If flow timestamps or return periods need storage.
         */
        [[nodiscard]] static Result<PortfolioReturnSeries, PortfolioReturnError> calculate(
                const RunResultView<> &view,
                const std::span<const PortfolioFlowBoundary> flow_boundaries) {
            return make_portfolio_return_series(view, flow_boundaries);
        }
    };

} // namespace orvyquant

#endif
