#ifndef ORVYQUANT_DOMAIN_STOP_TRIGGER_POLICY_HPP
#define ORVYQUANT_DOMAIN_STOP_TRIGGER_POLICY_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/headers/replay/replay_capabilities.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/replay/replay_feed.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Result of evaluating one delivered observation for an untriggered stop.
    struct StopTriggerDecision {
        Price observed_price; ///< Policy-selected observation value.
        Price trigger_level;  ///< Effective threshold evaluated by the policy.
        bool should_trigger{};
        bool has_trigger_level{};

        /// Returns a no-trigger decision with no trigger evidence.
        [[nodiscard]] static constexpr StopTriggerDecision no_trigger() noexcept { return {}; }

        /// Returns a trigger decision carrying the policy-selected observation value.
        [[nodiscard]] static constexpr StopTriggerDecision triggered_by(
                const Price observed, const Price threshold) noexcept {
            return StopTriggerDecision{.observed_price = observed, .trigger_level = threshold, .should_trigger = true, .has_trigger_level = true};
        }

        [[nodiscard]] constexpr bool triggered() const noexcept { return should_trigger; }
    };

    /// Failure categories returned by a custom stop-trigger model.
    enum class StopTriggerPolicyFailure : std::uint8_t {
        ModelFailure, ///< The user model could not evaluate the observation.
    };

    /// Why a custom stop-trigger model could not produce a valid decision.
    enum class StopTriggerPolicyIssue : std::uint8_t {
        ModelFailure,
        InvalidDecision,
    };

    /// Identifies a stop-trigger policy failure without retaining model-owned data.
    struct StopTriggerPolicyDiagnostic {
        MarketTimestamp available_at;
        OrderId order_id{};
        InstrumentId instrument_id{};
        StopTriggerPolicyIssue issue{};
    };

    static_assert(sizeof(StopTriggerDecision) <= 24);
    static_assert(std::is_trivially_copyable_v<StopTriggerDecision>);
    static_assert(sizeof(StopTriggerPolicyDiagnostic) <= 24);
    static_assert(std::is_trivially_copyable_v<StopTriggerPolicyDiagnostic>);

} // namespace orvyquant

#endif
