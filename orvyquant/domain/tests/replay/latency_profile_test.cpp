#include "orvyquant/concepts/headers/concepts.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>

namespace {

    using orvyquant::FixedLatencyProfile;
    using orvyquant::LatencyDuration;
    using orvyquant::LatencyProfile;
    using orvyquant::LatencyProfileId;
    using orvyquant::LatencyProfileKind;
    using orvyquant::LatencyStage;
    using orvyquant::LatencyStageDurations;
    using orvyquant::ZeroLatencyProfile;

    struct InvalidLatencyProfile {};

    static_assert(LatencyProfile<ZeroLatencyProfile>);
    static_assert(LatencyProfile<FixedLatencyProfile>);
    static_assert(!LatencyProfile<InvalidLatencyProfile>);

    constexpr LatencyStageDurations fixed_durations{
            .market_data_delivery = LatencyDuration::from_nanoseconds(1).value_or(LatencyDuration::zero()),
            .strategy_processing = LatencyDuration::from_nanoseconds(2).value_or(LatencyDuration::zero()),
            .internal_order_handling = LatencyDuration::from_nanoseconds(3).value_or(LatencyDuration::zero()),
            .outbound_route = LatencyDuration::from_nanoseconds(4).value_or(LatencyDuration::zero()),
            .venue_handling = LatencyDuration::from_nanoseconds(5).value_or(LatencyDuration::zero()),
            .report_delivery = LatencyDuration::from_nanoseconds(6).value_or(LatencyDuration::zero()),
    };

    bool zero_latency_is_named_default_for_every_stage() {
        constexpr std::array stages{
                LatencyStage::MarketDataDelivery,
                LatencyStage::StrategyProcessing,
                LatencyStage::InternalOrderHandling,
                LatencyStage::OutboundRoute,
                LatencyStage::VenueHandling,
                LatencyStage::ReportDelivery,
        };
        for (const auto stage : stages) {
            const auto selected = ZeroLatencyProfile::duration(stage);
            if (!selected || selected->value().count() != 0) {
                return false;
            }
        }
        const auto &metadata = ZeroLatencyProfile::metadata();
        return metadata.profile_id == LatencyProfileId{} && metadata.version == 1 &&
               metadata.kind == LatencyProfileKind::ZeroLatency;
    }

    bool fixed_profile_preserves_stage_values_and_identity() {
        constexpr auto profile_id = static_cast<LatencyProfileId>(42);
        const auto profile = FixedLatencyProfile::create(profile_id, 3, fixed_durations);
        if (!profile) {
            return false;
        }
        constexpr std::array expected{
                std::int64_t{1}, std::int64_t{2}, std::int64_t{3},
                std::int64_t{4}, std::int64_t{5}, std::int64_t{6},
        };
        constexpr std::array stages{
                LatencyStage::MarketDataDelivery,
                LatencyStage::StrategyProcessing,
                LatencyStage::InternalOrderHandling,
                LatencyStage::OutboundRoute,
                LatencyStage::VenueHandling,
                LatencyStage::ReportDelivery,
        };
        for (std::size_t index = 0; index < stages.size(); ++index) {
            const auto selected = profile->duration(stages.at(index));
            if (!selected || selected->value().count() != expected.at(index)) {
                return false;
            }
        }
        const auto &metadata = profile->metadata();
        return metadata.profile_id == profile_id && metadata.version == 3 &&
               metadata.kind == LatencyProfileKind::FixedDuration &&
               metadata.durations.report_delivery.value().count() == 6;
    }

    bool fixed_profile_rejects_reserved_identity_and_version() {
        return !FixedLatencyProfile::create(LatencyProfileId{}, 1, fixed_durations) &&
               !FixedLatencyProfile::create(static_cast<LatencyProfileId>(2), 0, fixed_durations);
    }

} // namespace

int main() {
    const bool default_valid = zero_latency_is_named_default_for_every_stage();
    const bool fixed_valid = fixed_profile_preserves_stage_values_and_identity();
    const bool validation_valid = fixed_profile_rejects_reserved_identity_and_version();
    if (!default_valid) {
        std::fputs("Zero latency profile check failed\n", stderr);
    }
    if (!fixed_valid) {
        std::fputs("Fixed latency profile check failed\n", stderr);
    }
    if (!validation_valid) {
        std::fputs("Fixed latency profile identity validation failed\n", stderr);
    }
    return default_valid && fixed_valid && validation_valid ? 0 : 1;
}
