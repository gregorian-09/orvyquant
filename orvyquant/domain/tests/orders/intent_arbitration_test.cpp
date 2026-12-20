#include "orvyquant/domain/headers/orders/intent_arbitration.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    /** @brief Creates distinct, valid risk candidates in callback order. */
    RiskCandidate candidate(const std::uint64_t sequence) {
        const auto quantity = test_support::must_have_value(Quantity::from_scaled_units(1));
        const auto request = test_support::must_have_value(
                OrderRequest::market(InstrumentId{42}, OrderSide::Buy, quantity));
        return RiskCandidate{
                .source = OrderSubmissionId{.sequence = sequence,
                                            .submitter = OrderSubmitterId{1}},
                .request = request,
        };
    }

    struct FixedArbitrator {
        std::vector<std::size_t> selected;
        bool fail{};

        [[nodiscard]] Result<std::vector<std::size_t>, IntentArbitrationError>
        resolve([[maybe_unused]] const std::span<const RiskCandidate> candidates,
                [[maybe_unused]] const std::span<const IntentConflictPair> conflicts) const noexcept {
            if (fail) {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::failure(
                        IntentArbitrationError::PolicyFailure);
            }
            try {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::success(selected);
            } catch (const std::bad_alloc &) {
                return Result<std::vector<std::size_t>, IntentArbitrationError>::failure(
                        IntentArbitrationError::AllocationFailure);
            }
        }
    };

    static_assert(IntentArbitratorPolicy<FixedArbitrator>);
    static_assert(!IntentArbitratorPolicy<int>);

    /** @brief Checks a typed failure without allowing a broken test result to escape. */
    bool has_error(const Result<IntentArbitrationDecision, IntentArbitrationError> &result,
                   const IntentArbitrationError expected) noexcept {
        if (result.has_value()) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    /** @brief The generic policy keeps independent candidates and reports every conflict member. */
    bool default_policy_rejects_conflicts_and_keeps_unrelated_candidates() {
        const std::array candidates{candidate(1), candidate(2), candidate(3), candidate(4)};
        constexpr std::array conflicts{IntentConflictPair{.first = 0, .second = 1},
                                       IntentConflictPair{.first = 1, .second = 2}};
        const auto result = arbitrate_intents(candidates, conflicts);
        return result && result.value().selected_indices == std::vector<std::size_t>{3} &&
               result.value().diagnostics.size() == 3 &&
               result.value().diagnostics.at(0).candidate_index == 0 &&
               result.value().diagnostics.at(1).candidate_index == 1 &&
               result.value().diagnostics.at(2).candidate_index == 2 &&
               result.value().diagnostics.at(1).reason ==
                       IntentArbitrationReason::ConflictWithoutArbitrator &&
               conflicts.at(0) == IntentConflictPair{.first = 0, .second = 1} &&
               conflicts.at(1) == IntentConflictPair{.first = 1, .second = 2};
    }

    /** @brief A policy may choose a compatible subset; output is restored to source order. */
    bool custom_policy_selects_compatible_candidates_in_source_order() {
        const std::array candidates{candidate(1), candidate(2), candidate(3)};
        constexpr std::array conflicts{IntentConflictPair{.first = 0, .second = 1}};
        const FixedArbitrator arbitrator{.selected = {2, 1}};
        const auto result = arbitrate_intents(arbitrator, candidates, conflicts);
        return result && result.value().selected_indices == std::vector<std::size_t>{1, 2} &&
               result.value().diagnostics.size() == 1 &&
               result.value().diagnostics.at(0).candidate_index == 0;
    }

    /** @brief Malformed conflict graphs and policy selections fail without a partial decision. */
    bool malformed_graphs_and_selections_are_rejected() {
        const std::array candidates{candidate(1), candidate(2)};
        constexpr std::array self_conflict{IntentConflictPair{.first = 0, .second = 0}};
        constexpr std::array duplicate_conflicts{IntentConflictPair{.first = 0, .second = 1},
                                                  IntentConflictPair{.first = 1, .second = 0}};
        constexpr std::array out_of_range_conflict{IntentConflictPair{.first = 0, .second = 2}};
        const auto self_result = arbitrate_intents(candidates, self_conflict);
        const auto duplicate_result = arbitrate_intents(candidates, duplicate_conflicts);
        const auto range_result = arbitrate_intents(candidates, out_of_range_conflict);
        const FixedArbitrator conflicting_choice{.selected = {0, 1}};
        const auto selection_result = arbitrate_intents(conflicting_choice, candidates,
                                                         std::span{duplicate_conflicts}.first(1));
        const FixedArbitrator out_of_range_choice{.selected = {2}};
        const auto invalid_index_result = arbitrate_intents(out_of_range_choice, candidates,
                                                             std::span<const IntentConflictPair>{});
        const FixedArbitrator failed_policy{.selected = {}, .fail = true};
        const auto policy_failure = arbitrate_intents(failed_policy, candidates,
                                                       std::span<const IntentConflictPair>{});
        return has_error(self_result, IntentArbitrationError::InvalidConflictGraph) &&
               has_error(duplicate_result, IntentArbitrationError::InvalidConflictGraph) &&
               has_error(range_result, IntentArbitrationError::InvalidConflictGraph) &&
               has_error(selection_result, IntentArbitrationError::InvalidSelection) &&
               has_error(invalid_index_result, IntentArbitrationError::InvalidSelection) &&
               has_error(policy_failure, IntentArbitrationError::PolicyFailure);
    }

} // namespace

int main() {
    return default_policy_rejects_conflicts_and_keeps_unrelated_candidates() &&
                           custom_policy_selects_compatible_candidates_in_source_order() &&
                           malformed_graphs_and_selections_are_rejected()
                   ? 0
                   : 1;
}
