#include "orvyquant/domain/headers/common/latency_time.hpp"

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace {

    using namespace std::chrono_literals;
    using orvyquant::ClockId;
    using orvyquant::ClockQuality;
    using orvyquant::LatencyDuration;
    using orvyquant::LatencyEndpoint;
    using orvyquant::LatencyTimestamp;
    using orvyquant::TimestampOrder;
    using orvyquant::TimestampProvenance;
    using orvyquant::TimestampUncertainty;
    using orvyquant::add_latency;
    using orvyquant::compare_latency_timestamps;
    using orvyquant::subtract_latency;
    using orvyquant::MarketTimestamp;

    static_assert(std::is_trivially_copyable_v<LatencyDuration>);
    static_assert(std::is_trivially_copyable_v<LatencyTimestamp>);

    bool durations_require_nonnegative_exact_nanoseconds() {
        const auto zero = LatencyDuration::from_nanoseconds(0);
        const auto negative = LatencyDuration::from_nanoseconds(-1);
        const auto exact_nanoseconds = LatencyDuration::from_duration(17ns);
        const auto exact_subunit_multiple = LatencyDuration::from_duration(
                std::chrono::duration<std::int64_t, std::pico>{3'000});
        const auto fractional_nanosecond = LatencyDuration::from_duration(
                std::chrono::duration<std::int64_t, std::pico>{2'500});
        const auto negative_duration = LatencyDuration::from_duration(-1us);
        const auto overflow = LatencyDuration::from_duration(
                std::chrono::milliseconds{std::numeric_limits<std::int64_t>::max()});
        return zero && zero->value() == 0ns && !negative && exact_nanoseconds &&
               exact_nanoseconds->value() == 17ns && exact_subunit_multiple &&
               exact_subunit_multiple->value() == 3ns && !fractional_nanosecond &&
               !negative_duration && !overflow;
    }

    bool timestamp_arithmetic_checks_both_limits() {
        constexpr auto maximum = MarketTimestamp::max();
        constexpr auto minimum = MarketTimestamp::min();
        constexpr auto five = LatencyDuration::from_nanoseconds(5).value_or(LatencyDuration::zero());
        constexpr auto one = LatencyDuration::from_nanoseconds(1).value_or(LatencyDuration::zero());
        constexpr auto max_minus_five = maximum - 5ns;
        constexpr auto min_plus_five = minimum + 5ns;
        const auto reaches_max = add_latency(max_minus_five, five);
        const auto exceeds_max = add_latency(
                max_minus_five, LatencyDuration::from_nanoseconds(6).value_or(LatencyDuration::zero()));
        const auto reaches_min = subtract_latency(min_plus_five, five);
        const auto below_min = subtract_latency(
                min_plus_five, LatencyDuration::from_nanoseconds(6).value_or(LatencyDuration::zero()));
        const auto negative_epoch = add_latency(MarketTimestamp{-5ns}, five);
        return reaches_max == maximum && !exceeds_max && reaches_min == minimum &&
               !below_min && negative_epoch == MarketTimestamp{0ns} &&
               subtract_latency(minimum, LatencyDuration::zero()) == minimum &&
               add_latency(maximum, LatencyDuration::zero()) == maximum &&
               !add_latency(maximum, one);
    }

    LatencyTimestamp observed(const std::int64_t at, const ClockId clock,
                              const ClockQuality quality, const TimestampUncertainty uncertainty) {
        return LatencyTimestamp{.time = MarketTimestamp{std::chrono::nanoseconds{at}},
                                .clock_id = clock,
                                .endpoint = LatencyEndpoint::ConsumerReceive,
                                .clock_quality = quality,
                                .provenance = TimestampProvenance::Observed,
                                .uncertainty = uncertainty};
    }

    bool timestamp_comparison_requires_declared_clock_and_uncertainty() {
        const auto exact = TimestampUncertainty::hard_bound(
                LatencyDuration::zero());
        const auto bound = TimestampUncertainty::hard_bound(
                LatencyDuration::from_nanoseconds(1).value_or(LatencyDuration::zero()));
        const auto unknown = TimestampUncertainty::unknown();
        const auto statistical = TimestampUncertainty::statistical_estimate(
                LatencyDuration::from_nanoseconds(1).value_or(LatencyDuration::zero()), 9'950);
        if (!statistical) {
            return false;
        }
        const auto same_clock_before = observed(100, static_cast<ClockId>(1),
                                                ClockQuality::ClockLocal, bound);
        const auto same_clock_after = observed(103, static_cast<ClockId>(1),
                                               ClockQuality::ClockLocal, bound);
        const auto same_clock_overlap = observed(102, static_cast<ClockId>(1),
                                                 ClockQuality::ClockLocal, bound);
        const auto different_clock = observed(103, static_cast<ClockId>(2),
                                              ClockQuality::ClockLocal, exact);
        const auto common_epoch_before = observed(100, static_cast<ClockId>(1),
                                                  ClockQuality::CommonEpoch, bound);
        const auto aligned_clock = observed(103, static_cast<ClockId>(2),
                                            ClockQuality::CommonEpoch, exact);
        const auto unknown_bound = observed(103, static_cast<ClockId>(1),
                                            ClockQuality::ClockLocal, unknown);
        const auto unknown_quality = observed(103, static_cast<ClockId>(1),
                                              ClockQuality::Unknown, exact);
        const auto zero_clock = observed(103, static_cast<ClockId>(0),
                                         ClockQuality::CommonEpoch, exact);
        const auto statistical_bound = observed(103, static_cast<ClockId>(1),
                                                ClockQuality::ClockLocal, statistical.value());
        return compare_latency_timestamps(same_clock_before, same_clock_after) == TimestampOrder::Before &&
               compare_latency_timestamps(same_clock_after, same_clock_before) == TimestampOrder::After &&
               compare_latency_timestamps(same_clock_before, same_clock_overlap) == TimestampOrder::Ambiguous &&
               compare_latency_timestamps(same_clock_before, different_clock) == TimestampOrder::IncompatibleClocks &&
               compare_latency_timestamps(common_epoch_before, aligned_clock) == TimestampOrder::Before &&
               compare_latency_timestamps(same_clock_before, unknown_bound) == TimestampOrder::Ambiguous &&
               compare_latency_timestamps(same_clock_before, unknown_quality) ==
                       TimestampOrder::IncompatibleClocks &&
               compare_latency_timestamps(same_clock_before, zero_clock) ==
                       TimestampOrder::IncompatibleClocks &&
               compare_latency_timestamps(same_clock_before, statistical_bound) ==
                       TimestampOrder::StatisticalUncertainty &&
               compare_latency_timestamps(same_clock_before, same_clock_before) == TimestampOrder::Ambiguous &&
               compare_latency_timestamps(observed(100, static_cast<ClockId>(1),
                                                   ClockQuality::ClockLocal, exact),
                                          observed(100, static_cast<ClockId>(1),
                                                   ClockQuality::ClockLocal, exact)) == TimestampOrder::Same &&
               compare_latency_timestamps(observed(std::numeric_limits<std::int64_t>::max(),
                                                   static_cast<ClockId>(1), ClockQuality::ClockLocal, bound),
                                          same_clock_before) == TimestampOrder::ArithmeticOutOfRange &&
               !TimestampUncertainty::statistical_estimate(
                       LatencyDuration::zero(), 10'001);
    }

} // namespace

int main() {
    const bool durations_valid = durations_require_nonnegative_exact_nanoseconds();
    const bool arithmetic_valid = timestamp_arithmetic_checks_both_limits();
    const bool comparisons_valid = timestamp_comparison_requires_declared_clock_and_uncertainty();
    if (!durations_valid) {
        std::fputs("Latency duration conversion check failed\n", stderr);
    }
    if (!arithmetic_valid) {
        std::fputs("Checked timestamp arithmetic check failed\n", stderr);
    }
    if (!comparisons_valid) {
        std::fputs("Clock and uncertainty comparison check failed\n", stderr);
    }
    return durations_valid && arithmetic_valid && comparisons_valid ? 0 : 1;
}
