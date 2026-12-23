#ifndef ORVYQUANT_DOMAIN_LATENCY_TIME_HPP
#define ORVYQUANT_DOMAIN_LATENCY_TIME_HPP

#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <ratio>
#include <type_traits>

namespace orvyquant {

    /// Semantic endpoint attached to a timestamp used by a latency model.
    enum class LatencyEndpoint : std::uint8_t {
        MarketDataSource,
        ConsumerReceive,
        StrategyReceive,
        StrategyDecisionReady,
        OrderSent,
        VenueReceived,
        OrderEffective,
        ReportCreated,
        StrategyVisible,
    };

    /// Identifies one timestamp clock domain; zero is reserved as invalid.
    enum class ClockId : std::uint32_t {};

    /// States which clock comparisons a timestamp source declares as meaningful.
    enum class ClockQuality : std::uint8_t {
        Unknown,      ///< No declared basis for comparing timestamps from this clock.
        ClockLocal,   ///< Comparisons are meaningful only against the same `ClockId`.
        CommonEpoch,  ///< The timestamp is mapped to the shared Unix epoch time base.
    };

    /// Describes whether a timestamp was recorded or computed from other times.
    enum class TimestampProvenance : std::uint8_t { Observed, Derived };

    /// Distinguishes deterministic error bounds from statistical uncertainty.
    enum class TimestampUncertaintyKind : std::uint8_t { Unknown, HardBound, StatisticalEstimate };

    /// Outcome of comparing timestamp intervals without assuming clock synchronization.
    enum class TimestampOrder : std::uint8_t {
        Before,
        Same,
        After,
        Ambiguous,
        IncompatibleClocks,
        StatisticalUncertainty,
        ArithmeticOutOfRange,
    };

    /**
     * @brief A nonnegative duration represented exactly in integer nanoseconds.
     *
     * The type rejects negative values and durations that cannot be represented
     * exactly at nanosecond resolution. It never rounds or saturates.
     */
    class LatencyDuration {
    public:
        /// Returns an exact zero duration.
        [[nodiscard]] static constexpr LatencyDuration zero() noexcept {
            return LatencyDuration{std::chrono::nanoseconds{0}};
        }

        /**
         * @brief Creates a latency duration from nanoseconds.
         * @param nanoseconds Nonnegative signed count.
         * @return The duration, or empty for a negative count.
         */
        [[nodiscard]] static constexpr std::optional<LatencyDuration> from_nanoseconds(
                const std::int64_t nanoseconds) noexcept {
            if (nanoseconds < 0) {
                return std::nullopt;
            }
            return LatencyDuration{std::chrono::nanoseconds{nanoseconds}};
        }

        /**
         * @brief Converts an integral chrono duration exactly to nanoseconds.
         * @tparam Rep Integral duration representation no wider than `uint64_t`.
         * @tparam Period Source duration period.
         * @param duration Nonnegative duration to convert.
         * @return Exact duration, or empty for negative, sub-nanosecond, or
         *         out-of-range values.
         */
        template <typename Rep, typename Period>
            requires(std::is_integral_v<Rep> && !std::is_same_v<Rep, bool> &&
                     sizeof(Rep) <= sizeof(std::uint64_t))
        [[nodiscard]] static constexpr std::optional<LatencyDuration> from_duration(
                const std::chrono::duration<Rep, Period> duration) noexcept {
            const auto count = duration.count();
            if constexpr (std::is_signed_v<Rep>) {
                if (count < 0) {
                    return std::nullopt;
                }
            }
            using NanosecondFactor = std::ratio_divide<Period, std::nano>;
            const auto scaled = detail::checked_unsigned_product_divide(
                    static_cast<std::uint64_t>(count),
                    static_cast<std::uint64_t>(NanosecondFactor::num),
                    static_cast<std::uint64_t>(NanosecondFactor::den));
            if (!scaled || scaled->remainder != 0 ||
                scaled->quotient > static_cast<std::uint64_t>(
                                           std::numeric_limits<std::int64_t>::max())) {
                return std::nullopt;
            }
            return LatencyDuration{
                    std::chrono::nanoseconds{static_cast<std::int64_t>(scaled->quotient)}};
        }

        /// Returns the exact nonnegative count in nanoseconds.
        [[nodiscard]] constexpr std::chrono::nanoseconds value() const noexcept {
            return value_;
        }

        friend constexpr bool operator==(const LatencyDuration &, const LatencyDuration &) = default;

    private:
        friend class TimestampUncertainty;

        explicit constexpr LatencyDuration(const std::chrono::nanoseconds value) noexcept : value_{value} {}

        std::chrono::nanoseconds value_;
    };

    /**
     * @brief Uncertainty attached to one timestamp.
     *
     * A hard bound defines a closed interval around the timestamp. A statistical
     * estimate records its confidence level but cannot establish a hard ordering.
     */
    class TimestampUncertainty {
    public:
        /// Represents uncertainty that was not supplied by the data adapter.
        [[nodiscard]] static constexpr TimestampUncertainty unknown() noexcept {
            return TimestampUncertainty{TimestampUncertaintyKind::Unknown,
                                        std::chrono::nanoseconds{0}, 0};
        }

        /**
         * @brief Represents a deterministic symmetric error bound.
         * @param bound Nonnegative maximum error from the timestamp's center.
         */
        [[nodiscard]] static constexpr TimestampUncertainty hard_bound(
                const LatencyDuration bound) noexcept {
            return TimestampUncertainty{TimestampUncertaintyKind::HardBound,
                                        bound.value(), 0};
        }

        /**
         * @brief Represents a statistical uncertainty estimate.
         * @param estimate Nonnegative estimated uncertainty in nanoseconds.
         * @param confidence_basis_points Confidence from 1 through 10,000.
         * @return The estimate, or empty when the confidence is invalid.
         */
        [[nodiscard]] static constexpr std::optional<TimestampUncertainty> statistical_estimate(
                const LatencyDuration estimate, const std::uint16_t confidence_basis_points) noexcept {
            if (confidence_basis_points == 0 || confidence_basis_points > 10'000) {
                return std::nullopt;
            }
            return TimestampUncertainty{TimestampUncertaintyKind::StatisticalEstimate,
                                        estimate.value(), confidence_basis_points};
        }

        /// Returns the uncertainty classification.
        [[nodiscard]] constexpr TimestampUncertaintyKind kind() const noexcept { return kind_; }

        /// Returns the magnitude, which is zero when `kind()` is `Unknown`.
        [[nodiscard]] constexpr std::chrono::nanoseconds magnitude() const noexcept { return magnitude_; }

        /// Returns the confidence in basis points for statistical estimates, or zero otherwise.
        [[nodiscard]] constexpr std::uint16_t confidence_basis_points() const noexcept {
            return confidence_basis_points_;
        }

    private:
        constexpr TimestampUncertainty(const TimestampUncertaintyKind kind,
                                       const std::chrono::nanoseconds magnitude,
                                       const std::uint16_t confidence_basis_points) noexcept
            : magnitude_{magnitude}, confidence_basis_points_{confidence_basis_points}, kind_{kind} {}

        std::chrono::nanoseconds magnitude_;
        std::uint16_t confidence_basis_points_;
        TimestampUncertaintyKind kind_;
    };

    /**
     * @brief A timestamp with clock, endpoint, provenance, and uncertainty metadata.
     *
     * `ClockLocal` permits comparison only within one nonzero `ClockId`.
     * `CommonEpoch` permits comparison across IDs after the adapter has mapped
     * both clocks to the Unix epoch. `Unknown` clock quality is not comparable.
     */
    struct LatencyTimestamp {
        MarketTimestamp time;                                                        ///< Timestamp in Unix-epoch nanoseconds.
        ClockId clock_id{};                                                           ///< Source clock; zero is invalid.
        LatencyEndpoint endpoint{LatencyEndpoint::MarketDataSource};                 ///< Semantic event represented by `time`.
        ClockQuality clock_quality{ClockQuality::Unknown};                            ///< Adapter-declared comparability guarantee.
        TimestampProvenance provenance{TimestampProvenance::Observed};               ///< Whether the value was observed or derived.
        TimestampUncertainty uncertainty{TimestampUncertainty::unknown()};            ///< Explicit uncertainty classification and value.
    };

    /**
     * @brief Adds a nonnegative duration without overflowing the timestamp.
     * @param timestamp Starting simulated timestamp.
     * @param duration Nonnegative latency duration to add.
     * @return The resulting timestamp, or empty when addition would overflow.
     */
    [[nodiscard]] constexpr std::optional<MarketTimestamp> add_latency(
            const MarketTimestamp timestamp, const LatencyDuration duration) noexcept {
        const auto delta = duration.value().count();
        const auto current = timestamp.time_since_epoch().count();
        if (current > std::numeric_limits<std::int64_t>::max() - delta) {
            return std::nullopt;
        }
        return MarketTimestamp{std::chrono::nanoseconds{current + delta}};
    }

    /**
     * @brief Subtracts a nonnegative duration without underflowing the timestamp.
     * @param timestamp Starting simulated timestamp.
     * @param duration Nonnegative latency duration to subtract.
     * @return The resulting timestamp, or empty when subtraction would underflow.
     */
    [[nodiscard]] constexpr std::optional<MarketTimestamp> subtract_latency(
            const MarketTimestamp timestamp, const LatencyDuration duration) noexcept {
        const auto delta = duration.value().count();
        const auto current = timestamp.time_since_epoch().count();
        if (current < std::numeric_limits<std::int64_t>::min() + delta) {
            return std::nullopt;
        }
        return MarketTimestamp{std::chrono::nanoseconds{current - delta}};
    }

    /**
     * @brief Compares uncertainty intervals without guessing clock relationships.
     * @param left First timestamp interval.
     * @param right Second timestamp interval.
     * @return `Before`, `After`, or `Same` only when hard bounds establish that
     *         ordering; otherwise returns the relevant ambiguity or failure state.
     */
    [[nodiscard]] constexpr TimestampOrder compare_latency_timestamps(
            const LatencyTimestamp &left, const LatencyTimestamp &right) noexcept {
        const bool left_quality_valid = left.clock_quality == ClockQuality::ClockLocal ||
                                        left.clock_quality == ClockQuality::CommonEpoch;
        const bool right_quality_valid = right.clock_quality == ClockQuality::ClockLocal ||
                                         right.clock_quality == ClockQuality::CommonEpoch;
        if (left.clock_id == ClockId{} || right.clock_id == ClockId{} ||
            !left_quality_valid || !right_quality_valid) {
            return TimestampOrder::IncompatibleClocks;
        }
        const bool same_clock = left.clock_id == right.clock_id;
        const bool common_epoch = left.clock_quality == ClockQuality::CommonEpoch &&
                                 right.clock_quality == ClockQuality::CommonEpoch;
        if (!same_clock && !common_epoch) {
            return TimestampOrder::IncompatibleClocks;
        }
        if (left.uncertainty.kind() == TimestampUncertaintyKind::StatisticalEstimate ||
            right.uncertainty.kind() == TimestampUncertaintyKind::StatisticalEstimate) {
            return TimestampOrder::StatisticalUncertainty;
        }
        if (left.uncertainty.kind() != TimestampUncertaintyKind::HardBound ||
            right.uncertainty.kind() != TimestampUncertaintyKind::HardBound) {
            return TimestampOrder::Ambiguous;
        }
        const auto left_center = left.time.time_since_epoch().count();
        const auto right_center = right.time.time_since_epoch().count();
        const auto left_delta = left.uncertainty.magnitude().count();
        const auto right_delta = right.uncertainty.magnitude().count();
        constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
        constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
        if (left_center < minimum + left_delta || left_center > maximum - left_delta ||
            right_center < minimum + right_delta || right_center > maximum - right_delta) {
            return TimestampOrder::ArithmeticOutOfRange;
        }
        const auto left_earliest = left_center - left_delta;
        const auto left_latest = left_center + left_delta;
        const auto right_earliest = right_center - right_delta;
        const auto right_latest = right_center + right_delta;
        if (left_latest < right_earliest) {
            return TimestampOrder::Before;
        }
        if (left_earliest > right_latest) {
            return TimestampOrder::After;
        }
        if (left_earliest == left_latest && right_earliest == right_latest &&
            left_center == right_center) {
            return TimestampOrder::Same;
        }
        return TimestampOrder::Ambiguous;
    }

    static_assert(sizeof(LatencyDuration) == sizeof(std::int64_t));
    static_assert(std::is_trivially_copyable_v<LatencyDuration>);
    static_assert(sizeof(TimestampUncertainty) <= 16);
    static_assert(std::is_trivially_copyable_v<TimestampUncertainty>);
    static_assert(sizeof(LatencyTimestamp) <= 48);
    static_assert(std::is_trivially_copyable_v<LatencyTimestamp>);

} // namespace orvyquant

#endif
