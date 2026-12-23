#ifndef ORVYQUANT_DOMAIN_STOCHASTIC_LATENCY_PROFILE_HPP
#define ORVYQUANT_DOMAIN_STOCHASTIC_LATENCY_PROFILE_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/replay/latency_profile.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Stable input identity for one event-keyed stochastic latency draw.
    struct LatencySampleContext {
        LatencyStage stage{LatencyStage::MarketDataDelivery}; ///< Stage whose delay is sampled.
        std::uint64_t event_key{}; ///< Immutable caller-supplied event or submission identity; zero is invalid.
        std::uint64_t scope_key{}; ///< Stable route/message scope identity, or zero when unused.
        std::uint64_t draw_index{}; ///< Stable draw ordinal within this event, scope, and stage.
    };

    /// Distribution origin recorded with every model and sample.
    enum class LatencySampleProvenance : std::uint8_t {
        ConfiguredDistribution,
        EmpiricalSamples,
        CustomModel,
    };

    /// Cross-stage dependence declaration for stochastic latency model metadata.
    enum class LatencyDependenceAssumption : std::uint8_t {
        SingleStageOnly,
        ExplicitlyIndependent,
        JointModel,
    };

    /// Versioned model identity needed to interpret and reproduce a sample.
    struct LatencyStochasticMetadata {
        std::uint64_t seed{}; ///< User-selected run seed, including zero when explicitly selected.
        std::uint64_t sample_data_id{}; ///< Stable empirical-data identity, or zero when not applicable.
        std::uint32_t model_version{}; ///< Positive caller-controlled distribution/model version.
        std::uint32_t sampler_version{}; ///< Counter mapping version; zero is reserved for custom samplers.
        LatencySampleProvenance provenance{LatencySampleProvenance::ConfiguredDistribution}; ///< Model source.
        LatencyDependenceAssumption dependence{LatencyDependenceAssumption::SingleStageOnly}; ///< No cross-stage independence is inferred.
    };

    static_assert(sizeof(LatencyStochasticMetadata) == 32);
    static_assert(std::is_trivially_copyable_v<LatencyStochasticMetadata>);

    /// Immutable result record for one stochastic stage duration.
    struct LatencySampleRecord {
        LatencySampleContext context; ///< Stable key used for this draw.
        LatencyDuration duration{LatencyDuration::zero()}; ///< Sampled nonnegative delay.
        LatencyStochasticMetadata metadata; ///< Seed, model/sampler versions, and source.
    };

    /// Typed configuration, identity, and sampling failures.
    enum class LatencySamplingError : std::uint8_t {
        InvalidStage,
        InvalidEventKey,
        InvalidModelVersion,
        InvalidDurationRange,
        EmptyEmpiricalSamples,
        InvalidSampleDataId,
        InvalidSampleRange,
        SampleStorageUnavailable,
        ContextStageMismatch,
    };

    /**
     * @brief Stateless, versioned event-keyed integer draw source.
     * @details Output depends only on seed and the immutable draw context.
     * It does not use standard-library distribution algorithms, mutable RNG
     * state, wall-clock time, worker order, retries, or batching decisions.
     * This mixer is a reproducibility primitive, not a cryptographic PRF.
     */
    class EventKeyedLatencySampler {
    public:
        static constexpr std::uint32_t version = 1;

        /**
         * @brief Selects a value uniformly from `[0, bound)` without modulo bias.
         * @param seed User-selected run seed.
         * @param context Stable event, scope, stage, and draw identity.
         * @param bound Positive exclusive upper bound.
         * @return A reproducible bounded integer or a typed invalid-input error.
         */
        [[nodiscard]] static Result<std::uint64_t, LatencySamplingError> uniform_below(
                const std::uint64_t seed, const LatencySampleContext &context,
                const std::uint64_t bound) noexcept {
            if (!valid_stage(context.stage)) {
                return Result<std::uint64_t, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidStage);
            }
            if (context.event_key == 0) {
                return Result<std::uint64_t, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidEventKey);
            }
            if (bound == 0) {
                return Result<std::uint64_t, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidSampleRange);
            }

            const auto rejection_threshold = (std::uint64_t{0} - bound) % bound;
            for (std::uint64_t attempt = 0;; ++attempt) {
                const auto candidate = bits(seed, context, attempt);
                if (candidate >= rejection_threshold) {
                    return Result<std::uint64_t, LatencySamplingError>::success(candidate % bound);
                }
                if (attempt == std::numeric_limits<std::uint64_t>::max()) {
                    return Result<std::uint64_t, LatencySamplingError>::failure(
                            LatencySamplingError::InvalidSampleRange);
                }
            }
        }

    private:
        [[nodiscard]] static constexpr bool valid_stage(const LatencyStage stage) noexcept {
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

        [[nodiscard]] static constexpr std::uint64_t mix(std::uint64_t value) noexcept {
            value ^= value >> std::uint64_t{30};
            value *= UINT64_C(0xbf58476d1ce4e5b9);
            value ^= value >> std::uint64_t{27};
            value *= UINT64_C(0x94d049bb133111eb);
            value ^= value >> std::uint64_t{31};
            return value;
        }

        [[nodiscard]] static constexpr std::uint64_t bits(
                const std::uint64_t seed, const LatencySampleContext &context,
                const std::uint64_t attempt) noexcept {
            auto state = mix(seed ^ UINT64_C(0x6a09e667f3bcc909));
            state = mix(state ^ context.event_key ^ UINT64_C(0xbb67ae8584caa73b));
            state = mix(state ^ context.scope_key ^ UINT64_C(0x3c6ef372fe94f82b));
            state = mix(state ^ static_cast<std::uint64_t>(context.stage) ^ UINT64_C(0xa54ff53a5f1d36f1));
            state = mix(state ^ context.draw_index ^ UINT64_C(0x510e527fade682d1));
            return mix(state ^ attempt ^ UINT64_C(0x9b05688c2b3e6c1f));
        }
    };

    /** @brief Configured discrete uniform delay for one named stage. */
    class UniformLatencyProfile {
    public:
        /**
         * @brief Validates one inclusive nanosecond range and stable model version.
         * @param stage Stage represented by this profile.
         * @param minimum Inclusive minimum duration.
         * @param maximum Inclusive maximum duration.
         * @param model_version Positive caller-controlled version.
         * @param seed Explicit run seed.
         * @return A model, or a typed invalid-stage, version, or range error.
         */
        [[nodiscard]] static Result<UniformLatencyProfile, LatencySamplingError> create(
                const LatencyStage stage, const LatencyDuration minimum,
                const LatencyDuration maximum, const std::uint32_t model_version,
                const std::uint64_t seed) noexcept {
            if (!valid_stage(stage)) {
                return Result<UniformLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidStage);
            }
            if (model_version == 0) {
                return Result<UniformLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidModelVersion);
            }
            if (maximum.value() < minimum.value()) {
                return Result<UniformLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidDurationRange);
            }
            return Result<UniformLatencyProfile, LatencySamplingError>::success(
                    UniformLatencyProfile{
                            stage, DurationRange{.minimum = minimum, .maximum = maximum},
                            LatencyStochasticMetadata{
                                    .seed = seed,
                                    .sample_data_id = 0,
                                    .model_version = model_version,
                                    .sampler_version = EventKeyedLatencySampler::version,
                                    .provenance = LatencySampleProvenance::ConfiguredDistribution,
                            }});
        }

        /** @brief Samples one inclusive discrete duration using only the supplied stable key. */
        // NOLINTNEXTLINE(bugprone-exception-escape): each Result alternative is checked before access.
        [[nodiscard]] Result<LatencySampleRecord, LatencySamplingError> sample(
                const LatencySampleContext &context) const noexcept {
            if (context.stage != stage_) {
                return Result<LatencySampleRecord, LatencySamplingError>::failure(
                        LatencySamplingError::ContextStageMismatch);
            }
            const auto minimum_ns = minimum_.value().count();
            const auto maximum_ns = maximum_.value().count();
            const auto width = static_cast<std::uint64_t>(maximum_ns - minimum_ns) + 1;
            const auto draw = EventKeyedLatencySampler::uniform_below(metadata_.seed, context, width);
            if (!draw) {
                return Result<LatencySampleRecord, LatencySamplingError>::failure(draw.error());
            }
            const auto sampled_ns = static_cast<std::uint64_t>(minimum_ns) + draw.value();
            const auto duration = LatencyDuration::from_nanoseconds(static_cast<std::int64_t>(sampled_ns));
            if (!duration) {
                return Result<LatencySampleRecord, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidDurationRange);
            }
            return Result<LatencySampleRecord, LatencySamplingError>::success(
                    LatencySampleRecord{.context = context,
                                        .duration = duration.value_or(LatencyDuration::zero()),
                                        .metadata = metadata_});
        }

        [[nodiscard]] const LatencyStochasticMetadata &metadata() const noexcept { return metadata_; }
        [[nodiscard]] LatencyDuration minimum() const noexcept { return minimum_; }
        [[nodiscard]] LatencyDuration maximum() const noexcept { return maximum_; }
        [[nodiscard]] static constexpr bool exactly_reproducible() noexcept { return true; }

    private:
        struct DurationRange {
            LatencyDuration minimum;
            LatencyDuration maximum;
        };

        UniformLatencyProfile(const LatencyStage stage, const DurationRange range,
                              const LatencyStochasticMetadata &metadata) noexcept
            : stage_{stage}, minimum_{range.minimum}, maximum_{range.maximum}, metadata_{metadata} {}

        [[nodiscard]] static constexpr bool valid_stage(const LatencyStage stage) noexcept {
            return stage <= LatencyStage::ReportDelivery;
        }

        LatencyStage stage_;
        LatencyDuration minimum_;
        LatencyDuration maximum_;
        LatencyStochasticMetadata metadata_;
    };

    /** @brief Caller-supplied empirical delay population for one named stage. */
    class EmpiricalLatencyProfile {
    public:
        /**
         * @brief Copies an explicit empirical population without trimming its tails.
         * @param stage Stage represented by this profile.
         * @param samples Nonempty population; repeated samples retain their weight.
         * @param model_version Positive caller-controlled data/model version.
         * @param sample_data_id Stable caller-assigned identity for the immutable population.
         * @param seed Explicit run seed.
         * @return An owned profile or a typed validation/storage error.
         */
        [[nodiscard]] static Result<EmpiricalLatencyProfile, LatencySamplingError> create(
                const LatencyStage stage, const std::span<const LatencyDuration> samples,
                const std::uint32_t model_version, const std::uint64_t sample_data_id,
                const std::uint64_t seed) {
            if (!valid_stage(stage)) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidStage);
            }
            if (model_version == 0) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidModelVersion);
            }
            if (sample_data_id == 0) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::InvalidSampleDataId);
            }
            if (samples.empty()) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::EmptyEmpiricalSamples);
            }
            try {
                std::vector<LatencyDuration> owned_samples(samples.begin(), samples.end());
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::success(
                    EmpiricalLatencyProfile{
                            stage, std::move(owned_samples),
                            LatencyStochasticMetadata{
                                    .seed = seed,
                                    .sample_data_id = sample_data_id,
                                    .model_version = model_version,
                                    .sampler_version = EventKeyedLatencySampler::version,
                                    .provenance = LatencySampleProvenance::EmpiricalSamples,
                            }});
            } catch (const std::bad_alloc &) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::SampleStorageUnavailable);
            } catch (const std::length_error &) {
                return Result<EmpiricalLatencyProfile, LatencySamplingError>::failure(
                        LatencySamplingError::SampleStorageUnavailable);
            }
        }

        /** @brief Selects one original sample by an event-keyed unbiased index. */
        // NOLINTNEXTLINE(bugprone-exception-escape): bounded index and Result access are checked.
        [[nodiscard]] Result<LatencySampleRecord, LatencySamplingError> sample(
                const LatencySampleContext &context) const noexcept {
            if (context.stage != stage_) {
                return Result<LatencySampleRecord, LatencySamplingError>::failure(
                        LatencySamplingError::ContextStageMismatch);
            }
            const auto population_size = static_cast<std::uint64_t>(samples_.size());
            const auto draw = EventKeyedLatencySampler::uniform_below(
                    metadata_.seed, context, population_size);
            if (!draw || draw.value() >= population_size) {
                return Result<LatencySampleRecord, LatencySamplingError>::failure(
                        draw ? LatencySamplingError::InvalidSampleRange : draw.error());
            }
            const auto selected_index = static_cast<std::size_t>(draw.value());
            return Result<LatencySampleRecord, LatencySamplingError>::success(
                    LatencySampleRecord{.context = context,
                                        .duration = samples_.at(selected_index),
                                        .metadata = metadata_});
        }

        [[nodiscard]] const LatencyStochasticMetadata &metadata() const noexcept { return metadata_; }
        [[nodiscard]] std::span<const LatencyDuration> samples() const noexcept { return samples_; }
        [[nodiscard]] static constexpr bool exactly_reproducible() noexcept { return true; }

    private:
        EmpiricalLatencyProfile(const LatencyStage stage,
                                std::vector<LatencyDuration> samples,
                                const LatencyStochasticMetadata &metadata) noexcept
            : stage_{stage}, samples_{std::move(samples)}, metadata_{metadata} {}

        [[nodiscard]] static constexpr bool valid_stage(const LatencyStage stage) noexcept {
            return stage <= LatencyStage::ReportDelivery;
        }

        LatencyStage stage_;
        std::vector<LatencyDuration> samples_;
        LatencyStochasticMetadata metadata_;
    };

    static_assert(std::is_trivially_copyable_v<LatencySampleContext>);
    static_assert(std::is_trivially_copyable_v<LatencySampleRecord>);
    static_assert(sizeof(LatencySampleRecord) <= 72);

} // namespace orvyquant

#endif
