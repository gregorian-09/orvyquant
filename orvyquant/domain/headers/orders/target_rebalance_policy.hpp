#ifndef ORVYQUANT_DOMAIN_TARGET_REBALANCE_POLICY_HPP
#define ORVYQUANT_DOMAIN_TARGET_REBALANCE_POLICY_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Explicit event that may cause an active target to be reconciled again.
    enum class TargetRebalanceCause : std::uint8_t {
        TargetRevision,    ///< A new target revision became effective.
        FillCommitted,     ///< A fill changed the target instrument's position.
        ChildOrderChanged, ///< A child order was accepted, rejected, or closed.
        Scheduled,         ///< A caller-defined rebalance schedule became due.
        DriftObserved,     ///< A caller-defined drift check crossed its threshold.
    };

    /**
     * @brief Point-in-time notice offered to a target rebalance policy.
     *
     * The notice contains only the event's availability time. A policy must
     * make its decision from state known by that time; the engine does not
     * generate implicit market-event rebalance notices.
     */
    struct TargetRebalanceEvent {
        MarketTimestamp available_at; ///< Simulated time when this cause became observable.
        PositionTargetKey key;        ///< Stable stream identity of the active target.
        IntentRevision revision;      ///< Active target revision at this event.
        TargetRebalanceCause cause;   ///< Explicit trigger selected by the caller or engine.

        /**
         * @brief Records one explicit reason to re-evaluate a target.
         * @param event_available_at Simulated availability time of this trigger.
         * @param target_key Stable identity of the active target stream.
         * @param target_revision Active target revision at the trigger time.
         * @param event_cause Fill, child-state, schedule, drift, or revision trigger.
         */
        constexpr TargetRebalanceEvent(const MarketTimestamp event_available_at,
                                       const PositionTargetKey &target_key,
                                       const IntentRevision target_revision,
                                       const TargetRebalanceCause event_cause) noexcept
            : available_at{event_available_at}, key{target_key}, revision{target_revision}, cause{event_cause} {}
    };

    /**
     * @brief Built-in trigger that evaluates a target only when a new revision arrives.
     *
     * Further reconciliation after fills, order changes, schedule events, or
     * drift requires a separately selected user policy.
     */
    struct OnTargetRevisionRebalance {
        static constexpr bool should_reconcile(const TargetRebalanceEvent &event) noexcept {
            return event.cause == TargetRebalanceCause::TargetRevision;
        }
    };

    static_assert(sizeof(TargetRebalanceCause) == 1);
    static_assert(std::is_trivially_copyable_v<TargetRebalanceEvent>);

} // namespace orvyquant

#endif
