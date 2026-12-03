#ifndef ORVYQUANT_DOMAIN_FEE_MODEL_EVENT_HPP
#define ORVYQUANT_DOMAIN_FEE_MODEL_EVENT_HPP

#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

namespace orvyquant {

    /**
     * @brief Borrowed facts for assessing fees on one proposed fill.
     *
     * `order_before` is the accepted order snapshot before applying `fill`.
     * `order_after` is the staged snapshot after applying exactly that fill.
     * The snapshots and fill remain valid during fee preparation only.
     *
     * A fee model can use the transition to charge on the first partial fill,
     * on completion, or according to another user-defined rule.
     *
     * @pre `fill` is a newly validated execution for `order_before`.
     * @pre Both order snapshots identify the same accepted order, and
     *      `order_after` is the result of applying exactly `fill` to `order_before`.
     * @note All references are borrowed for fee preparation. A proposal must
     *       own any data it needs after preparation returns.
     */
    struct FeeModelEvent {
        const Fill& fill;                         ///< New execution being assessed.
        const WorkingOrder& order_before;         ///< Order state before this execution.
        const WorkingOrder& order_after;          ///< Staged order state after this execution.
    };

}  // namespace orvyquant

#endif
