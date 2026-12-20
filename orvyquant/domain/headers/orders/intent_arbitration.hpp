#ifndef ORVYQUANT_DOMAIN_INTENT_ARBITRATION_HPP
#define ORVYQUANT_DOMAIN_INTENT_ARBITRATION_HPP

#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/concepts/headers/concepts.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Pair of candidate indices that an upstream policy has classified as conflicting.
    struct IntentConflictPair {
        std::size_t first;  ///< First index into the candidate batch.
        std::size_t second; ///< Distinct second index into the candidate batch.

        friend constexpr bool operator==(const IntentConflictPair &,
                                         const IntentConflictPair &) noexcept = default;
    };

    /// Why a candidate was excluded from the arbitration result.
    enum class IntentArbitrationReason : std::uint8_t {
        ConflictWithoutArbitrator, ///< Default behavior rejects every conflicted candidate.
        NotSelectedByArbitrator,   ///< The configured policy omitted this candidate.
    };

    /// Diagnostic retaining the original candidate's stable batch index.
    struct IntentArbitrationDiagnostic {
        std::size_t candidate_index;       ///< Index in the input candidate range.
        IntentArbitrationReason reason;    ///< Default conflict or policy selection outcome.
    };

    /// Invalid input, policy output, or allocation failure during arbitration.
    enum class IntentArbitrationError : std::uint8_t {
        InvalidConflictGraph, ///< Edge index is invalid, self-referential, or duplicated.
        InvalidSelection,     ///< The policy selected an invalid index or a conflicting pair.
        PolicyFailure,        ///< The configured policy could not make a decision.
        AllocationFailure,    ///< Result storage could not be allocated.
    };

    /// Selected candidates and diagnostics, each expressed in original batch order.
    struct IntentArbitrationDecision {
        std::vector<std::size_t> selected_indices; ///< Candidates eligible for subsequent admission.
        std::vector<IntentArbitrationDiagnostic> diagnostics; ///< Excluded candidate outcomes.
    };

    static_assert(sizeof(IntentArbitrationReason) == 1);
    static_assert(sizeof(IntentArbitrationError) == 1);
    static_assert(std::is_trivially_copyable_v<IntentConflictPair>);
    static_assert(std::is_trivially_copyable_v<IntentArbitrationDiagnostic>);

    namespace detail {

        [[nodiscard]] inline Result<void, IntentArbitrationError> validate_conflicts(
                const std::size_t candidate_count,
                const std::span<const IntentConflictPair> conflicts) noexcept {
            using Outcome = Result<void, IntentArbitrationError>;
            try {
                std::vector<IntentConflictPair> ordered_conflicts;
                ordered_conflicts.reserve(conflicts.size());
                for (const auto &conflict : conflicts) {
                    if (conflict.first >= candidate_count || conflict.second >= candidate_count ||
                        conflict.first == conflict.second) {
                        return Outcome::failure(IntentArbitrationError::InvalidConflictGraph);
                    }
                    ordered_conflicts.push_back(IntentConflictPair{
                            .first = std::min(conflict.first, conflict.second),
                            .second = std::max(conflict.first, conflict.second),
                    });
                }
                std::ranges::sort(ordered_conflicts, [](const IntentConflictPair &left,
                                                        const IntentConflictPair &right) noexcept {
                    return left.first < right.first ||
                           (left.first == right.first && left.second < right.second);
                });
                for (std::size_t index = 1; index < ordered_conflicts.size(); ++index) {
                    if (ordered_conflicts.at(index - 1U) == ordered_conflicts.at(index)) {
                        return Outcome::failure(IntentArbitrationError::InvalidConflictGraph);
                    }
                }
            } catch (const std::bad_alloc &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            } catch (const std::length_error &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            }
            return Outcome::success();
        }

        [[nodiscard]] inline Result<IntentArbitrationDecision, IntentArbitrationError>
        default_intent_arbitration(
                const std::size_t candidate_count,
                const std::span<const IntentConflictPair> conflicts) {
            using Outcome = Result<IntentArbitrationDecision, IntentArbitrationError>;
            IntentArbitrationDecision decision;
            try {
                std::vector<std::uint8_t> conflicted(candidate_count, 0U);
                for (const auto &conflict : conflicts) {
                    conflicted.at(conflict.first) = 1U;
                    conflicted.at(conflict.second) = 1U;
                }
                std::size_t conflict_count{};
                for (const auto is_conflicted : conflicted) {
                    conflict_count += is_conflicted != 0U ? 1U : 0U;
                }
                decision.selected_indices.reserve(candidate_count - conflict_count);
                decision.diagnostics.reserve(conflict_count);
                for (std::size_t index = 0; index < candidate_count; ++index) {
                    if (conflicted.at(index) == 0U) {
                        decision.selected_indices.push_back(index);
                    } else {
                        decision.diagnostics.push_back(IntentArbitrationDiagnostic{
                                .candidate_index = index,
                                .reason = IntentArbitrationReason::ConflictWithoutArbitrator,
                        });
                    }
                }
            } catch (const std::bad_alloc &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            } catch (const std::length_error &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            }
            return Outcome::success(std::move(decision));
        }

        [[nodiscard]] inline Result<IntentArbitrationDecision, IntentArbitrationError>
        validate_arbitrator_selection(
                const std::size_t candidate_count,
                const std::span<const IntentConflictPair> conflicts,
                const std::span<const std::size_t> proposed) {
            using Outcome = Result<IntentArbitrationDecision, IntentArbitrationError>;
            IntentArbitrationDecision decision;
            try {
                std::vector<std::uint8_t> selected(candidate_count, 0U);
                for (const auto index : proposed) {
                    if (index >= candidate_count || selected.at(index) != 0U) {
                        return Outcome::failure(IntentArbitrationError::InvalidSelection);
                    }
                    selected.at(index) = 1U;
                }
                for (const auto &conflict : conflicts) {
                    if (selected.at(conflict.first) != 0U && selected.at(conflict.second) != 0U) {
                        return Outcome::failure(IntentArbitrationError::InvalidSelection);
                    }
                }
                decision.selected_indices.reserve(proposed.size());
                decision.diagnostics.reserve(candidate_count - proposed.size());
                for (std::size_t index = 0; index < candidate_count; ++index) {
                    if (selected.at(index) != 0U) {
                        decision.selected_indices.push_back(index);
                    } else {
                        decision.diagnostics.push_back(IntentArbitrationDiagnostic{
                                .candidate_index = index,
                                .reason = IntentArbitrationReason::NotSelectedByArbitrator,
                        });
                    }
                }
            } catch (const std::bad_alloc &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            } catch (const std::length_error &) {
                return Outcome::failure(IntentArbitrationError::AllocationFailure);
            }
            return Outcome::success(std::move(decision));
        }

    } // namespace detail

    /**
     * @brief Resolves a caller-classified conflict graph with a custom policy.
     * @tparam Arbitrator Const policy returning selected candidate indices.
     * @param arbitrator User-defined conflict-resolution behavior.
     * @param candidates Risk-compliant proposals in source collection order.
     * @param conflicts Pairwise conflicts classified from the immutable decision context.
     * @return Selected candidates and diagnostics, or a malformed-input/policy error.
     * @note Returned selections are revalidated against hard risk before order admission.
     */
    template <IntentArbitratorPolicy Arbitrator>
    [[nodiscard]] Result<IntentArbitrationDecision, IntentArbitrationError>
    arbitrate_intents(const Arbitrator &arbitrator,
                      const std::span<const RiskCandidate> candidates,
                      const std::span<const IntentConflictPair> conflicts) {
        using Outcome = Result<IntentArbitrationDecision, IntentArbitrationError>;
        const auto valid_conflicts = detail::validate_conflicts(candidates.size(), conflicts);
        if (!valid_conflicts) {
            return Outcome::failure(valid_conflicts.error());
        }
        auto proposed = arbitrator.resolve(candidates, conflicts);
        if (!proposed) {
            return Outcome::failure(proposed.error());
        }
        return detail::validate_arbitrator_selection(candidates.size(), conflicts,
                                                      proposed.value());
    }

    /**
     * @brief Applies the generic no-arbitrator policy to a conflict graph.
     * @param candidates Risk-compliant proposals in source collection order.
     * @param conflicts Pairwise conflicts classified from the immutable decision context.
     * @return All unconflicted proposals and diagnostics for every conflicted proposal.
     */
    [[nodiscard]] inline Result<IntentArbitrationDecision, IntentArbitrationError>
    arbitrate_intents(const std::span<const RiskCandidate> candidates,
                      const std::span<const IntentConflictPair> conflicts) {
        using Outcome = Result<IntentArbitrationDecision, IntentArbitrationError>;
        const auto valid_conflicts = detail::validate_conflicts(candidates.size(), conflicts);
        if (!valid_conflicts) {
            return Outcome::failure(valid_conflicts.error());
        }
        return detail::default_intent_arbitration(candidates.size(), conflicts);
    }

} // namespace orvyquant

#endif
