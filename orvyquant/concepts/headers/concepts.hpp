#ifndef ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <concepts>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>

namespace orvyquant {

    enum class ExecutionId : std::uint64_t;
    class OrderAcceptanceCutoff;
    struct QuoteEvent;
    class ReplayEvent;
    struct CashPosting;
    struct FeeModelEvent;
    struct FeePosting;
    class Fill;
    class WorkingOrder;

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

    /// Proposes one fill on arrival using the available quote and its remaining size.
    template <typename Policy>
    concept OrderArrivalExecutionPolicy = requires(
        Policy& policy, const QuoteEvent& quote, const WorkingOrder& order,
        MarketTimestamp now, ExecutionId execution) {
        { policy.on_order_arrival(quote, order, MarketTimestamp{now}, ExecutionId{execution}) }
            -> std::same_as<std::optional<Fill>>;
    };

    /// Accepts a policy that proposes fills on observations or at order arrival.
    template <typename Policy>
    concept ReplayExecutionPolicy = OrderArrivalExecutionPolicy<Policy> ||
        requires(Policy& policy, const ReplayEvent& event, const WorkingOrder& order) {
            { std::invoke(policy, event, order, std::declval<MarketTimestamp>(),
                          std::declval<OrderAcceptanceCutoff>(), std::declval<ExecutionId>()) }
                -> std::same_as<std::optional<Fill>>;
        };

    /**
     * @brief A fee model that prepares postings and commits state after accounting succeeds.
     *
     * `prepare()` must not mutate durable model, order, or ledger state. Its proposal contains a
     * range of zero or more `FeePosting` values and any staged model state.
     * It must not retain references from the borrowed event. `commit()` consumes
     * the proposal and must not throw. The engine calls `commit()` only after
     * the associated execution transaction has succeeded. `commit()` must
     * not reenter the run's order or ledger mutation APIs.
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

    /// Computes the signed trade cash movement for one staged fill. The
    /// instrument-specific units, multiplier, currency, and rounding remain
    /// the caller's responsibility. It computes only; it must not mutate or
    /// reenter order or ledger state.
    template <typename Model>
    concept CashPostingModel = requires(
        Model& model, const Fill& fill, const WorkingOrder& before, const WorkingOrder& after) {
        { std::invoke(model, fill, before, after) } -> std::same_as<CashPosting>;
    };

}  // namespace orvyquant

#endif
