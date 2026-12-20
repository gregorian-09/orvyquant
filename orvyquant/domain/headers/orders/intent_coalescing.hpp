#ifndef ORVYQUANT_DOMAIN_INTENT_COALESCING_HPP
#define ORVYQUANT_DOMAIN_INTENT_COALESCING_HPP

#include "orvyquant/domain/headers/orders/hard_risk.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <new>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /**
     * @brief Indices a candidate producer classified as equivalent for one closing target.
     * @note The span and its storage need only remain valid during coalescing.
     */
    struct IntentEquivalentCandidateGroup {
        std::span<const std::size_t> candidate_indices; ///< Source candidate indices in this group.
    };

    /// One executable candidate with all equivalent source identities retained by index.
    struct CoalescedIntentCandidate {
        std::size_t representative_index; ///< Earliest candidate used for execution and first provenance index.
        std::vector<std::size_t> additional_provenance_indices; ///< Remaining source indices, empty for a singleton.

        /// Returns the representative plus any additional coalesced source indices.
        [[nodiscard]] std::size_t provenance_index_count() const noexcept {
            return 1U + additional_provenance_indices.size();
        }

        /**
         * @brief Returns one source index, with the representative at position zero.
         * @param position Index within the retained source provenance.
         * @return Original candidate index.
         * @throws std::out_of_range If `position` exceeds the provenance count.
         */
        [[nodiscard]] std::size_t provenance_index_at(const std::size_t position) const {
            return position == 0U ? representative_index
                                  : additional_provenance_indices.at(position - 1U);
        }
    };

    /// Invalid equivalence classification or inability to build a coalesced result.
    enum class IntentCoalescingError : std::uint8_t {
        InvalidGroup,          ///< A group has fewer than two candidates or an out-of-range index.
        DuplicateMembership,   ///< One candidate appears more than once or in multiple groups.
        IncompatibleRequests,  ///< Group members do not carry the same executable request.
        AllocationFailure,     ///< Result storage could not be allocated.
    };

    static_assert(sizeof(IntentCoalescingError) == 1);
    static_assert(std::is_trivially_copyable_v<IntentEquivalentCandidateGroup>);

    /**
     * @brief Coalesces producer-classified equivalent requests without losing provenance.
     * @param candidates Risk-compliant proposals in source collection order.
     * @param equivalent_groups Groups classified by the candidate producer from its decision context.
     * @return Singleton or coalesced candidates in first-source order, or a typed validation failure.
     *
     * Every provided group must contain at least two unique in-range indices,
     * must not overlap another group, and must carry an identical `OrderRequest`
     * for each member. Unlisted candidates remain independent. Every input
     * index appears exactly once in the result; coalescing never merges source
     * identities. Classification of the same closing target remains the
     * producer's responsibility.
     */
    [[nodiscard]] inline Result<std::vector<CoalescedIntentCandidate>, IntentCoalescingError>
    coalesce_equivalent_intents(
            const std::span<const RiskCandidate> candidates,
            const std::span<const IntentEquivalentCandidateGroup> equivalent_groups) {
        using Outcome = Result<std::vector<CoalescedIntentCandidate>, IntentCoalescingError>;
        std::vector<CoalescedIntentCandidate> coalesced;
        try {
            std::vector<std::uint8_t> assigned(candidates.size(), 0U);
            for (const auto &group : equivalent_groups) {
                if (group.candidate_indices.size() < 2U) {
                    return Outcome::failure(IntentCoalescingError::InvalidGroup);
                }
                std::vector<std::size_t> provenance;
                provenance.reserve(group.candidate_indices.size());
                const auto first_index = group.candidate_indices.front();
                if (first_index >= candidates.size() ||
                    std::cmp_greater(first_index, std::numeric_limits<std::ptrdiff_t>::max())) {
                    return Outcome::failure(IntentCoalescingError::InvalidGroup);
                }
                const auto first_candidate = std::ranges::next(
                        candidates.begin(), static_cast<std::ptrdiff_t>(first_index));
                for (const auto candidate_index : group.candidate_indices) {
                    if (candidate_index >= candidates.size() ||
                        std::cmp_greater(candidate_index, std::numeric_limits<std::ptrdiff_t>::max())) {
                        return Outcome::failure(IntentCoalescingError::InvalidGroup);
                    }
                    if (assigned.at(candidate_index) != 0U) {
                        return Outcome::failure(IntentCoalescingError::DuplicateMembership);
                    }
                    const auto candidate = std::ranges::next(
                            candidates.begin(), static_cast<std::ptrdiff_t>(candidate_index));
                    if (candidate->request != first_candidate->request) {
                        return Outcome::failure(IntentCoalescingError::IncompatibleRequests);
                    }
                    assigned.at(candidate_index) = 1U;
                    provenance.push_back(candidate_index);
                }
                std::ranges::sort(provenance);
                const auto representative_index = provenance.front();
                provenance.erase(provenance.begin());
                coalesced.push_back(CoalescedIntentCandidate{
                        .representative_index = representative_index,
                        .additional_provenance_indices = std::move(provenance),
                });
            }

            for (std::size_t index = 0; index < candidates.size(); ++index) {
                if (assigned.at(index) == 0U) {
                    coalesced.push_back(CoalescedIntentCandidate{
                            .representative_index = index,
                            .additional_provenance_indices = {},
                    });
                }
            }
            std::ranges::sort(coalesced, {}, &CoalescedIntentCandidate::representative_index);
        } catch (const std::bad_alloc &) {
            return Outcome::failure(IntentCoalescingError::AllocationFailure);
        } catch (const std::length_error &) {
            return Outcome::failure(IntentCoalescingError::AllocationFailure);
        }
        return Outcome::success(std::move(coalesced));
    }

} // namespace orvyquant

#endif
