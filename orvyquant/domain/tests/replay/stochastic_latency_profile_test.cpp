#include "orvyquant/concepts/headers/concepts.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <ranges>
#include <span>
#include <vector>

namespace {

    using namespace orvyquant;

    struct CustomProfile {
        [[nodiscard]] Result<LatencySampleRecord, LatencySamplingError> sample(
                const LatencySampleContext &context) const noexcept {
            return Result<LatencySampleRecord, LatencySamplingError>::success(
                    LatencySampleRecord{.context = context,
                                        .duration = LatencyDuration::zero(),
                                        .metadata = metadata()});
        }

        [[nodiscard]] const LatencyStochasticMetadata &metadata() const noexcept {
            return metadata_;
        }

        [[nodiscard]] static constexpr bool exactly_reproducible() noexcept { return false; }

    private:
        LatencyStochasticMetadata metadata_{
                .seed = 0,
                .sample_data_id = 0,
                .model_version = 1,
                .sampler_version = 0,
                .provenance = LatencySampleProvenance::CustomModel,
                .dependence = LatencyDependenceAssumption::SingleStageOnly,
        };
    };

    struct InvalidCustomProfile {};

    static_assert(StochasticLatencyProfilePolicy<UniformLatencyProfile>);
    static_assert(StochasticLatencyProfilePolicy<EmpiricalLatencyProfile>);
    static_assert(StochasticLatencyProfilePolicy<CustomProfile>);
    static_assert(!StochasticLatencyProfilePolicy<InvalidCustomProfile>);

    LatencyDuration duration(const std::int64_t nanoseconds) {
        return LatencyDuration::from_nanoseconds(nanoseconds).value_or(LatencyDuration::zero());
    }

    LatencySampleContext context(const std::uint64_t event_key,
                                 const std::uint64_t scope_key = 4,
                                 const std::uint64_t draw_index = 0) {
        return LatencySampleContext{.stage = LatencyStage::OutboundRoute,
                                    .event_key = event_key,
                                    .scope_key = scope_key,
                                    .draw_index = draw_index};
    }

    template <typename Value>
    // NOLINTNEXTLINE(bugprone-exception-escape): error() is guarded by the alternative check.
    bool has_error(const Result<Value, LatencySamplingError> &result,
                   const LatencySamplingError expected) noexcept {
        return !result && result.error() == expected;
    }

    template <typename Value>
    // NOLINTNEXTLINE(bugprone-exception-escape): value() is guarded by the alternative check.
    const Value *success_value(const Result<Value, LatencySamplingError> &result) noexcept {
        if (!result.has_value()) {
            return nullptr;
        }
        return &result.value();
    }

    /** Stable keyed draws repeat independently of call order and remain in bounds. */
    bool configured_uniform_profile_is_keyed_and_versioned() noexcept {
        const auto profile_result = UniformLatencyProfile::create(
                LatencyStage::OutboundRoute, duration(10), duration(20), 3, 1234);
        if (!profile_result.has_value()) {
            return false;
        }
        const auto *profile = success_value(profile_result);
        if (profile == nullptr) {
            return false;
        }
        const auto first_context = context(77);
        const auto later_context = context(88, 4, 1);
        const auto first = profile->sample(first_context);
        const auto later = profile->sample(later_context);
        const auto repeated = profile->sample(first_context);
        const auto *first_record = success_value(first);
        const auto *later_record = success_value(later);
        const auto *repeated_record = success_value(repeated);
        if (first_record == nullptr || later_record == nullptr || repeated_record == nullptr) {
            return false;
        }
        return first_record->duration == repeated_record->duration &&
               first_record->duration.value().count() >= 10 &&
               first_record->duration.value().count() <= 20 &&
               later_record->duration.value().count() >= 10 &&
               later_record->duration.value().count() <= 20 &&
               first_record->metadata.seed == 1234 &&
               first_record->metadata.model_version == 3 &&
               first_record->metadata.sampler_version == EventKeyedLatencySampler::version &&
               first_record->metadata.provenance ==
                       LatencySampleProvenance::ConfiguredDistribution &&
               first_record->metadata.dependence == LatencyDependenceAssumption::SingleStageOnly;
    }

    /** Invalid model parameters and mismatched stage keys fail with typed errors. */
    bool configured_uniform_profile_rejects_invalid_inputs() noexcept {
        if (!has_error(UniformLatencyProfile::create(
                               LatencyStage::OutboundRoute, duration(2), duration(1), 1, 0),
                       LatencySamplingError::InvalidDurationRange) ||
            !has_error(UniformLatencyProfile::create(
                               LatencyStage::OutboundRoute, duration(1), duration(2), 0, 0),
                       LatencySamplingError::InvalidModelVersion)) {
            return false;
        }
        const auto profile = UniformLatencyProfile::create(
                LatencyStage::OutboundRoute, duration(1), duration(2), 1, 0);
        const auto *valid_profile = success_value(profile);
        if (valid_profile == nullptr) {
            return false;
        }
        const auto wrong_stage = valid_profile->sample(
                LatencySampleContext{.stage = LatencyStage::ReportDelivery,
                                     .event_key = 1});
        return has_error(wrong_stage, LatencySamplingError::ContextStageMismatch) &&
               has_error(EventKeyedLatencySampler::uniform_below(0, context(0), 4),
                         LatencySamplingError::InvalidEventKey) &&
               has_error(EventKeyedLatencySampler::uniform_below(0, context(1), 0),
                         LatencySamplingError::InvalidSampleRange);
    }

    /** Empirical sampling retains weights and extreme observations in the population. */
    bool empirical_profile_preserves_population_and_tail_values() noexcept {
        const std::array population{duration(0), duration(1), duration(1), duration(1'000'000)};
        const auto profile_result = EmpiricalLatencyProfile::create(
                LatencyStage::OutboundRoute, population, 9, 808, 55);
        if (!profile_result.has_value()) {
            return false;
        }
        const auto *profile = success_value(profile_result);
        if (profile == nullptr) {
            return false;
        }
        if (profile->samples().size() != population.size()) {
            return false;
        }
        if (!std::ranges::equal(profile->samples(), population)) {
            return false;
        }
        bool selected_tail = false;
        for (std::uint64_t key = 1; key <= 128; ++key) {
            const auto sampled = profile->sample(context(key));
            const auto *record = success_value(sampled);
            if (record == nullptr) {
                return false;
            }
            selected_tail = selected_tail || record->duration == population.back();
        }
        return selected_tail && profile->metadata().model_version == 9 &&
               profile->metadata().provenance == LatencySampleProvenance::EmpiricalSamples &&
               profile->metadata().sample_data_id == 808 &&
               profile->metadata().dependence == LatencyDependenceAssumption::SingleStageOnly;
    }

    /** Empty empirical populations are rejected and custom models declare reproducibility. */
    bool empty_population_and_custom_profile_contract_are_explicit() noexcept {
        if (!has_error(EmpiricalLatencyProfile::create(
                               LatencyStage::OutboundRoute, std::span<const LatencyDuration>{},
                               1, 808, 4),
                       LatencySamplingError::EmptyEmpiricalSamples)) {
            return false;
        }
        const auto custom = CustomProfile{};
        const auto sampled = custom.sample(context(12));
        const auto *record = success_value(sampled);
        return record != nullptr && !CustomProfile::exactly_reproducible() &&
               record->metadata.provenance == LatencySampleProvenance::CustomModel &&
               record->metadata.dependence == LatencyDependenceAssumption::SingleStageOnly &&
               record->context.event_key == 12;
    }

} // namespace

int main() {
    const bool keyed = configured_uniform_profile_is_keyed_and_versioned();
    const bool validation = configured_uniform_profile_rejects_invalid_inputs();
    const bool empirical = empirical_profile_preserves_population_and_tail_values();
    const bool custom = empty_population_and_custom_profile_contract_are_explicit();
    if (!keyed || !validation || !empirical || !custom) {
        std::fputs("Stochastic latency profile contract failed\n", stderr);
    }
    return keyed && validation && empirical && custom ? 0 : 1;
}
