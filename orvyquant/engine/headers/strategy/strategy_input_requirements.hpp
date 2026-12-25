#ifndef ORVYQUANT_ENGINE_STRATEGY_INPUT_REQUIREMENTS_HPP
#define ORVYQUANT_ENGINE_STRATEGY_INPUT_REQUIREMENTS_HPP

#include "orvyquant/domain/headers/replay/replay_capabilities.hpp"

#include <initializer_list>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /**
     * @brief Identifies one strategy input requirement absent from a run's feed contract.
     *
     * `required` contains the instrument and complete capability mask declared
     * by the strategy. If the feed omits any requested capability, replay
     * returns this diagnostic before `on_start` or event delivery.
     */
    struct StrategyInputRequirementDiagnostic {
        InstrumentReplayCapabilities required; ///< Required capabilities not covered by the feed.
    };

    /**
     * @brief Owns the historical input capabilities required by a strategy.
     *
     * Requirements are explicit per instrument. They are checked against the
     * caller-declared feed contract, never inferred by scanning replay events.
     * A satisfied capability declaration does not guarantee a sample at every
     * timestamp or a complete, gap-free history. Empty masks add no requirement.
     */
    class StrategyInputRequirements {
    public:
        /// Declares no required historical inputs.
        [[nodiscard]] static StrategyInputRequirements none() {
            return StrategyInputRequirements{std::vector<InstrumentReplayCapabilities>{}};
        }

        /**
         * @brief Requires the listed capabilities for their respective instruments.
         * @param requirements Per-instrument capability masks to check.
         */
        [[nodiscard]] static StrategyInputRequirements for_instruments(
                const std::initializer_list<InstrumentReplayCapabilities> requirements) {
            return StrategyInputRequirements{
                    std::vector<InstrumentReplayCapabilities>{requirements}};
        }

        /**
         * @brief Requires an owned, dynamically assembled capability list.
         * @param requirements Per-instrument capability masks to check.
         */
        [[nodiscard]] static StrategyInputRequirements for_instruments(
                std::vector<InstrumentReplayCapabilities> requirements) {
            return StrategyInputRequirements{std::move(requirements)};
        }

        /**
         * @brief Finds the first strategy requirement absent from the declared feed.
         * @param available Capabilities declared by the input source for this run.
         * @return The first unmet requirement, or empty when all are supported.
         */
        [[nodiscard]] std::optional<StrategyInputRequirementDiagnostic>
        first_unsatisfied_by(const ReplayInputCapabilities &available) const noexcept {
            for (const auto &requirement : requirements_) {
                if (!requirement.mask.is_empty() &&
                    !available.includes(requirement.instrument_id, requirement.mask)) {
                    return StrategyInputRequirementDiagnostic{.required = requirement};
                }
            }
            return std::nullopt;
        }

    private:
        explicit StrategyInputRequirements(
                std::vector<InstrumentReplayCapabilities> requirements)
            : requirements_{std::move(requirements)} {}

        std::vector<InstrumentReplayCapabilities> requirements_;
    };

    static_assert(sizeof(StrategyInputRequirementDiagnostic) <= 8);
    static_assert(std::is_trivially_copyable_v<StrategyInputRequirementDiagnostic>);

} // namespace orvyquant

#endif
