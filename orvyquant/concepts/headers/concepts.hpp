#ifndef ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP

#include "orvyquant/concepts/headers/numeric_concepts.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/latency_time.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/accounting/lifecycle_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/accounting/capital_policy.hpp"
#include "orvyquant/domain/headers/accounting/valuation.hpp"
#include "orvyquant/domain/headers/accounting/currency_conversion.hpp"
#include "orvyquant/domain/headers/accounting/cost_basis.hpp"
#include "orvyquant/domain/headers/accounting/cash_asset_pnl.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_pnl.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/results/trade_cost_allocation.hpp"
#include "orvyquant/domain/headers/results/trade_net_outcome.hpp"
#include "orvyquant/domain/headers/results/trade_statistics.hpp"
#include "orvyquant/domain/headers/results/portfolio_return_series.hpp"
#include "orvyquant/domain/headers/results/historical_tail_risk.hpp"
#include "orvyquant/domain/headers/results/experiment_selection.hpp"
#include "orvyquant/domain/headers/results/cscv_pbo.hpp"
#include "orvyquant/domain/headers/results/trade_outcome.hpp"
#include "orvyquant/domain/headers/replay/latency_profile.hpp"
#include "orvyquant/domain/headers/replay/latency_intervals.hpp"
#include "orvyquant/domain/headers/replay/stochastic_latency_profile.hpp"
#include "orvyquant/domain/headers/replay/latency_routes.hpp"
#include "orvyquant/domain/headers/replay/report_delivery.hpp"
#include "orvyquant/domain/headers/replay/order_eligibility.hpp"
#include "orvyquant/domain/headers/execution/depth_replenishment.hpp"
#include "orvyquant/domain/headers/execution/stop_trigger_policy.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"
#include "orvyquant/domain/headers/instruments/calendar.hpp"
#include "orvyquant/domain/headers/instruments/instrument_lifecycle.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/orders/order_validation.hpp"
#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/headers/orders/portfolio_allocator.hpp"
#include "orvyquant/domain/headers/orders/target_order_template.hpp"
#include "orvyquant/domain/headers/orders/target_rebalance_policy.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    class StrategyLifecycleContext;
    class StrategySubscriptions;
    class StrategyInputRequirements;
    class ReplayEvent;
    class ExecutionReplayContext;

    /// Accepts the `void` event callback shape used by strategy replay APIs.
    template <typename Handler>
    concept StrategyEventHandler = requires(
            Handler &handler, const ReplayEvent &event,
            const ExecutionReplayContext &context) {
        { std::invoke(handler, event, context) } -> std::same_as<void>;
    };

    /**
     * @brief Accepts optional structural strategy start and finish hooks.
     *
     * A strategy may provide either hook or neither. A present hook accepts a
     * borrowed `StrategyLifecycleContext` and returns `void`; exceptions follow
     * the replay callback exception contract.
     */
    namespace detail {

        template <typename Strategy>
        concept OptionalStrategyStartHook =
                (!requires(Strategy &strategy, const StrategyLifecycleContext &context) {
                    strategy.on_start(context);
                }) || requires(Strategy &strategy, const StrategyLifecycleContext &context) {
                    { strategy.on_start(context) } -> std::same_as<void>;
                };

        template <typename Strategy>
        concept OptionalStrategyFinishHook =
                (!requires(Strategy &strategy, const StrategyLifecycleContext &context) {
                    strategy.on_finish(context);
                }) || requires(Strategy &strategy, const StrategyLifecycleContext &context) {
                    { strategy.on_finish(context) } -> std::same_as<void>;
                };

    } // namespace detail

    template <typename Strategy>
    concept StrategyLifecycleHooks = detail::OptionalStrategyStartHook<Strategy> &&
                                     detail::OptionalStrategyFinishHook<Strategy>;

    /**
     * @brief Accepts an optional strategy event-subscription declaration.
     *
     * A present `subscriptions()` member is queried once after `on_start` and
     * must return an owned `StrategySubscriptions` value. Strategies without
     * the member receive all public replay events.
     */
    template <typename Strategy>
    concept StrategySubscriptionDeclaration =
            (!requires(std::remove_reference_t<Strategy> &strategy) {
                strategy.subscriptions();
            }) || requires(const std::remove_reference_t<Strategy> &strategy) {
                { strategy.subscriptions() } -> std::same_as<StrategySubscriptions>;
            };

    /**
     * @brief Accepts an optional declaration of required historical input.
     *
     * A present `required_input_capabilities()` member is checked before
     * lifecycle hooks or event delivery and returns an owned requirement value.
     */
    template <typename Strategy>
    concept StrategyInputRequirementDeclaration =
            (!requires(std::remove_reference_t<Strategy> &strategy) {
                strategy.required_input_capabilities();
            }) || requires(const std::remove_reference_t<Strategy> &strategy) {
                { strategy.required_input_capabilities() } -> std::same_as<StrategyInputRequirements>;
            };

    /// Exposes deterministic stage durations and immutable profile metadata.
    template <typename Profile>
    concept LatencyProfile = requires(const Profile &profile, const LatencyStage stage) {
        { profile.duration(stage) } noexcept -> std::same_as<std::optional<LatencyDuration>>;
        { profile.metadata() } noexcept -> std::same_as<const LatencyProfileMetadata &>;
    };

    /// Calculates one accepted order's checked venue-effective time without throwing.
    template <typename Policy>
    concept OrderEligibilityPolicy = requires(
            const Policy &policy, const MarketTimestamp decision_ready_at,
            const OrderRequest &request) {
        { policy.order_effective_at(decision_ready_at, request) } noexcept -> std::same_as<Result<MarketTimestamp, OrderEligibilityError>>;
    };

    /// Plans report latency and optional ordered-stream/route attribution.
    template <typename Policy>
    concept ReportDeliveryPolicy = requires(
            const Policy &policy, const ReportDeliveryRequest &request) {
        { policy.plan(request) }
          -> std::same_as<Result<ReportDeliveryDecision, ReportDeliveryPolicyError>>;
    };

    /// Resolves one named stage from observed timing evidence and explicit assumptions.
    template <typename Policy>
    concept LatencyIntervalResolutionPolicy = requires(
            const Policy &policy, const LatencyIntervalRequest &request) {
        { policy.resolve(request) }
          -> std::same_as<Result<ResolvedLatencyInterval, LatencyIntervalError>>;
    };

    /// Samples reproducible or explicitly non-reproducible latency from stable event context.
    template <typename Policy>
    concept StochasticLatencyProfilePolicy = requires(
            const Policy &policy, const LatencySampleContext &context) {
        { policy.sample(context) }
          -> std::same_as<Result<LatencySampleRecord, LatencySamplingError>>;
        { policy.metadata() } noexcept -> std::same_as<const LatencyStochasticMetadata &>;
        { policy.exactly_reproducible() } noexcept -> std::same_as<bool>;
    };

    /// Selects explicit directional market-data, order-entry, and report routes.
    template <typename Policy>
    concept LatencyRouteBindingPolicy = requires(
            const Policy &policy, const ReplayFeedId feed,
            const std::optional<InstrumentId> instrument,
            const LatencyEndpointId sender, const LatencyEndpointId receiver) {
        { policy.market_data_route(feed, instrument) }
          -> std::same_as<Result<MarketDataRouteId, RouteBindingError>>;
        { policy.order_route(sender, receiver) }
          -> std::same_as<Result<OrderRouteId, RouteBindingError>>;
        { policy.report_route(sender, receiver) }
          -> std::same_as<Result<ReportRouteId, RouteBindingError>>;
    };

    struct IntentConflictPair;
    enum class IntentArbitrationError : std::uint8_t;

    /// Resolves caller-classified conflicts without mutating candidate or portfolio state.
    template <typename Arbitrator>
    concept IntentArbitratorPolicy = requires(
            const Arbitrator &arbitrator,
            const std::span<const RiskCandidate> candidates,
            const std::span<const IntentConflictPair> conflicts) {
        { arbitrator.resolve(candidates, conflicts) } noexcept
          -> std::same_as<Result<std::vector<std::size_t>, IntentArbitrationError>>;
    };

    /// Policy contract used to validate or normalize an order before acceptance.
    template <typename Policy>
    concept OrderRequestValidationPolicy = requires(
            const std::remove_reference_t<Policy> &policy, const OrderRequest &request,
            const InstrumentTermsRevision *terms, const MarketTimestamp at) {
        { policy.validate(request, terms, at) }
          -> std::same_as<Result<OrderRequest, OrderValidationError>>;
    };

    /// Proposes buying power and candidate reserves from immutable point-in-time state.
    template <typename Policy>
    concept CapitalPolicy = requires(const Policy &policy, const CapitalSnapshot &snapshot,
                                     const CapitalRequest &request) {
        { policy.evaluate(snapshot, request) } -> std::same_as<CapitalPolicyResult>;
    };

    /// Checks exact fill cash and fee effects before their ledger transaction commits.
    template <typename Policy>
    concept CapitalExecutionPolicy = requires(
            const Policy &policy, const CapitalExecutionSnapshot &snapshot,
            const CapitalExecutionCandidate &candidate) {
        { policy.evaluate_execution(snapshot, candidate) } -> std::same_as<CapitalExecutionResult>;
    };

    /// Selects marks only from the configured source and returns typed eligibility failures.
    template <typename Policy>
    concept ValuationMarkPolicy = requires(
            const Policy &policy, const ReplayEvent &event, const PriceScale scale,
            const MarketTimestamp as_of) {
        { policy.select(event, scale, as_of) }
          -> std::same_as<Result<std::optional<ValuationMark>, ValuationError>>;
    };

    /// Computes one currency-denominated contribution without mutating a position.
    template <typename Model, typename Terms>
    concept PositionValuationModel = requires(
            const Model &model, const Position &position, const Terms &terms,
            const PriceScale scale, const ValuationMark &mark) {
        { model.value(position, terms, scale, mark) }
          -> std::same_as<Result<Money, ValuationError>>;
    };

    /// Converts a position target and reconciled delta into a profiled order candidate.
    template <typename Policy>
    concept TargetOrderTemplatePolicy = requires(
            const Policy &policy, const PositionTargetIntent &intent, const TargetOrderDelta &delta) {
        { policy.create(intent, delta) }
          -> std::same_as<Result<TargetOrderCandidate, TargetOrderTemplateError>>;
    };

    /// Selects explicit target-reconciliation events without mutating portfolio state.
    template <typename Policy>
    concept TargetRebalancePolicy = requires(
            Policy &policy, const TargetRebalanceEvent &event) {
        { policy.should_reconcile(event) } noexcept -> std::same_as<bool>;
    };

    /// Point-in-time allocation inputs expose the simulated decision time.
    template <typename Snapshot>
    concept PortfolioDecisionSnapshot = requires(const Snapshot &snapshot) {
        { snapshot.as_of() } -> std::same_as<MarketTimestamp>;
    };

    /**
     * @brief Allocates a versioned portfolio target using immutable caller-defined inputs.
     *
     * The policy selects valuation, FX conversion, exposure, leverage,
     * normalization, and rounding. Missing inputs use typed allocation errors;
     * OrvyQuant supplies no universal formula.
     */
    template <typename Allocator, typename Snapshot>
    concept PortfolioTargetAllocator = requires(const Allocator &allocator,
                                                const PortfolioTargetSet &target_set,
                                                const Snapshot &snapshot) {
        requires PortfolioDecisionSnapshot<Snapshot>;
        { allocator.allocate(target_set, snapshot) }
          -> std::same_as<Result<PortfolioAllocationResult, PortfolioAllocationError>>;
    };

    /// Point-in-time immutable input surface supplied to hard-risk constraints.
    template <typename Snapshot>
    concept RiskDecisionSnapshot = requires(const Snapshot &snapshot) {
        { snapshot.as_of() } -> std::same_as<MarketTimestamp>;
    };

    /// Non-mutating assessment contract used by the hard-risk gate.
    template <typename Constraint, typename Snapshot>
    concept HardRiskConstraint = requires(const Constraint &constraint,
                                          const RiskCandidate &candidate,
                                          const Snapshot &snapshot) {
        requires RiskDecisionSnapshot<Snapshot>;
        { constraint.assess(candidate, snapshot) } noexcept -> std::same_as<RiskAssessment>;
    };

    /// Observable state returned by a user-supplied trading calendar.
    enum class TradingPhase : std::uint8_t {
        Closed,
        PreOpen,
        OpeningAuction,
        Continuous,
        ClosingAuction,
        PostClose,
        Halted
    };

    /// Calendar state at one simulated instant, including its containing session bounds.
    struct TradingCalendarState {
        TradingPhase phase{};                         ///< Open, closed, auction, or halted state.
        std::uint64_t session_key{};                  ///< Stable user-defined session identity; zero means no session.
        std::optional<MarketTimestamp> session_open;  ///< Scheduled opening instant, if known.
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
    concept TradingCalendarModel = requires(const Calendar &calendar, MarketTimestamp at) {
        { calendar.state_at(at) } -> std::same_as<TradingCalendarState>;
        { calendar.next_transition_after(at) } -> std::same_as<std::optional<MarketTimestamp>>;
    };

    /// User-supplied settlement business-day calendar for one currency, pair, venue, or product.
    template <typename Calendar>
    concept SettlementCalendarModel = requires(const Calendar &calendar, SettlementDate date,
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
            std::convertible_to<std::ranges::range_reference_t<Range>, const ReplayEvent &>;

    /// Proposes one fill on arrival using the available quote and its remaining size.
    template <typename Policy>
    concept OrderArrivalExecutionPolicy = requires(
            Policy &policy, const QuoteEvent &quote, const WorkingOrder &order,
            MarketTimestamp now, ExecutionId execution) {
        { policy.on_order_arrival(quote, order, MarketTimestamp{now}, ExecutionId{execution}) }
          -> std::same_as<std::optional<Fill>>;
    };

    /// Accepts a policy that proposes fills on observations or at order arrival.
    template <typename Policy>
    concept ReplayExecutionPolicy = OrderArrivalExecutionPolicy<Policy> ||
                                    requires(Policy &policy, const ReplayEvent &event, const WorkingOrder &order) {
                                        { std::invoke(policy, event, order, std::declval<MarketTimestamp>(),
                                                      std::declval<OrderAcceptanceCutoff>(), std::declval<ExecutionId>()) }
                                        -> std::same_as<std::optional<Fill>>;
                                    };

    /**
     * @brief Stages custom stop-trigger state from delivered observations.
     *
     * `prepare()` is read-only and returns a proposal. The engine validates
     * its decision, queues any trigger report, and activates the order before
     * calling the model's no-throw `commit()`. Proposals may carry arbitrary
     * model-specific state; use `OrderId` to keep it scoped to an order.
     */
    template <typename Policy>
    concept StopTriggerPolicy = requires(Policy &policy, const OrderRequest &request,
                                         const WorkingOrder &order, const ReplayEvent &event,
                                         const ReplayDispatchMetadata &metadata) {
        typename Policy::Proposal;
        { policy.required_capabilities(request) } noexcept -> std::same_as<ReplayDataCapability>;
        { policy.prepare(order, event, metadata) }
          -> std::same_as<Result<typename Policy::Proposal, StopTriggerPolicyFailure>>;
        { std::declval<const typename Policy::Proposal &>().decision() } noexcept
          -> std::same_as<StopTriggerDecision>;
        { policy.commit(std::declval<typename Policy::Proposal &&>()) } noexcept -> std::same_as<void>;
    };

    /// Resolves an instrument's fixed tick size, or returns empty if unavailable.
    template <typename Lookup>
    concept MidpointTickLookup = requires(Lookup &lookup, InstrumentId instrument) {
        { std::invoke(lookup, InstrumentId{instrument}) } noexcept -> std::same_as<std::optional<TickSize>>;
    };

    /// Estimates a quote's shared midpoint size. Empty permits an uncapped fill.
    template <typename Model>
    concept MidpointSizeModel = requires(Model &model, const std::optional<Quantity> &bid,
                                         const std::optional<Quantity> &ask) {
        { std::invoke(model, bid, ask) } noexcept -> std::same_as<std::optional<Quantity>>;
    };

    /// Computes how much prior consumption to retain after a positive size update.
    /// A policy returns at most `input.consumed` and leaves run state unchanged.
    template <typename Policy>
    concept DepthReplenishmentPolicy = requires(const Policy &policy, const DepthReplenishmentInput &input) {
        { std::invoke(policy, input) } -> std::same_as<Quantity>;
    };

    /// Reads simulated liquidity for an observed level without mutating the replay state.
    template <typename Lookup>
    concept DepthSweepLiquidityLookup = requires(Lookup &lookup, const DepthBookKey &book,
                                                 const BookSide &side, const DepthLevel &level) {
        { lookup(book, side, level) } -> std::same_as<DepthLevelLiquidity>;
    };

    /// Selects one book in the arriving order's instrument, or leaves it unrouted.
    template <typename Router>
    concept DepthOrderRouter = requires(Router &route, const WorkingOrder &order) {
        { std::invoke(route, order) } -> std::same_as<std::optional<BookId>>;
    };

    /// Lets a stateful policy acquire exclusive use for one replay invocation.
    template <typename Policy>
    concept ReplayPolicyLifecycle = requires(Policy &policy) {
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
            requires(const Model &model, Model &mutable_model, const FeeModelEvent &event,
                     const typename Model::Proposal &proposal) {
                { model.prepare(event) } -> std::same_as<typename Model::Proposal>;
                { proposal.postings() } -> std::ranges::input_range;
                requires std::same_as<std::ranges::range_value_t<decltype(proposal.postings())>, FeePosting>;
                { mutable_model.commit(std::declval<typename Model::Proposal &&>()) } noexcept -> std::same_as<void>;
            };

    /**
     * @brief Optional read-only estimate of remaining fee liabilities per currency.
     *
     * The returned input range contains nonnegative `Money` charges only;
     * expected rebates do not increase buying power before posting. An empty
     * range means no additional fee liability is estimated for this order.
     * The estimate must account for the model's committed state and must not
     * mutate it. Any borrowed range must remain valid until the caller has
     * consumed it.
     * @tparam Model Fee model implementing `estimate_reserve()`.
     */
    template <typename Model>
    concept FeeReserveEstimateModel =
            FeeModel<Model> && requires(const Model &model, const FeeReserveEstimateEvent &event) {
                { model.estimate_reserve(event) } -> std::ranges::input_range;
                requires std::same_as<
                        std::ranges::range_value_t<decltype(model.estimate_reserve(event))>, Money>;
            };

    /**
     * @brief Optional fee-model extension for order lifecycle transitions.
     *
     * Lifecycle-aware models use the same proposal and no-throw commit
     * protocol as fill fees. Models that do not opt in continue to charge only
     * for fills.
     */
    template <typename Model>
    concept OrderLifecycleFeeModel = FeeModel<Model> &&
                                     requires(const Model &model, const OrderLifecycleFeeEvent &event) {
                                         { model.prepare_lifecycle(event) } -> std::same_as<typename Model::Proposal>;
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
            requires(const Model &model, Model &mutable_model,
                     const InstrumentLifecycleEvent &event,
                     const InstrumentTermsRevision &terms,
                     const PortfolioLedger &ledger,
                     const typename Model::Proposal &proposal) {
                { model.prepare(event, terms, ledger) }
                  -> std::same_as<Result<typename Model::Proposal, LifecycleDiagnostic>>;
                { proposal.postings() } -> std::same_as<const LifecyclePostingPlan &>;
                { mutable_model.commit(std::declval<typename Model::Proposal &&>()) } noexcept
                  -> std::same_as<void>;
            };

    /// Computes the signed trade cash movement for one staged fill. The
    /// instrument-specific units, multiplier, currency, and rounding remain
    /// the caller's responsibility. It computes only; it must not mutate or
    /// reenter order or ledger state.
    template <typename Model>
    concept CashPostingModel = requires(
            Model &model, const Fill &fill, const WorkingOrder &before, const WorkingOrder &after) {
        { std::invoke(model, fill, before, after) } -> std::same_as<CashPosting>;
    };

    /// Read-only model that allocates family-specific realized P&L from one captured run.
    template <typename Policy>
    concept TradeRealizationPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const RunResultView<> &view) {
                { policy.realize(view) } -> std::same_as<Result<TradeRealizationSeries, TradeRealizationError>>;
            };

    /// Read-only policy that groups committed position facts into trade outcomes.
    template <typename Policy>
    concept TradeGroupingPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const RunResultView<> &view,
                     const TradeRealizationSeries &realizations) {
                { policy.group(view, realizations) } -> std::same_as<Result<TradeOutcomeSeries, TradeGroupingError>>;
            };

    /// Read-only policy that assigns committed costs to trade-cycle outcomes.
    template <typename Policy>
    concept TradeCostAllocationPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const RunResultView<> &view,
                     const TradeOutcomeSeries &outcomes) {
                { policy.allocate(view, outcomes) } -> std::same_as<Result<TradeCostAllocationSeries, TradeCostAllocationError>>;
            };

    /// Computes source-currency trade counts, payoff, streak, and duration metrics.
    template <typename Policy>
    concept TradeStatisticsPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const TradeNetOutcomeSeries &outcomes) {
                { policy.calculate(outcomes) }
                  -> std::same_as<Result<TradeStatisticsReport, TradeStatisticsError>>;
            };

    /// Builds time-weighted periodic returns from equity marks and explicit flow boundaries.
    template <typename Policy>
    concept PortfolioReturnPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const RunResultView<> &view,
                     const std::span<const PortfolioFlowBoundary> boundaries) {
                { policy.calculate(view, boundaries) }
                  -> std::same_as<Result<PortfolioReturnSeries, PortfolioReturnError>>;
            };

    /// Estimates empirical return-tail risk from an aligned portfolio return series.
    template <typename Policy>
    concept TailRiskPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const PortfolioReturnSeries &series) {
                { policy.calculate(series) }
                  -> std::same_as<Result<HistoricalTailRiskReport, HistoricalTailRiskError>>;
            };

    /// Estimates multiple-trial-deflated Sharpe for one selected experiment trial.
    template <typename Policy>
    concept DeflatedSharpePolicyContract =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const ExperimentResult &experiment,
                     const std::string &trial_id) {
                { policy.calculate(experiment, trial_id) }
                  -> std::same_as<Result<DeflatedSharpeReport, DeflatedSharpeError>>;
            };

    /// Calculates CSCV probability of backtest overfitting over comparable trial returns.
    template <typename Policy>
    concept BacktestOverfittingPolicy =
            !std::is_reference_v<Policy> &&
            requires(const Policy &policy, const ExperimentResult &experiment) {
                { policy.calculate(experiment) }
                  -> std::same_as<Result<CscvPboReport, CscvPboError>>;
            };

} // namespace orvyquant

#endif
