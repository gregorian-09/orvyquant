#ifndef ORVYQUANT_DOMAIN_ORDER_GROUP_HPP
#define ORVYQUANT_DOMAIN_ORDER_GROUP_HPP

#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Caller-assigned identifier for an order relationship within one run.
    enum class OrderGroupId : std::uint64_t {};

    /// Errors while declaring a generic OCO order group.
    enum class OrderGroupError : std::uint8_t {
        InvalidId,             ///< Group ID zero is reserved.
        InvalidCapacity,       ///< Shared maximum fill quantity must be positive.
        ConflictingDefinition, ///< The ID already identifies another group definition.
        MutationInProgress,    ///< Group state is being changed by another transaction.
        PositionUnavailable,   ///< An exit group requires an open accounted position.
        WrongExitDirection,    ///< Exit members must close the current position direction.
        InsufficientPosition,  ///< Existing close reservations leave too little exposure.
    };

    /**
     * @brief Immutable generic OCO contract for a same-instrument, same-side member set.
     *
     * `maximum_fill` is shared across every member. When `reduce_only` is true,
     * the group reserves this amount of existing position once, regardless of
     * the number or requested sizes of its member orders. `deferred_activation`
     * is reserved for bracket construction: capacity starts at zero and the
     * engine expands it only as the linked parent fills.
     */
    struct OcoGroupDefinition {
        OrderGroupId id{};            ///< Caller-assigned run-local group key.
        InstrumentId instrument_id{}; ///< Instrument shared by all members.
        OrderSide side{};             ///< Direction shared by all members.
        Quantity maximum_fill;        ///< Maximum cumulative fill across the group.
        bool reduce_only{};           ///< Whether the group exits existing exposure only.
        bool deferred_activation{};   ///< Starts with no executable capacity for a bracket's exits.

        friend constexpr bool operator==(const OcoGroupDefinition &, const OcoGroupDefinition &) noexcept = default;
    };

    /// Errors specific to linking an entry order and its contingent exits as a bracket.
    enum class OrderBracketIssue : std::uint8_t {
        InvalidParent,          ///< Parent is unknown, terminal, or not a valid entry order.
        ParentAlreadyBracketed, ///< An entry order may belong to one generic bracket.
        InvalidChildren,        ///< Both exits must match instrument, opposite side, and parent size.
        ConflictingDefinition,  ///< The bracket ID was reused with different parent or child terms.
    };

    /**
     * @brief Links a live parent order to two contingent, reduce-only OCO exit requests.
     *
     * The two exits are accepted in a non-executable state. Their shared fill
     * capacity begins at zero and expands only as parent executions commit.
     */
    struct BracketDefinition {
        constexpr BracketDefinition(const OrderGroupId group_id, const OrderId parent,
                                    const OrderSubmissionId first_key, const OrderRequest &first,
                                    const OrderSubmissionId second_key, const OrderRequest &second) noexcept
            : id{group_id}, parent_order_id{parent}, first_exit_key{first_key}, first_exit{first},
              second_exit_key{second_key}, second_exit{second} {}

        OrderGroupId id;                   ///< Run-local bracket and exit-group ID.
        OrderId parent_order_id;           ///< Previously accepted entry order.
        OrderSubmissionId first_exit_key;  ///< Idempotency key for the first exit request.
        OrderRequest first_exit;           ///< First user-defined reduce-only exit instruction.
        OrderSubmissionId second_exit_key; ///< Idempotency key for the second exit request.
        OrderRequest second_exit;          ///< Second user-defined reduce-only exit instruction.

        friend constexpr bool operator==(const BracketDefinition &, const BracketDefinition &) noexcept = default;
    };

    static_assert(sizeof(OrderGroupId) == sizeof(std::uint64_t));
    static_assert(std::is_trivially_copyable_v<OrderGroupId>);
    static_assert(sizeof(OcoGroupDefinition) <= 32);
    static_assert(std::is_trivially_copyable_v<OcoGroupDefinition>);
    static_assert(std::is_trivially_copyable_v<BracketDefinition>);

} // namespace orvyquant

#endif
