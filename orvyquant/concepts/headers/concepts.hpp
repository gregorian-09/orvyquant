#ifndef ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP

#include <concepts>
#include <ranges>
#include <type_traits>
#include <utility>

namespace orvyquant {

    class ReplayEvent;
    struct FeeModelEvent;
    struct FeePosting;

    /// Accepts integral types other than `bool`, including qualified integers.
    template <typename T>
    concept NonBooleanInteger = std::integral<T> && !std::same_as<std::remove_cv_t<T>, bool>;

    /// Accepts single-pass ranges whose values are `ReplayEvent` and whose
    /// elements, including proxies, can be read through a const event reference.
    template <typename Range>
    concept ReplayEventRange =
        std::ranges::input_range<Range> &&
        std::same_as<std::ranges::range_value_t<Range>, ReplayEvent> &&
        std::convertible_to<std::ranges::range_reference_t<Range>, const ReplayEvent&>;

    /**
     * @brief A fee model that prepares postings and commits state after accounting succeeds.
     *
     * `prepare()` must not mutate durable model state. Its proposal contains a
     * range of zero or more `FeePosting` values and any staged model state.
     * It must not retain references from the borrowed event. `commit()` consumes
     * the proposal and must not throw. The engine calls `commit()` only after
     * the associated execution transaction has succeeded.
     * @tparam Model Implementation with a staged `Proposal` type.
     */
    template <typename Model>
    concept FeeModel =
        requires {
            typename Model::Proposal;
        } &&
        requires(const Model& model, Model& mutable_model, const FeeModelEvent& event,
                 const typename Model::Proposal& proposal) {
            { model.prepare(event) } -> std::same_as<typename Model::Proposal>;
            { proposal.postings() } -> std::ranges::input_range;
            requires std::same_as<std::ranges::range_value_t<decltype(proposal.postings())>, FeePosting>;
            { mutable_model.commit(std::declval<typename Model::Proposal&&>()) } noexcept -> std::same_as<void>;
        };

}  // namespace orvyquant

#endif
