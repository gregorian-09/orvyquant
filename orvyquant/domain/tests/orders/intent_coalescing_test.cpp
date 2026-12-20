#include "orvyquant/domain/headers/orders/intent_coalescing.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    struct CandidateSpec {
        std::uint64_t sequence;
        std::uint64_t quantity_units;
    };

    /** @brief Creates a distinct source identity with the requested sell quantity. */
    RiskCandidate candidate_with_quantity(const CandidateSpec spec) {
        const auto quantity = test_support::must_have_value(
                Quantity::from_scaled_units(spec.quantity_units));
        const auto request = test_support::must_have_value(
                OrderRequest::market(InstrumentId{42}, OrderSide::Sell, quantity));
        return RiskCandidate{
                .source = OrderSubmissionId{.sequence = spec.sequence,
                                            .submitter = OrderSubmitterId{7}},
                .request = request,
        };
    }

    /** @brief Creates a distinct source identity with a ten-unit sell request. */
    RiskCandidate candidate(const std::uint64_t sequence) {
        return candidate_with_quantity(CandidateSpec{
                .sequence = sequence,
                .quantity_units = 10,
        });
    }

    /** @brief Reads a typed error without allowing an invalid Result access to escape. */
    bool has_error(
            const Result<std::vector<CoalescedIntentCandidate>, IntentCoalescingError> &result,
            const IntentCoalescingError expected) noexcept {
        if (result.has_value()) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    /** @brief Coalescing keeps all source identities and orders groups by first occurrence. */
    bool equivalent_requests_coalesce_without_losing_provenance() {
        const std::array candidates{candidate(1), candidate(2), candidate(3),
                                    candidate_with_quantity(CandidateSpec{
                                            .sequence = 4,
                                            .quantity_units = 20,
                                    })};
        constexpr std::array<std::size_t, 2> equivalent_indices{2U, 0U};
        const std::array groups{IntentEquivalentCandidateGroup{
                .candidate_indices = equivalent_indices,
        }};
        const auto result = coalesce_equivalent_intents(candidates, groups);
        const auto *first_source = std::get_if<OrderSubmissionId>(&candidates.at(0).source);
        const auto *third_source = std::get_if<OrderSubmissionId>(&candidates.at(2).source);
        if (first_source == nullptr || third_source == nullptr) {
            return false;
        }
        return result && result.value().size() == 3U &&
               result.value().at(0).representative_index == 0U &&
               result.value().at(0).provenance_index_count() == 2U &&
               result.value().at(0).provenance_index_at(0U) == 0U &&
               result.value().at(0).provenance_index_at(1U) == 2U &&
               result.value().at(1).representative_index == 1U &&
               result.value().at(1).provenance_index_count() == 1U &&
               result.value().at(1).additional_provenance_indices.empty() &&
               result.value().at(1).provenance_index_at(0U) == 1U &&
               result.value().at(2).representative_index == 3U &&
               result.value().at(2).provenance_index_count() == 1U &&
               result.value().at(2).additional_provenance_indices.empty() &&
               result.value().at(2).provenance_index_at(0U) == 3U &&
               first_source->sequence == 1U && *first_source != *third_source;
    }

    /** @brief Empty input produces an empty successful result. */
    bool empty_candidate_batch_coalesces_to_empty_output() {
        const std::array<RiskCandidate, 0> candidates{};
        const std::array<IntentEquivalentCandidateGroup, 0> groups{};
        const auto result = coalesce_equivalent_intents(candidates, groups);
        return result && result.value().empty();
    }

    /** @brief Invalid groups fail for singleton, out-of-range, duplicate, and unequal requests. */
    bool invalid_equivalence_groups_are_rejected() {
        const std::array candidates{candidate(1), candidate(2), candidate_with_quantity(CandidateSpec{
                                                                     .sequence = 3,
                                                                     .quantity_units = 20,
                                                             })};
        constexpr std::array<std::size_t, 1> singleton_indices{0U};
        constexpr std::array<std::size_t, 2> out_of_range_indices{0U, 3U};
        constexpr std::array<std::size_t, 2> first_group_indices{0U, 1U};
        constexpr std::array<std::size_t, 2> overlapping_group_indices{1U, 2U};
        constexpr std::array<std::size_t, 2> duplicate_group_indices{0U, 0U};
        constexpr std::array<std::size_t, 2> incompatible_indices{0U, 2U};
        const std::array singleton{IntentEquivalentCandidateGroup{
                .candidate_indices = singleton_indices,
        }};
        const std::array out_of_range{IntentEquivalentCandidateGroup{
                .candidate_indices = out_of_range_indices,
        }};
        const std::array overlap{IntentEquivalentCandidateGroup{
                                           .candidate_indices = first_group_indices,
                                   },
                                 IntentEquivalentCandidateGroup{
                                         .candidate_indices = overlapping_group_indices,
                                 }};
        const std::array duplicate{IntentEquivalentCandidateGroup{
                .candidate_indices = duplicate_group_indices,
        }};
        const std::array incompatible{IntentEquivalentCandidateGroup{
                .candidate_indices = incompatible_indices,
        }};
        return has_error(coalesce_equivalent_intents(candidates, singleton),
                         IntentCoalescingError::InvalidGroup) &&
               has_error(coalesce_equivalent_intents(candidates, out_of_range),
                         IntentCoalescingError::InvalidGroup) &&
               has_error(coalesce_equivalent_intents(candidates, overlap),
                         IntentCoalescingError::DuplicateMembership) &&
               has_error(coalesce_equivalent_intents(candidates, duplicate),
                         IntentCoalescingError::DuplicateMembership) &&
               has_error(coalesce_equivalent_intents(candidates, incompatible),
                         IntentCoalescingError::IncompatibleRequests);
    }

} // namespace

int main() {
    return equivalent_requests_coalesce_without_losing_provenance() &&
                           empty_candidate_batch_coalesces_to_empty_output() &&
                           invalid_equivalence_groups_are_rejected()
                   ? 0
                   : 1;
}
