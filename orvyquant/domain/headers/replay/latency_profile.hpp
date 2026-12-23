#ifndef ORVYQUANT_DOMAIN_LATENCY_PROFILE_HPP
#define ORVYQUANT_DOMAIN_LATENCY_PROFILE_HPP

#include "orvyquant/domain/headers/common/latency_time.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// The named latency stages configured by a fixed profile.
    enum class LatencyStage : std::uint8_t {
        MarketDataDelivery,
        StrategyProcessing,
        InternalOrderHandling,
        OutboundRoute,
        VenueHandling,
        ReportDelivery,
    };

    /// Classifies the fixed profile represented in run metadata.
    enum class LatencyProfileKind : std::uint8_t { ZeroLatency, FixedDuration };

    /// Identifies a profile within the caller's stable profile registry; zero is reserved.
    enum class LatencyProfileId : std::uint32_t {};

    /// Base durations for the six named profile stages, with no route overrides.
    struct LatencyStageDurations {
        LatencyDuration market_data_delivery{LatencyDuration::zero()}; ///< Source-to-strategy market-data delivery.
        LatencyDuration strategy_processing{LatencyDuration::zero()}; ///< Strategy receive-to-decision completion.
        LatencyDuration internal_order_handling{LatencyDuration::zero()}; ///< Decision-to-order-send internal work.
        LatencyDuration outbound_route{LatencyDuration::zero()}; ///< Order send-to-venue receipt.
        LatencyDuration venue_handling{LatencyDuration::zero()}; ///< Venue receipt-to-order eligibility.
        LatencyDuration report_delivery{LatencyDuration::zero()}; ///< Report creation-to-strategy visibility.

        /**
         * @brief Looks up one stage duration without indexing by an unchecked enum.
         * @param stage Named stage requested.
         * @return The configured duration, or empty for an invalid enum value.
         */
        [[nodiscard]] constexpr std::optional<LatencyDuration> for_stage(
                const LatencyStage stage) const noexcept {
            switch (stage) {
            case LatencyStage::MarketDataDelivery:
                return market_data_delivery;
            case LatencyStage::StrategyProcessing:
                return strategy_processing;
            case LatencyStage::InternalOrderHandling:
                return internal_order_handling;
            case LatencyStage::OutboundRoute:
                return outbound_route;
            case LatencyStage::VenueHandling:
                return venue_handling;
            case LatencyStage::ReportDelivery:
                return report_delivery;
            }
            return std::nullopt;
        }
    };

    /**
     * @brief Compact, immutable profile identity and fixed stage configuration.
     *
     * `profile_id` zero is reserved for `ZeroLatencyProfile`. Fixed profile IDs
     * and versions are assigned by the caller; the stage values are deterministic
     * assumptions and do not claim venue-calibrated latency.
     */
    struct LatencyProfileMetadata {
        LatencyStageDurations durations; ///< Base duration for every named stage.
        LatencyProfileId profile_id; ///< Stable caller-assigned ID; zero identifies the built-in zero profile.
        std::uint32_t version; ///< Positive caller-managed profile version.
        LatencyProfileKind kind; ///< Built-in zero or caller-configured fixed duration.
    };

    /**
     * @brief The named default profile, with zero delay at every modeled stage.
     *
     * Selecting no profile is equivalent to selecting this type. It adds no
     * delay and makes no claim about real-world route latency.
     */
    class ZeroLatencyProfile {
    public:
        /// Returns the configured duration for a valid stage, or empty for an invalid stage.
        [[nodiscard]] static constexpr std::optional<LatencyDuration> duration(
                const LatencyStage stage) noexcept {
            return metadata_.durations.for_stage(stage);
        }

        /// Returns stable built-in identity and the all-zero stage configuration.
        [[nodiscard]] static constexpr const LatencyProfileMetadata &metadata() noexcept {
            return metadata_;
        }

    private:
        static constexpr LatencyProfileMetadata metadata_{
                .durations = {},
                .profile_id = LatencyProfileId{},
                .version = 1,
                .kind = LatencyProfileKind::ZeroLatency,
        };
    };

    /**
     * @brief A deterministic caller-configured duration for each latency stage.
     *
     * The profile stores only six base durations. Route- and message-scoped
     * overrides require their own typed identifiers and are intentionally
     * added by later slices.
     */
    class FixedLatencyProfile {
    public:
        /**
         * @brief Validates and stores one fixed profile definition.
         * @param profile_id Nonzero ID unique in the caller's profile registry.
         * @param version Positive version controlled by the caller.
         * @param durations Nonnegative, exact nanosecond duration for each stage.
         * @return The profile, or empty when its ID or version is zero.
         */
        [[nodiscard]] static constexpr std::optional<FixedLatencyProfile> create(
                const LatencyProfileId profile_id, const std::uint32_t version,
                const LatencyStageDurations &durations) noexcept {
            if (profile_id == LatencyProfileId{} || version == 0) {
                return std::nullopt;
            }
            return FixedLatencyProfile{LatencyProfileMetadata{
                    .durations = durations,
                    .profile_id = profile_id,
                    .version = version,
                    .kind = LatencyProfileKind::FixedDuration,
            }};
        }

        /// Returns the configured duration for a valid stage, or empty for an invalid stage.
        [[nodiscard]] constexpr std::optional<LatencyDuration> duration(
                const LatencyStage stage) const noexcept {
            return metadata_.durations.for_stage(stage);
        }

        /// Returns the immutable identity and full stage configuration for run metadata.
        [[nodiscard]] constexpr const LatencyProfileMetadata &metadata() const noexcept {
            return metadata_;
        }

    private:
        explicit constexpr FixedLatencyProfile(const LatencyProfileMetadata &metadata) noexcept
            : metadata_{metadata} {}

        LatencyProfileMetadata metadata_;
    };

    static_assert(std::is_trivially_copyable_v<LatencyStageDurations>);
    static_assert(sizeof(LatencyStageDurations) == 6 * sizeof(LatencyDuration));
    static_assert(std::is_trivially_copyable_v<LatencyProfileMetadata>);
    static_assert(sizeof(LatencyProfileMetadata) <= sizeof(LatencyStageDurations) + 16);
    static_assert(std::is_trivially_copyable_v<FixedLatencyProfile>);

} // namespace orvyquant

#endif
