#ifndef ORVYQUANT_DOMAIN_ORDER_ELIGIBILITY_HPP
#define ORVYQUANT_DOMAIN_ORDER_ELIGIBILITY_HPP

#include "orvyquant/domain/headers/common/latency_time.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/replay/latency_profile.hpp"

#include <array>
#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Failure while deriving the time an accepted order becomes executable.
    enum class OrderEligibilityError : std::uint8_t {
        TimestampOutOfRange, ///< Configured order-path delay exceeds the replay clock range.
        RetroactiveEffectiveTime, ///< A custom model returned a time before its decision input.
    };

    /** @brief Resolves order-path latency into a checked venue-eligibility time.
     * @details The starting time is when strategy code finishes producing the
     * request. Custom implementations may use route, message, or sampled model
     * state, but must return one explicit effective time and must not throw.
     */
    class FixedLatencyOrderEligibility {
    public:
        /** @brief Uses the four stages between strategy decision and venue eligibility.
         * @param stages Fixed user-configured stage durations for this run.
         */
        explicit constexpr FixedLatencyOrderEligibility(
                const LatencyStageDurations &stages) noexcept
            : stages_{stages} {}

        /** @brief Resolves the checked effective time for one order request.
         * @param decision_ready_at Strategy decision completion time.
         * @param request Accepted order instructions; available to custom-compatible callers.
         * @return The venue-effective time, or timestamp overflow.
         */
        [[nodiscard]] constexpr Result<MarketTimestamp, OrderEligibilityError>
        order_effective_at(const MarketTimestamp decision_ready_at,
                           const OrderRequest &request) const noexcept {
            static_cast<void>(request);
            auto effective_at = decision_ready_at;
            constexpr std::array order_path_stages{
                    LatencyStage::StrategyProcessing,
                    LatencyStage::InternalOrderHandling,
                    LatencyStage::OutboundRoute,
                    LatencyStage::VenueHandling,
            };
            for (const auto stage : order_path_stages) {
                const auto duration = stages_.for_stage(stage);
                if (!duration) {
                    return Result<MarketTimestamp, OrderEligibilityError>::failure(
                            OrderEligibilityError::TimestampOutOfRange);
                }
                const auto next = add_latency(effective_at, *duration);
                if (!next) {
                    return Result<MarketTimestamp, OrderEligibilityError>::failure(
                            OrderEligibilityError::TimestampOutOfRange);
                }
                effective_at = *next;
            }
            return Result<MarketTimestamp, OrderEligibilityError>::success(effective_at);
        }

        /** @brief Resolves cancellation effectiveness through the same order path.
         * @param decision_ready_at Time the strategy issues the cancellation.
         * @param request Instructions of the order being canceled.
         * @return The checked venue-effective time, or timestamp overflow.
         * @note Custom models may provide a distinct `cancellation_effective_at`
         *       implementation for message-specific routing or venue behavior.
         */
        [[nodiscard]] constexpr Result<MarketTimestamp, OrderEligibilityError>
        cancellation_effective_at(const MarketTimestamp decision_ready_at,
                                  const OrderRequest &request) const noexcept {
            return order_effective_at(decision_ready_at, request);
        }

    private:
        LatencyStageDurations stages_;
    };

    /// Named no-delay order path used when a run does not select latency.
    struct ZeroLatencyOrderEligibility {
        [[nodiscard]] constexpr static Result<MarketTimestamp, OrderEligibilityError>
        order_effective_at(const MarketTimestamp decision_ready_at,
                           [[maybe_unused]] const OrderRequest &request) noexcept {
            return Result<MarketTimestamp, OrderEligibilityError>::success(decision_ready_at);
        }

        [[nodiscard]] constexpr static Result<MarketTimestamp, OrderEligibilityError>
        cancellation_effective_at(const MarketTimestamp decision_ready_at,
                                  [[maybe_unused]] const OrderRequest &request) noexcept {
            return Result<MarketTimestamp, OrderEligibilityError>::success(decision_ready_at);
        }
    };

    static_assert(sizeof(FixedLatencyOrderEligibility) <= sizeof(LatencyStageDurations));
    static_assert(std::is_trivially_copyable_v<FixedLatencyOrderEligibility>);
    static_assert(std::is_trivially_copyable_v<ZeroLatencyOrderEligibility>);

} // namespace orvyquant

#endif
