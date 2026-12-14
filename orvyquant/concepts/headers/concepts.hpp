#ifndef ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP

#include "orvyquant/concepts/headers/numeric_concepts.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/accounting/lifecycle_posting.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/execution/depth_replenishment.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"
#include "orvyquant/domain/headers/instruments/calendar.hpp"
#include "orvyquant/domain/headers/instruments/instrument_lifecycle.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"

#include <concepts>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /// Observable state returned by a user-supplied trading calendar.
    enum class TradingPhase : std::uint8_t {
        Closed, PreOpen, OpeningAuction, Continuous, ClosingAuction, PostClose, Halted
    };

    /// Calendar state at one simulated instant, including its containing session bounds.
    struct TradingCalendarState {
        TradingPhase phase{}; ///< Open, closed, auction, or halted state.
        std::uint64_t session_key{}; ///< Stable user-defined session identity; zero means no session.
        std::optional<MarketTimestamp> session_open; ///< Scheduled opening instant, if known.
        std::optional<MarketTimestamp> session_close; ///< Scheduled closing instant, if known.
    };

    enum class BookId : std::uint32_t;
    enum class BookSide : std::uint8_t;
    enum class ExecutionId : std::uint64_t;
    enum class InstrumentId : std::uint32_t;
    struct DepthBookKey;
    struct DepthLevel;
    class DepthLevelLiquidity;
    class OrderAcceptanceCutoff;
    struct QuoteEvent;
    class ReplayEvent;
    struct CashPosting;
    struct FeeModelEvent;
    struct FeePosting;
    class Fill;
    class WorkingOrder;

    /// User-supplied model for sessions, breaks, auctions, time zones, and DST transitions.
    template <typename Calendar>
    concept TradingCalendarModel = requires(const Calendar& calendar, MarketTimestamp at) {
        { calendar.state_at(at) } -> std::same_as<TradingCalendarState>;
        { calendar.next_transition_after(at) } -> std::same_as<std::optional<MarketTimestamp>>;
    };

    /// User-supplied settlement business-day calendar for one currency, pair, venue, or product.
    template <typename Calendar>
    concept SettlementCalendarModel = requires(const Calendar& calendar, SettlementDate date,
                                                std::int32_t days) {
        { calendar.is_business_day(date) } -> std::same_as<bool>;
        { calendar.advance_business_days(date, days) } -> std::same_as<std::optional<SettlementDate>>;
    };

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

    /// Resolves an instrument's fixed tick size, or returns empty if unavailable.
    template <typename Lookup>
    concept MidpointTickLookup = requires(Lookup& lookup, InstrumentId instrument) {
        { std::invoke(lookup, InstrumentId{instrument}) } noexcept -> std::same_as<std::optional<TickSize>>;
    };

    /// Estimates a quote's shared midpoint size. Empty permits an uncapped fill.
    template <typename Model>
    concept MidpointSizeModel = requires(Model& model, const std::optional<Quantity>& bid,
                                         const std::optional<Quantity>& ask) {
        { std::invoke(model, bid, ask) } noexcept -> std::same_as<std::optional<Quantity>>;
    };

    /// Computes how much prior consumption to retain after a positive size update.
    /// A policy returns at most `input.consumed` and leaves run state unchanged.
    template <typename Policy>
    concept DepthReplenishmentPolicy = requires(const Policy& policy, const DepthReplenishmentInput& input) {
        { std::invoke(policy, input) } -> std::same_as<Quantity>;
    };

    /// Reads simulated liquidity for an observed level without mutating the replay state.
    template <typename Lookup>
    concept DepthSweepLiquidityLookup = requires(Lookup& lookup, const DepthBookKey& book,
                                                 const BookSide& side, const DepthLevel& level) {
        { lookup(book, side, level) } -> std::same_as<DepthLevelLiquidity>;
    };

    /// Selects one book in the arriving order's instrument, or leaves it unrouted.
    template <typename Router>
    concept DepthOrderRouter = requires(Router& route, const WorkingOrder& order) {
        { std::invoke(route, order) } -> std::same_as<std::optional<BookId>>;
    };

    /// Lets a stateful policy acquire exclusive use for one replay invocation.
    template <typename Policy>
    concept ReplayPolicyLifecycle = requires(Policy& policy) {
        { policy.try_begin_replay() } noexcept -> std::same_as<bool>;
        { policy.end_replay() } noexcept -> std::same_as<void>;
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

    /**
     * @brief Stages one instrument-lifecycle event into atomic accounting intents.
     *
     * `prepare()` is read-only and must not retain event, terms, or ledger
     * references. The engine commits `Proposal` only after the ledger reports
     * a newly applied event; its no-throw `commit()` may not reenter ledger
     * mutation. For correction or cancellation revisions, custom models can
     * inspect the superseded event and its committed plan through the ledger
     * and prepare compensating postings; the original history remains intact.
     * Custom family adapters use this same posting boundary.
     * @tparam Model Implementation with a staged `Proposal` type.
     */
    template <typename Model>
    concept InstrumentLifecycleModel =
        requires {
            typename Model::Proposal;
        } &&
        requires(const Model& model, Model& mutable_model,
                 const InstrumentLifecycleEvent& event,
                 const InstrumentTermsRevision& terms,
                 const PortfolioLedger& ledger,
                 const typename Model::Proposal& proposal) {
            { model.prepare(event, terms, ledger) }
                -> std::same_as<Result<typename Model::Proposal, LifecycleDiagnostic>>;
            { proposal.postings() } -> std::same_as<const LifecyclePostingPlan&>;
            { mutable_model.commit(std::declval<typename Model::Proposal&&>()) } noexcept
                -> std::same_as<void>;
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
