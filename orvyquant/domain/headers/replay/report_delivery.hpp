#ifndef ORVYQUANT_DOMAIN_REPORT_DELIVERY_HPP
#define ORVYQUANT_DOMAIN_REPORT_DELIVERY_HPP

#include "orvyquant/domain/headers/common/latency_time.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/replay/latency_routes.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// A strategy-visible message created by an execution or order transition.
    enum class OrderReportKind : std::uint8_t {
        Acknowledgement, ///< Venue acceptance of an admitted order.
        Execution,       ///< Details of one committed fill.
        OrderState,      ///< Trigger, expiry, or other order lifecycle snapshot.
        Cancellation,    ///< Cancellation result and its order snapshot.
    };

    /** @brief Identifies one ordered strategy-report stream within a replay run.
     * Zero is reserved to mean that no ordered stream was selected.
     */
    class ReportStreamId {
    public:
        constexpr ReportStreamId() noexcept = default;

        /**
         * @brief Creates a valid report stream identity.
         * @param value Nonzero run-local stream identity.
         * @return The identity, or empty when `value` is zero.
         */
        [[nodiscard]] static constexpr std::optional<ReportStreamId> from_value(
                const std::uint64_t value) noexcept {
            if (value == 0) {
                return std::nullopt;
            }
            return ReportStreamId{value};
        }

        [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }
        [[nodiscard]] constexpr bool valid() const noexcept { return value_ != 0; }
        friend constexpr auto operator<=>(const ReportStreamId &, const ReportStreamId &) noexcept = default;

    private:
        explicit constexpr ReportStreamId(const std::uint64_t value) noexcept : value_{value} {}
        std::uint64_t value_{};
    };

    /// Identifies the report whose delivery timing a policy must resolve.
    struct ReportDeliveryRequest {
        OrderReportKind kind{OrderReportKind::OrderState};
        MarketTimestamp created_at; ///< Venue-side creation/effective time, in Unix-epoch nanoseconds.
        InstrumentId instrument_id{};
        std::optional<OrderId> order_id;
        std::optional<OrderSubmissionId> submission_id;
        std::optional<ExecutionId> execution_id;
        std::optional<OrderCancelRequestId> cancel_request_id;
    };

    /// A policy's modeled report delay and optional route/session attribution.
    struct ReportDeliveryDecision {
        LatencyDuration delay{LatencyDuration::zero()}; ///< Report-creation to delivery duration.
        std::optional<ReportStreamId> ordered_stream; ///< Messages in this stream retain decision order.
        std::optional<ReportRouteId> route; ///< Explicit return route, when the policy resolves one.
        LatencyProfileId profile_id{}; ///< Zero identifies the built-in immediate profile.
        std::uint32_t profile_version{};
    };

    /// Timing evidence exposed with a delivered strategy report.
    struct ReportDeliveryTiming {
        OrderReportKind kind{OrderReportKind::OrderState};
        MarketTimestamp created_at;
        MarketTimestamp modeled_visible_at;
        MarketTimestamp strategy_visible_at;
        LatencyDuration queueing_delay{LatencyDuration::zero()};
        std::optional<ReportStreamId> ordered_stream;
        std::optional<ReportRouteId> route;
        LatencyProfileId profile_id{};
        std::uint64_t stream_sequence{}; ///< Zero when the message has no ordered stream.
        std::uint64_t order_state_revision{}; ///< Monotonic per order; zero when there is no order.
        std::uint32_t profile_version{};
    };

    /// Why a report-delivery model could not produce a schedule.
    enum class ReportDeliveryPolicyError : std::uint8_t {
        Rejected,       ///< The selected model rejected the message or configuration.
        MissingRoute,   ///< No report route matched the message.
        AmbiguousRoute, ///< More than one equally specific report route matched.
    };

    /// Failure while resolving or scheduling one generated report.
    enum class ReportDeliveryIssue : std::uint8_t {
        PolicyRejected,
        MissingRoute,
        AmbiguousRoute,
        InvalidRoute,
        InvalidStream,
        TimestampOverflow,
        SequenceExhausted,
        InvalidReport,
    };

    /// Identifies the report and cause when report scheduling cannot proceed.
    struct ReportDeliveryDiagnostic {
        ReportDeliveryIssue issue{ReportDeliveryIssue::InvalidReport};
        OrderReportKind kind{OrderReportKind::OrderState};
        MarketTimestamp created_at;
        InstrumentId instrument_id{};
    };

    /// The default policy delivers each report at its creation time.
    class ImmediateReportDeliveryPolicy {
    public:
        /**
         * @brief Delivers a report at its creation time with no route attribution.
         * @param request Report kind and creation-time identity. The built-in
         *                policy does not retain the borrowed request.
         * @return A zero-delay delivery decision.
         */
        [[nodiscard]] static constexpr Result<ReportDeliveryDecision, ReportDeliveryPolicyError>
        plan(const ReportDeliveryRequest &request) noexcept {
            static_cast<void>(request);
            return Result<ReportDeliveryDecision, ReportDeliveryPolicyError>::success(
                    ReportDeliveryDecision{});
        }
    };

    static_assert(sizeof(ReportStreamId) == sizeof(std::uint64_t));
    static_assert(std::is_trivially_copyable_v<ReportStreamId>);
    static_assert(std::is_trivially_copyable_v<ReportDeliveryRequest>);
    static_assert(std::is_trivially_copyable_v<ReportDeliveryDecision>);
    static_assert(std::is_trivially_copyable_v<ReportDeliveryTiming>);
    static_assert(std::is_trivially_copyable_v<ReportDeliveryDiagnostic>);

} // namespace orvyquant

#endif
