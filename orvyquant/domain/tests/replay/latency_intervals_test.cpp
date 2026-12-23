#include "orvyquant/concepts/headers/concepts.hpp"

#include <cstdio>
#include <cstdint>
#include <optional>

namespace {

    using namespace orvyquant;

    static_assert(LatencyIntervalResolutionPolicy<ObservedFirstLatencyIntervalResolver>);

    LatencyTimestamp timestamp(const std::int64_t nanoseconds,
                               const LatencyEndpoint endpoint,
                               const TimestampUncertainty uncertainty =
                                       TimestampUncertainty::hard_bound(LatencyDuration::zero()),
                               const TimestampProvenance provenance = TimestampProvenance::Observed,
                               const ClockId clock = static_cast<ClockId>(1)) {
        return LatencyTimestamp{.time = MarketTimestamp{std::chrono::nanoseconds{nanoseconds}},
                                .clock_id = clock,
                                .endpoint = endpoint,
                                .clock_quality = ClockQuality::CommonEpoch,
                                .provenance = provenance,
                                .uncertainty = uncertainty};
    }

    LatencyIntervalRequest request() {
        LatencyIntervalRequest result{};
        result.stage = LatencyStage::MarketDataDelivery;
        result.start_endpoint = LatencyEndpoint::MarketDataSource;
        result.end_endpoint = LatencyEndpoint::StrategyReceive;
        return result;
    }

    LatencyDuration duration(const std::int64_t nanoseconds) {
        return LatencyDuration::from_nanoseconds(nanoseconds).value_or(LatencyDuration::zero());
    }

    // NOLINTNEXTLINE(bugprone-exception-escape): error() is called only for the error alternative.
    bool has_error(const Result<ResolvedLatencyInterval, LatencyIntervalError> &result,
                   const LatencyIntervalError expected) noexcept {
        return !result && result.error() == expected;
    }

    // NOLINTNEXTLINE(bugprone-exception-escape): value() is called only for the success alternative.
    const ResolvedLatencyInterval *success_value(
            const Result<ResolvedLatencyInterval, LatencyIntervalError> &result) noexcept {
        if (!result.has_value()) {
            return nullptr;
        }
        // NOLINTNEXTLINE(bugprone-exception-escape): has_value() guards this access.
        return &result.value();
    }

    /** Observed endpoint pairs are counted once and override configured duration. */
    bool observed_interval_is_used_without_adding_profile_duration() noexcept {
        auto input = request();
        input.start = timestamp(1'000, input.start_endpoint);
        input.end = timestamp(5'000, input.end_endpoint);
        input.configured_duration = duration(900);
        const auto resolved = ObservedFirstLatencyIntervalResolver::resolve(input);
        const auto *interval = success_value(resolved);
        if (interval == nullptr) {
            return false;
        }
        const bool observed_pair = interval->source == LatencyIntervalSource::Observed &&
                                   interval->duration &&
                                   interval->duration->value().count() == 4'000 &&
                                   interval->duration_uncertainty &&
                                   interval->duration_uncertainty->magnitude().count() == 0;
        input.end->provenance = TimestampProvenance::Derived;
        const auto derived = ObservedFirstLatencyIntervalResolver::resolve(input);
        const auto *derived_interval = success_value(derived);
        if (!observed_pair || derived_interval == nullptr ||
            derived_interval->source != LatencyIntervalSource::DerivedFromTimestamps) {
            return false;
        }
        input.venue_time_state_required = true;
        return has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                         LatencyIntervalError::VenueTimeStateUnavailable);
    }

    /** A missing end uses configured duration from the known start, never back-solving. */
    bool configured_duration_derives_only_a_missing_end() noexcept {
        auto input = request();
        input.start = timestamp(1'000, input.start_endpoint);
        input.configured_duration = duration(4'000);
        const auto resolved = ObservedFirstLatencyIntervalResolver::resolve(input);
        const auto *interval = success_value(resolved);
        if (interval == nullptr || !interval->start.has_value()) {
            return false;
        }
        const auto start = interval->start.value_or(LatencyTimestamp{});
        if (start.time.time_since_epoch().count() != 1'000 ||
            interval->end.time.time_since_epoch().count() != 5'000 ||
            interval->end.provenance != TimestampProvenance::Derived ||
            interval->source != LatencyIntervalSource::ConfiguredDuration) {
            return false;
        }
        input.start.reset();
        input.end = timestamp(5'000, input.end_endpoint);
        input.receive_time_only = ReceiveTimeOnlyPolicy::Reject;
        return has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                         LatencyIntervalError::ReceiveApproximationUnsupported);
    }

    /** Receive-only timing is opt-in and cannot claim venue-time state. */
    bool receive_only_timing_requires_an_explicit_approximation() noexcept {
        auto input = request();
        input.end = timestamp(5'000, input.end_endpoint);
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::ReceiveApproximationUnsupported)) {
            return false;
        }
        input.receive_time_only = ReceiveTimeOnlyPolicy::ApproximateStrategyVisibility;
        input.venue_time_state_available = true;
        const auto approximate = ObservedFirstLatencyIntervalResolver::resolve(input);
        const auto *interval = success_value(approximate);
        if (interval == nullptr) {
            return false;
        }
        if (interval->source !=
                                    LatencyIntervalSource::ReceiveTimeOnlyApproximation ||
            interval->duration || interval->venue_time_state_available) {
            return false;
        }
        input.venue_time_state_required = true;
        return has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                         LatencyIntervalError::VenueTimeStateUnavailable);
    }

    /** Incompatible clocks and uncertain ordering fail instead of inventing an interval. */
    bool invalid_observed_timing_is_rejected() noexcept {
        auto input = request();
        input.start = timestamp(1'000, input.start_endpoint, TimestampUncertainty::unknown());
        input.end = timestamp(5'000, input.end_endpoint);
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::UncertainObservedInterval)) {
            return false;
        }
        input.start = timestamp(1'000, input.start_endpoint, TimestampUncertainty::hard_bound(
                                                                      LatencyDuration::zero()),
                                TimestampProvenance::Observed, static_cast<ClockId>(1));
        input.start->clock_quality = ClockQuality::ClockLocal;
        input.end = timestamp(5'000, input.end_endpoint, TimestampUncertainty::hard_bound(
                                                                    LatencyDuration::zero()),
                              TimestampProvenance::Observed, static_cast<ClockId>(2));
        input.end->clock_quality = ClockQuality::ClockLocal;
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::IncompatibleClocks)) {
            return false;
        }
        input.end = timestamp(500, input.end_endpoint);
        return has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                         LatencyIntervalError::NegativeObservedDuration);
    }

    /** Timestamp overflow and endpoint mismatches remain typed failures. */
    bool boundaries_and_endpoint_identity_are_checked() noexcept {
        auto input = request();
        input.start = timestamp(INT64_MAX, input.start_endpoint);
        input.configured_duration = duration(1);
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::TimestampOutOfRange)) {
            return false;
        }
        input.start = timestamp(INT64_MIN, input.start_endpoint);
        input.end = timestamp(INT64_MAX, input.end_endpoint);
        input.configured_duration.reset();
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::TimestampOutOfRange)) {
            return false;
        }
        input.start.reset();
        input.end = timestamp(5'000, LatencyEndpoint::ReportCreated);
        input.receive_time_only = ReceiveTimeOnlyPolicy::ApproximateStrategyVisibility;
        if (!has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                       LatencyIntervalError::EndpointMismatch)) {
            return false;
        }
        input.end.reset();
        return has_error(ObservedFirstLatencyIntervalResolver::resolve(input),
                         LatencyIntervalError::MissingTimestamp);
    }

} // namespace

int main() {
    const bool observed = observed_interval_is_used_without_adding_profile_duration();
    const bool derived = configured_duration_derives_only_a_missing_end();
    const bool receive_only = receive_only_timing_requires_an_explicit_approximation();
    const bool rejected = invalid_observed_timing_is_rejected();
    const bool boundaries = boundaries_and_endpoint_identity_are_checked();
    if (!observed || !derived || !receive_only || !rejected || !boundaries) {
        std::fputs("Observed-first latency interval contract failed\n", stderr);
    }
    return observed && derived && receive_only && rejected && boundaries ? 0 : 1;
}
