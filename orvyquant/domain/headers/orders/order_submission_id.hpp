#ifndef ORVYQUANT_DOMAIN_ORDER_SUBMISSION_ID_HPP
#define ORVYQUANT_DOMAIN_ORDER_SUBMISSION_ID_HPP

#include <compare>
#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Identifies a submission source, such as a strategy or exit policy, within one run.
    enum class OrderSubmitterId : std::uint32_t {};

    /// Caller-assigned key. Reuse the same sequence for retries from the same submitter.
    struct OrderSubmissionId {
        std::uint64_t sequence;
        OrderSubmitterId submitter;

        friend constexpr auto operator<=>(const OrderSubmissionId&, const OrderSubmissionId&) = default;
    };

    static_assert(sizeof(OrderSubmissionId) <= 16);
    static_assert(std::is_trivially_copyable_v<OrderSubmissionId>);

}  // namespace orvyquant

#endif
