#ifndef ORVYQUANT_DOMAIN_LATENCY_INTERVALS_HPP
#define ORVYQUANT_DOMAIN_LATENCY_INTERVALS_HPP

#include "orvyquant/domain/headers/replay/latency_profile.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// How an interval with only a strategy-side receive timestamp is handled.
    enum class ReceiveTimeOnlyPolicy : std::uint8_t {
        Reject,
        ApproximateStrategyVisibility,
    };

    /// Provenance of the duration and end time selected by the interval resolver.
    enum class LatencyIntervalSource : std::uint8_t {
        Observed,
        DerivedFromTimestamps,
        ConfiguredDuration,
        ReceiveTimeOnlyApproximation,
    };

    /// Typed failures from timing resolution and run-capability validation.
    enum class LatencyIntervalError : std::uint8_t {
        InvalidStage,
        InvalidEndpoint,
        MissingTimestamp,
        MissingConfiguredDuration,
        EndpointMismatch,
        IncompatibleClocks,
        UncertainObservedInterval,
        NegativeObservedDuration,
        TimestampOutOfRange,
        ReceiveApproximationUnsupported,
        VenueTimeStateUnavailable,
    };

    /** @brief Input evidence and selected assumptions for one named stage interval.
     * @details A configured duration is used only when `start` is present and
     * `end` is absent. It is never used to back-solve an unknown start.
     */
    struct LatencyIntervalRequest {
        LatencyStage stage{LatencyStage::MarketDataDelivery}; ///< Profile stage being resolved.
        LatencyEndpoint start_endpoint{LatencyEndpoint::MarketDataSource}; ///< Required semantic start boundary.
        LatencyEndpoint end_endpoint{LatencyEndpoint::StrategyReceive}; ///< Required semantic end boundary.
        std::optional<LatencyTimestamp> start; ///< Observed or previously derived start, if supplied.
        std::optional<LatencyTimestamp> end; ///< Observed end, if supplied.
        std::optional<LatencyDuration> configured_duration; ///< Used only to derive a missing end.
        ReceiveTimeOnlyPolicy receive_time_only{ReceiveTimeOnlyPolicy::Reject}; ///< Explicit end-only behavior.
        bool venue_time_state_available{}; ///< Caller-declared availability of venue-time state.
        bool venue_time_state_required{}; ///< Whether the selected model requires that state.
    };

    /** @brief Resolved interval endpoints, duration provenance, and capability status.
     * @details `duration` is empty for the receive-time-only approximation. Its
     * end anchors strategy visibility but does not describe venue-time state.
     */
    struct ResolvedLatencyInterval {
        LatencyStage stage; ///< Resolved profile stage.
        LatencyEndpoint start_endpoint; ///< Semantic start boundary.
        LatencyEndpoint end_endpoint; ///< Semantic end boundary.
        std::optional<LatencyTimestamp> start; ///< Empty when the start was not observed.
        LatencyTimestamp end; ///< Observed or checked derived end timestamp.
        std::optional<LatencyDuration> duration; ///< Empty when only receive time is known.
        std::optional<TimestampUncertainty> duration_uncertainty; ///< Conservative hard bound when known.
        LatencyIntervalSource source; ///< Observed, configured-derived, or receive-only assumption.
        bool venue_time_state_available{}; ///< Whether this result has venue-side state support.
    };

    /**
     * @brief Resolves observed endpoints before applying configured latency.
     * @details Compatible observed endpoint times are used once. A configured
     * duration derives only a missing end. Receive-only approximation is opt-in
     * and is rejected when the selected model requires venue-time state.
     */
    class ObservedFirstLatencyIntervalResolver {
    public:
        /**
         * @brief Resolves one interval without modifying the supplied evidence.
         * @param request Stage boundaries, timestamps, profile duration, and capability needs.
         * @return The resolved interval or a typed validation/timing failure.
         */
        [[nodiscard]] static Result<ResolvedLatencyInterval, LatencyIntervalError> resolve(
                const LatencyIntervalRequest &request) noexcept {
            if (!valid_stage(request.stage)) {
                return failure(LatencyIntervalError::InvalidStage);
            }
            if (!valid_endpoint(request.start_endpoint) || !valid_endpoint(request.end_endpoint)) {
                return failure(LatencyIntervalError::InvalidEndpoint);
            }
            if (request.venue_time_state_required && !request.venue_time_state_available) {
                return failure(LatencyIntervalError::VenueTimeStateUnavailable);
            }
            if (!request.start && !request.end) {
                return failure(LatencyIntervalError::MissingTimestamp);
            }
            if (request.start && request.start->endpoint != request.start_endpoint) {
                return failure(LatencyIntervalError::EndpointMismatch);
            }
            if (request.end && request.end->endpoint != request.end_endpoint) {
                return failure(LatencyIntervalError::EndpointMismatch);
            }
            if (request.start && request.end) {
                return from_observed_endpoints(request);
            }
            if (request.start) {
                return from_configured_duration(request);
            }
            return from_receive_time(request);
        }

    private:
        [[nodiscard]] static Result<ResolvedLatencyInterval, LatencyIntervalError> failure(
                const LatencyIntervalError error) noexcept {
            return Result<ResolvedLatencyInterval, LatencyIntervalError>::failure(error);
        }

        [[nodiscard]] static bool valid_stage(const LatencyStage stage) noexcept {
            switch (stage) {
            case LatencyStage::MarketDataDelivery:
            case LatencyStage::StrategyProcessing:
            case LatencyStage::InternalOrderHandling:
            case LatencyStage::OutboundRoute:
            case LatencyStage::VenueHandling:
            case LatencyStage::ReportDelivery:
                return true;
            }
            return false;
        }

        [[nodiscard]] static bool valid_endpoint(const LatencyEndpoint endpoint) noexcept {
            switch (endpoint) {
            case LatencyEndpoint::MarketDataSource:
            case LatencyEndpoint::ConsumerReceive:
            case LatencyEndpoint::StrategyReceive:
            case LatencyEndpoint::StrategyDecisionReady:
            case LatencyEndpoint::OrderSent:
            case LatencyEndpoint::VenueReceived:
            case LatencyEndpoint::OrderEffective:
            case LatencyEndpoint::ReportCreated:
            case LatencyEndpoint::StrategyVisible:
                return true;
            }
            return false;
        }

        [[nodiscard]] static bool valid_clock(const LatencyTimestamp &timestamp) noexcept {
            return timestamp.clock_id != ClockId{} &&
                   (timestamp.clock_quality == ClockQuality::ClockLocal ||
                    timestamp.clock_quality == ClockQuality::CommonEpoch);
        }

        [[nodiscard]] static Result<ResolvedLatencyInterval, LatencyIntervalError>
        from_observed_endpoints(const LatencyIntervalRequest &request) noexcept {
            if (!request.start.has_value() || !request.end.has_value()) {
                return failure(LatencyIntervalError::MissingTimestamp);
            }
            const auto start = request.start.value_or(LatencyTimestamp{});
            const auto end = request.end.value_or(LatencyTimestamp{});
            switch (compare_latency_timestamps(start, end)) {
            case TimestampOrder::Before:
            case TimestampOrder::Same:
                break;
            case TimestampOrder::After:
                return failure(LatencyIntervalError::NegativeObservedDuration);
            case TimestampOrder::IncompatibleClocks:
                return failure(LatencyIntervalError::IncompatibleClocks);
            case TimestampOrder::Ambiguous:
            case TimestampOrder::StatisticalUncertainty:
                return failure(LatencyIntervalError::UncertainObservedInterval);
            case TimestampOrder::ArithmeticOutOfRange:
                return failure(LatencyIntervalError::TimestampOutOfRange);
            }
            const auto duration = checked_difference(start.time, end.time);
            const auto uncertainty = combined_uncertainty(start.uncertainty, end.uncertainty);
            if (!duration || !uncertainty) {
                return failure(LatencyIntervalError::TimestampOutOfRange);
            }
            const auto source = start.provenance == TimestampProvenance::Observed &&
                                        end.provenance == TimestampProvenance::Observed
                                    ? LatencyIntervalSource::Observed
                                    : LatencyIntervalSource::DerivedFromTimestamps;
            return Result<ResolvedLatencyInterval, LatencyIntervalError>::success(
                    ResolvedLatencyInterval{.stage = request.stage,
                                            .start_endpoint = request.start_endpoint,
                                            .end_endpoint = request.end_endpoint,
                                            .start = start,
                                            .end = end,
                                            .duration = duration,
                                            .duration_uncertainty = uncertainty,
                                            .source = source,
                                            .venue_time_state_available =
                                                    request.venue_time_state_available});
        }

        [[nodiscard]] static Result<ResolvedLatencyInterval, LatencyIntervalError>
        from_configured_duration(const LatencyIntervalRequest &request) noexcept {
            if (!request.start.has_value()) {
                return failure(LatencyIntervalError::MissingTimestamp);
            }
            if (!request.configured_duration.has_value()) {
                return failure(LatencyIntervalError::MissingConfiguredDuration);
            }
            const auto start = request.start.value_or(LatencyTimestamp{});
            if (!valid_clock(start)) {
                return failure(LatencyIntervalError::IncompatibleClocks);
            }
            const auto duration = request.configured_duration.value_or(LatencyDuration::zero());
            const auto end_time = add_latency(start.time, duration);
            if (!end_time) {
                return failure(LatencyIntervalError::TimestampOutOfRange);
            }
            const LatencyTimestamp end{.time = *end_time,
                                       .clock_id = start.clock_id,
                                       .endpoint = request.end_endpoint,
                                       .clock_quality = start.clock_quality,
                                       .provenance = TimestampProvenance::Derived,
                                       .uncertainty = start.uncertainty};
            return Result<ResolvedLatencyInterval, LatencyIntervalError>::success(
                    ResolvedLatencyInterval{.stage = request.stage,
                                            .start_endpoint = request.start_endpoint,
                                            .end_endpoint = request.end_endpoint,
                                            .start = start,
                                            .end = end,
                                            .duration = duration,
                                            .duration_uncertainty = TimestampUncertainty::hard_bound(
                                                    LatencyDuration::zero()),
                                            .source = LatencyIntervalSource::ConfiguredDuration,
                                            .venue_time_state_available =
                                                    request.venue_time_state_available});
        }

        [[nodiscard]] static Result<ResolvedLatencyInterval, LatencyIntervalError>
        from_receive_time(const LatencyIntervalRequest &request) noexcept {
            if (!request.end.has_value()) {
                return failure(LatencyIntervalError::MissingTimestamp);
            }
            const auto end = request.end.value_or(LatencyTimestamp{});
            if (!valid_clock(end)) {
                return failure(LatencyIntervalError::IncompatibleClocks);
            }
            const bool receive_endpoint = end.endpoint == LatencyEndpoint::ConsumerReceive ||
                                          end.endpoint == LatencyEndpoint::StrategyReceive ||
                                          end.endpoint == LatencyEndpoint::StrategyVisible;
            if (request.receive_time_only != ReceiveTimeOnlyPolicy::ApproximateStrategyVisibility ||
                !receive_endpoint) {
                return failure(LatencyIntervalError::ReceiveApproximationUnsupported);
            }
            if (request.venue_time_state_required) {
                return failure(LatencyIntervalError::VenueTimeStateUnavailable);
            }
            return Result<ResolvedLatencyInterval, LatencyIntervalError>::success(
                    ResolvedLatencyInterval{.stage = request.stage,
                                            .start_endpoint = request.start_endpoint,
                                            .end_endpoint = request.end_endpoint,
                                            .start = std::nullopt,
                                            .end = end,
                                            .duration = std::nullopt,
                                            .duration_uncertainty = std::nullopt,
                                            .source =
                                                    LatencyIntervalSource::ReceiveTimeOnlyApproximation,
                                            .venue_time_state_available = false});
        }

        [[nodiscard]] static std::optional<LatencyDuration> checked_difference(
                const MarketTimestamp start, const MarketTimestamp end) noexcept {
            const auto start_ns = start.time_since_epoch().count();
            const auto end_ns = end.time_since_epoch().count();
            if (end_ns < start_ns ||
                (start_ns < 0 && end_ns > std::numeric_limits<std::int64_t>::max() + start_ns)) {
                return std::nullopt;
            }
            return LatencyDuration::from_nanoseconds(end_ns - start_ns);
        }

        [[nodiscard]] static std::optional<TimestampUncertainty> combined_uncertainty(
                const TimestampUncertainty &start, const TimestampUncertainty &end) noexcept {
            if (start.kind() != TimestampUncertaintyKind::HardBound ||
                end.kind() != TimestampUncertaintyKind::HardBound) {
                return std::nullopt;
            }
            const auto start_bound = start.magnitude().count();
            const auto end_bound = end.magnitude().count();
            if (start_bound > std::numeric_limits<std::int64_t>::max() - end_bound) {
                return std::nullopt;
            }
            const auto combined = LatencyDuration::from_nanoseconds(start_bound + end_bound);
            if (!combined) {
                return std::nullopt;
            }
            return TimestampUncertainty::hard_bound(*combined);
        }
    };

    static_assert(std::is_trivially_copyable_v<LatencyIntervalRequest>);
    static_assert(std::is_trivially_copyable_v<ResolvedLatencyInterval>);

} // namespace orvyquant

#endif
