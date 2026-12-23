#ifndef ORVYQUANT_DOMAIN_ORDER_REPLACEMENT_HPP
#define ORVYQUANT_DOMAIN_ORDER_REPLACEMENT_HPP

#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/orders/order_cancellation.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Replacement constraints applied before the sequential cancel/submit flow.
    enum class OrderReplaceFailure : std::uint8_t {
        InstrumentMismatch,  ///< A replacement cannot move to another instrument chain.
        SideMismatch,        ///< A replacement cannot reverse the old order's side.
        TooLateToCancel,     ///< The old order was terminal before replacement could begin.
        InvalidQuantity,     ///< The requested total cannot produce a positive checked remainder.
        CancellationPending, ///< Wait for delayed cancellation effectiveness before replacing.
    };

    /// Error from validating, canceling, or submitting a sequential replacement.
    using OrderReplaceError = std::variant<OrderReplaceFailure, OrderCancelError, OrderSubmissionError>;

    /**
     * @brief Receipt for a sequential cancel-then-submit replacement.
     *
     * The replacement request's quantity is the desired total across the
     * replacement chain. The optional submission is absent when prior fills
     * already meet or exceed that target. A retry reuses both the cancellation
     * key and the replacement submission key supplied to the operation.
     */
    struct OrderReplaceReceipt {
        OrderCancelReceipt cancellation{};
        std::optional<OrderSubmissionReceipt> replacement;
        Quantity filled_before_replace;
        OrderId replaced_order{};
    };

    static_assert(sizeof(OrderReplaceReceipt) <= 80);
    static_assert(std::is_trivially_copyable_v<OrderReplaceReceipt>);

} // namespace orvyquant

#endif
