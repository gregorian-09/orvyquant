#ifndef ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP
#define ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/market_data/quote_quality.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Dispatches events in caller-supplied order. The caller schedules their delivery.
    template <std::ranges::input_range Events, typename Handler>
        requires std::invocable<Handler&, std::ranges::range_reference_t<Events>>
    void replay(Events&& events, Handler&& handle_event) {
        for (auto&& event : events) {
            std::invoke(handle_event, std::forward<decltype(event)>(event));
        }
    }

    /// Lets a replay handler schedule follow-up events on the same simulation clock.
    class ReplayContext {
    public:
        /// Borrows the scheduler for the lifetime of this context.
        explicit ReplayContext(ReplayScheduler& scheduler) noexcept : scheduler_{scheduler} {}
        ReplayContext(const ReplayContext&) = delete;
        ReplayContext& operator=(const ReplayContext&) = delete;

        /**
         * @brief Schedules a follow-up at its availability time.
         * @param event Event to copy. Keep it alive and unchanged until the call returns.
         * @return Success or the scheduler's rejection. The handler decides how to respond.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If pending storage cannot grow beyond its limit.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> schedule(const ReplayEvent& event) const {
            return scheduler_.schedule(event);
        }

    private:
        ReplayScheduler& scheduler_;
    };

    namespace detail {

        template <typename Error, ReplayEventRange Events, typename Handler, typename ValidateHistorical>
        [[nodiscard]] Result<void, Error> run_scheduled_replay(
            Events&& events, Handler&& handle_event, ValidateHistorical&& validate_historical,
            const std::size_t pending_capacity) {
            using Outcome = Result<void, Error>;
            ReplayScheduler scheduler;
            if (const auto reserved = scheduler.reserve_pending(pending_capacity); !reserved) {
                return Outcome::failure(Error{reserved.error()});
            }

            const ReplayContext context{scheduler};
            const auto deliver_through = [&](const MarketTimestamp limit) -> Outcome {
                auto next_time = scheduler.next_available_at();
                while (next_time && *next_time <= limit) {
                    const auto next = scheduler.pop_next();
                    if (const auto delivered = std::invoke(handle_event, *next, context); !delivered) {
                        return delivered;
                    }
                    next_time = scheduler.next_available_at();
                }
                return Outcome::success();
            };

            auto row = std::ranges::begin(events);
            const auto end = std::ranges::end(events);
            for (; row != end; ++row) {
                // A temporary feed proxy may own the event it exposes.
                auto&& entry = *row;
                const ReplayEvent& historical = std::forward<decltype(entry)>(entry);
                if (const auto valid = std::invoke(validate_historical, historical); !valid) {
                    return valid;
                }
                const auto historical_time = historical.available_at();
                if (const auto now = scheduler.now(); now && historical_time < *now) {
                    return Outcome::failure(Error{ReplayScheduleError::BeforeCurrentTime});
                }
                if (const auto delivered = deliver_through(historical_time); !delivered) {
                    return delivered;
                }
                if (const auto queued = scheduler.schedule(historical); !queued) {
                    return Outcome::failure(Error{queued.error()});
                }
                if (const auto delivered = deliver_through(historical_time); !delivered) {
                    return delivered;
                }
            }

            while (const auto next = scheduler.pop_next()) {
                if (const auto delivered = std::invoke(handle_event, *next, context); !delivered) {
                    return delivered;
                }
            }
            return Outcome::success();
        }

    }  // namespace detail

    /**
     * @brief Delivers one historical feed and generated events in availability order.
     * @param events Single-pass range of `ReplayEvent` values in nondecreasing
     *               availability order. Keep the input valid and unchanged during the run.
     * @param handle_event Called with the delivered event and a scheduling context.
     *                     Both references are borrowed for that callback only.
     * @param pending_capacity Initial reservation for pending events.
     * @return Success after the input and queue are exhausted, or
     *         `BeforeCurrentTime` at the first out-of-order historical event.
     *
     * Already-queued follow-ups win ties with historical events. Historical
     * ties retain source order. Follow-ups created for the current time are
     * delivered before advancing the input. After the input ends, queued
     * follow-ups still run. Input, allocation, and handler exceptions
     * propagate. On an error or exception, earlier handler effects remain.
     */
    template <ReplayEventRange Events, typename Handler>
        requires std::invocable<Handler&, const ReplayEvent&, const ReplayContext&>
    [[nodiscard]] Result<void, ReplayScheduleError> replay_scheduled(
        Events&& events, Handler&& handle_event, const std::size_t pending_capacity = 0) {
        return detail::run_scheduled_replay<ReplayScheduleError>(std::forward<Events>(events),
            [&](const ReplayEvent& event, const ReplayContext& context) {
                std::invoke(handle_event, event, context);
                return Result<void, ReplayScheduleError>::success();
            }, [](const ReplayEvent&) { return Result<void, ReplayScheduleError>::success(); },
            pending_capacity);
    }

    /// Engine failures while replaying with a selected execution policy.
    enum class ExecutionReplayFailure : std::uint8_t {
        InvalidFill,
        ExecutionIdsExhausted,
        HistoricalFill, ///< The input supplied a fill in the engine's execution ID space.
        InvalidQuoteQualityPolicy, ///< The configured maximum quote age is negative.
    };

    using ExecutionReplayError = std::variant<ReplayScheduleError, ApplyFillError,
        ExecutionReplayFailure, QuoteQualityDiagnostic>;

    /// Failure while committing an execution and its cash and fee effects.
    using AccountingReplayError = std::variant<ReplayScheduleError, ApplyFillError,
        ExecutionReplayFailure, TradePostingError, QuoteQualityDiagnostic>;

    namespace detail {
        class ExecutionReplayState;
    }

    /// Strategy access to the run's clock and registry during one callback.
    class ExecutionReplayContext {
    public:
        ExecutionReplayContext(const ExecutionReplayContext&) = delete;
        ExecutionReplayContext& operator=(const ExecutionReplayContext&) = delete;

        /// Returns the current event's delivery time in Unix-epoch nanoseconds.
        [[nodiscard]] MarketTimestamp now() const noexcept { return now_; }

        /**
         * @brief Submits an order at the current time.
         * @param key Caller-assigned submission key, reused on exact retries.
         * @param request Instructions to submit. Keep them unchanged and alive
         *                through the call, including during allocation callbacks.
         * @return The admission receipt or submission error.
         * @throws std::bad_alloc If order or tracking storage cannot be allocated.
         */
        [[nodiscard]] Result<OrderSubmissionReceipt, OrderSubmissionError> submit(
            OrderSubmissionId key, const OrderRequest& request) const;

        /// Returns the current snapshot of an accepted order, if present.
        [[nodiscard]] std::optional<WorkingOrder> order(OrderId id) const noexcept;

        /// Returns cash in the run's currency mapping, if accounting is enabled and opened.
        [[nodiscard]] std::optional<Money> cash(CurrencyId currency_id) const noexcept;

        /// Returns a position snapshot when accounting is enabled and tracked.
        [[nodiscard]] std::optional<Position> position(InstrumentId instrument_id) const noexcept;

    private:
        friend class detail::ExecutionReplayState;

        ExecutionReplayContext(detail::ExecutionReplayState& state, const MarketTimestamp now) noexcept
            : now_{now}, state_{state} {}

        MarketTimestamp now_;
        detail::ExecutionReplayState& state_;
    };

    namespace detail {

        template <typename Policy>
        class QuoteEventPolicyGuard {
        public:
            QuoteEventPolicyGuard(Policy& policy, const ReplayEvent& event) noexcept {
                if constexpr (requires(Policy& candidate, const ReplayEvent& row) {
                                  { candidate.begin_event(row) } noexcept;
                                  { candidate.end_event() } noexcept;
                              }) {
                    if (std::holds_alternative<QuoteEvent>(event.payload())) {
                        policy.begin_event(event);
                        policy_ = &policy;
                    }
                }
            }

            QuoteEventPolicyGuard(const QuoteEventPolicyGuard&) = delete;
            QuoteEventPolicyGuard& operator=(const QuoteEventPolicyGuard&) = delete;

            ~QuoteEventPolicyGuard() noexcept {
                if constexpr (requires(Policy& candidate) {
                                  { candidate.end_event() } noexcept;
                              }) {
                    if (policy_) {
                        policy_->end_event();
                    }
                }
            }

        private:
            Policy* policy_{};
        };

        class ExecutionReplayState {
        public:
            explicit ExecutionReplayState(PortfolioLedger* ledger = nullptr) noexcept : ledger_{ledger} {}

            [[nodiscard]] ExecutionReplayContext context(const MarketTimestamp now) noexcept {
                return ExecutionReplayContext{*this, now};
            }

            [[nodiscard]] Result<OrderSubmissionReceipt, OrderSubmissionError> submit(
                OrderSubmissionId key, const OrderRequest& request, MarketTimestamp now);

            [[nodiscard]] std::optional<WorkingOrder> order(const OrderId id) const noexcept {
                return orders_.find(id);
            }

            [[nodiscard]] std::optional<Money> cash(const CurrencyId currency_id) const noexcept {
                return ledger_ ? ledger_->cash(currency_id) : std::nullopt;
            }

            [[nodiscard]] std::optional<Position> position(const InstrumentId instrument_id) const noexcept {
                return ledger_ ? ledger_->position(instrument_id) : std::nullopt;
            }

            template <typename Policy>
            [[nodiscard]] Result<void, ExecutionReplayError> match(
                const ReplayEvent& event, const ReplayContext& replay, Policy& policy,
                const QuoteQualityPolicy& quality) {
                return match_impl<ExecutionReplayError>(event, policy,
                    [this, &event, &replay](const Fill& fill, const WorkingOrder& order,
                                            const ExecutionId execution) {
                        return apply(fill, order, execution, event.available_at(), replay);
                    }, quality);
            }

            template <typename Policy, CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] Result<void, AccountingReplayError> match_accounted(
                const ReplayEvent& event, const ReplayContext& replay, Policy& policy,
                CashModel& cash_model, Model& fee_model, const QuoteQualityPolicy& quality) {
                return match_impl<AccountingReplayError>(event, policy,
                    [this, &event, &replay, &cash_model, &fee_model](
                        const Fill& fill, const WorkingOrder& order, const ExecutionId execution) {
                        return apply_accounted(fill, order, execution, event.available_at(), replay,
                                               cash_model, fee_model);
                    }, quality);
            }

            [[nodiscard]] Result<void, AccountingReplayError> apply_fee_event(
                const ReplayEvent& event) {
                using Outcome = Result<void, AccountingReplayError>;
                const auto* fee = std::get_if<FeePosting>(&event.payload());
                if (!fee) {
                    return Outcome::success();
                }
                if (event.available_at() != fee->posting_time) {
                    return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                }
                if (const auto applied = ledger_->apply_fee(*fee); !applied) {
                    return Outcome::failure(applied.error());
                }
                return Outcome::success();
            }

        private:
            struct PendingOrder {
                MarketTimestamp accepted_at;
                OrderId id{};
            };

            [[nodiscard]] static std::optional<InstrumentId> observed_instrument(const ReplayEvent& event);
            template <typename Error, typename Policy, typename Apply>
            [[nodiscard]] Result<void, Error> match_impl(
                const ReplayEvent& event, Policy& policy, Apply&& apply_fill,
                const QuoteQualityPolicy& quality) {
                using Outcome = Result<void, Error>;
                const QuoteEventPolicyGuard<Policy> policy_event_guard{policy, event};
                if (const auto* quote = std::get_if<QuoteEvent>(&event.payload())) {
                    const auto spread = quote->top_of_book.spread_state();
                    const auto quote_issue = [spread]() -> std::optional<QuoteQualityIssue> {
                        switch (spread) {
                            case SpreadState::Incomplete: return QuoteQualityIssue::Incomplete;
                            case SpreadState::Locked: return QuoteQualityIssue::Locked;
                            case SpreadState::Crossed: return QuoteQualityIssue::Crossed;
                            case SpreadState::Positive: return std::nullopt;
                        }
                        return QuoteQualityIssue::Incomplete;
                    }();
                    const auto stale = [&] {
                        if (!quality.maximum_quote_age) {
                            return false;
                        }
                        const auto observed = quote->timestamp.time_since_epoch().count();
                        const auto available = event.available_at().time_since_epoch().count();
                        if (available < observed) {
                            return true;
                        }
                        const auto age = static_cast<std::uint64_t>(available) -
                                         static_cast<std::uint64_t>(observed);
                        return age > static_cast<std::uint64_t>(quality.maximum_quote_age->count());
                    }();
                    const auto issue = quote_issue ? quote_issue :
                        (stale ? std::optional{QuoteQualityIssue::Stale} : std::nullopt);
                    if (issue) {
                        switch (quality.invalid_quote_action) {
                            case QuoteQualityAction::SkipForExecution:
                                return Outcome::success();
                            case QuoteQualityAction::StopReplay:
                                return Outcome::failure(quote_quality_diagnostic(
                                    *quote, event.available_at(), *issue, QuoteQualityAction::StopReplay));
                            case QuoteQualityAction::AllowForExecution:
                                break;
                            default:
                                return Outcome::failure(quote_quality_diagnostic(
                                    *quote, event.available_at(), *issue, QuoteQualityAction::StopReplay));
                        }
                    }
                }
                const auto instrument = observed_instrument(event);
                if (!instrument) {
                    return Outcome::success();
                }
                const auto pending = pending_.find(*instrument);
                if (pending == pending_.end()) {
                    return Outcome::success();
                }
                const auto cutoff = orders_.acceptance_cutoff();
                for (auto& [accepted_at, id] : pending->second) {
                    if (last_execution_ == std::numeric_limits<std::uint64_t>::max()) {
                        return Outcome::failure(ExecutionReplayFailure::ExecutionIdsExhausted);
                    }
                    const auto order = orders_.find(id);
                    const auto proposed_execution = last_execution_ + 1;
                    const auto fill = std::invoke(policy, event, *order, MarketTimestamp{accepted_at},
                        OrderAcceptanceCutoff{cutoff}, ExecutionId{proposed_execution});
                    if (!fill) {
                        continue;
                    }
                    if (const auto applied = std::invoke(apply_fill, *fill, *order,
                                                         ExecutionId{proposed_execution}); !applied) {
                        return applied;
                    }
                    if constexpr (requires(Policy& candidate, const Fill& applied_fill) {
                                      { candidate.on_fill_applied(applied_fill) } noexcept;
                                  }) {
                        policy.on_fill_applied(*fill);
                    }
                    ++last_execution_;
                    if (fill->quantity().scaled_units() == order->open_quantity().scaled_units()) {
                        id = OrderId{};
                    }
                }
                std::erase_if(pending->second, [](const auto& entry) { return entry.id == OrderId{}; });
                return Outcome::success();
            }

            [[nodiscard]] Result<void, ExecutionReplayError> apply(
                const Fill& fill, const WorkingOrder& order, ExecutionId execution,
                MarketTimestamp now, const ReplayContext& replay);
            template <CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] Result<void, AccountingReplayError> apply_accounted(
                const Fill& fill, const WorkingOrder& order, const ExecutionId execution,
                const MarketTimestamp now, const ReplayContext& replay,
                CashModel& cash_model, Model& fee_model) {
                using Outcome = Result<void, AccountingReplayError>;
                const auto request = order.request();
                const auto limit = request.limit_price();
                const auto price = fill.price().scaled_units();
                if (fill.execution_id() != execution || fill.executed_at() != now ||
                    fill.order_id() != order.id() || fill.instrument_id() != request.instrument_id() ||
                    fill.side() != request.side() ||
                    fill.quantity().scaled_units() > order.open_quantity().scaled_units() ||
                    (limit && (request.side() == OrderSide::Buy ? price > limit->scaled_units()
                                                               : price < limit->scaled_units()))) {
                    return Outcome::failure(ExecutionReplayFailure::InvalidFill);
                }

                auto prepared = orders_.prepare_fill(fill);
                if (!prepared) {
                    return Outcome::failure(prepared.error());
                }
                auto& staged = prepared.value();
                if (staged.application() == FillApplication::AlreadyApplied) {
                    return Outcome::success();
                }

                const auto cash_posting = std::invoke(cash_model, fill, staged.before(), staged.after());
                auto proposal = fee_model.prepare(FeeModelEvent{
                    .fill = fill,
                    .order_before = staged.before(),
                    .order_after = staged.after(),
                });
                const auto fee_postings = proposal.postings();
                std::vector<FeePosting> execution_fees;
                for (const auto& fee : fee_postings) {
                    if (fee.order_id != fill.order_id()) {
                        return Outcome::failure(LedgerError::FeeOrderMismatch);
                    }
                    if (fee.posting_time < now) {
                        return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                    }
                    if (fee.posting_time == now) {
                        // Deferred-only proposals need no execution-fee buffer.
                        if (execution_fees.empty()) {
                            if constexpr (std::ranges::sized_range<decltype(fee_postings)>) {
                                execution_fees.reserve(std::ranges::size(fee_postings));
                            }
                        }
                        execution_fees.push_back(fee);
                        continue;
                    }
                    const auto deferred = ReplayEvent::from_payload(fee, fee.posting_time).value();
                    if (const auto queued = replay.schedule(deferred); !queued) {
                        return Outcome::failure(queued.error());
                    }
                }

                const auto report = ReplayEvent::from_payload(fill, now).value();
                if (const auto queued = replay.schedule(report); !queued) {
                    return Outcome::failure(queued.error());
                }
                const auto finalize = [&]() noexcept {
                    fee_model.commit(std::move(proposal));
                    staged.commit();
                };
                const auto posted = ledger_->apply_trade_with_fees(
                    fill, cash_posting, std::move(execution_fees), finalize);
                if (!posted) {
                    return Outcome::failure(posted.error());
                }
                return Outcome::success();
            }

            OrderSubmissions orders_;
            std::map<InstrumentId, std::vector<PendingOrder>> pending_;
            std::uint64_t last_execution_{0};
            volatile bool submitting_{false};
            PortfolioLedger* ledger_{};
        };

    }  // namespace detail

    /**
     * @brief Replays observations with a caller-selected execution policy.
     * @param events Single-pass historical feed ordered by availability time.
     *               Feed-supplied fills are rejected. Supplied order updates
     *               are delivered without changing the registry.
     * @param policy Called per working order of the observed instrument, in
     *               acceptance order. Receives the event, a read-only order
     *               snapshot, and value copies of acceptance time, cutoff, and
     *               proposed execution ID. Returns an optional fill. Borrowed
     *               inputs expire on return. Stateful policies may also
     *               provide `noexcept begin_event` and `noexcept end_event`
     *               hooks for quote events, plus `noexcept on_fill_applied`
     *               for liquidity accounting.
     * @param strategy Called after execution for each successfully handled event,
     *                 including fill reports. Its event and context are borrowed.
     * @param pending_capacity Initial scheduler reservation.
     * @param quote_quality Handling for non-positive quotes and, when configured, stale observations.
     * @return Success or the first replay or execution error.
     *
     * The engine matches orders before the strategy sees the observation.
     * Submissions take effect immediately and may trade on later observations.
     * Fill reports are queued at execution time. Input, allocation, and
     * callback exceptions propagate. On failure, delivery stops and pending
     * reports are discarded. Earlier callback effects remain.
     * Skipped quotes remain visible to the strategy callback. Strict quote
     * quality failures stop before matching and before that callback.
     * The optional event hooks bracket matching for each quote event, before
     * quality checks and order matching;
     * `on_fill_applied` runs only after the engine successfully applies a fill.
     */
    template <ReplayEventRange Events, typename Policy, typename Handler>
        requires std::same_as<std::invoke_result_t<Policy&, const ReplayEvent&, const WorkingOrder&,
                                                  MarketTimestamp, OrderAcceptanceCutoff, ExecutionId>,
                              std::optional<Fill>> &&
                 std::invocable<Handler&, const ReplayEvent&, const ExecutionReplayContext&>
    [[nodiscard]] Result<void, ExecutionReplayError> replay_with_execution(
        Events&& events, Policy&& policy, Handler&& strategy, const std::size_t pending_capacity = 0,
        const QuoteQualityPolicy quote_quality = {}) {
        if (quote_quality.maximum_quote_age && quote_quality.maximum_quote_age->count() < 0) {
            return Result<void, ExecutionReplayError>::failure(
                ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        detail::ExecutionReplayState state;
        return detail::run_scheduled_replay<ExecutionReplayError>(std::forward<Events>(events),
            [&](const ReplayEvent& event, const ReplayContext& replay) {
                const auto matched = state.match(event, replay, policy, quote_quality);
                if (matched) {
                    const auto context = state.context(event.available_at());
                    std::invoke(strategy, event, context);
                }
                return matched;
            }, [](const ReplayEvent& historical) {
                using Outcome = Result<void, ExecutionReplayError>;
                if (std::holds_alternative<Fill>(historical.payload())) {
                    return Outcome::failure(ExecutionReplayFailure::HistoricalFill);
                }
                return Outcome::success();
            }, pending_capacity);
    }

    /**
     * @brief Replays fills and commits order, trade cash, fees, and positions atomically.
     * @param events Historical observations in availability order; historical fills are rejected.
     * @param policy Execution policy producing each proposed fill. Stateful
     *               policies may use the event and successful-fill hooks
     *               documented for `replay_with_execution`.
     * @param cash_model Caller-supplied instrument-aware trade cash calculation.
     * @param fee_model Fee model whose proposal commits only after ledger success.
     * @param ledger Owner-thread portfolio ledger with all required cash balances opened.
     * @param strategy Called after execution and accounting, with read-only cash and positions.
     * @param pending_capacity Initial capacity reserved for generated replay events.
     * @param quote_quality Handling for non-positive quotes and, when configured, stale observations.
     * @return Success or the first replay, execution, order, or ledger failure.
     *
     * Fees effective at execution time commit atomically with trade cash and
     * position. Future-dated fees are scheduled at their effective times and
     * applied before strategy code receives each `FeePosting` event. A fee
     * dated before its fill is rejected. A failed fill transaction rolls back
     * its staged order and execution; a later fee failure leaves that fee
     * unapplied while earlier committed fills remain intact.
     * Quote quality is evaluated before matching, even when no order is
     * pending for the quote's instrument. Stale status is checked only when
     * `maximum_quote_age` is configured. Skipped quote events still reach
     * strategy code; strict failures stop before strategy delivery.
     */
    template <ReplayEventRange Events, typename Policy, typename CashModel,
              typename Model, typename Handler>
        requires std::same_as<std::invoke_result_t<Policy&, const ReplayEvent&, const WorkingOrder&,
                                                  MarketTimestamp, OrderAcceptanceCutoff, ExecutionId>,
                              std::optional<Fill>> &&
                 CashPostingModel<std::remove_reference_t<CashModel>> &&
                 FeeModel<std::remove_reference_t<Model>> &&
                 std::invocable<Handler&, const ReplayEvent&, const ExecutionReplayContext&>
    [[nodiscard]] Result<void, AccountingReplayError> replay_with_accounting(
        Events&& events, Policy&& policy, CashModel&& cash_model, Model&& fee_model,
        PortfolioLedger& ledger, Handler&& strategy, const std::size_t pending_capacity = 0,
        const QuoteQualityPolicy quote_quality = {}) {
        if (quote_quality.maximum_quote_age && quote_quality.maximum_quote_age->count() < 0) {
            return Result<void, AccountingReplayError>::failure(
                ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        detail::ExecutionReplayState state{&ledger};
        return detail::run_scheduled_replay<AccountingReplayError>(std::forward<Events>(events),
            [&](const ReplayEvent& event, const ReplayContext& replay) {
                auto matched = state.match_accounted(event, replay, policy, cash_model, fee_model,
                                                     quote_quality);
                if (matched) {
                    matched = state.apply_fee_event(event);
                }
                if (matched) {
                    const auto context = state.context(event.available_at());
                    std::invoke(strategy, event, context);
                }
                return matched;
            }, [](const ReplayEvent& historical) {
                using Outcome = Result<void, AccountingReplayError>;
                if (std::holds_alternative<Fill>(historical.payload())) {
                    return Outcome::failure(ExecutionReplayFailure::HistoricalFill);
                }
                return Outcome::success();
            }, pending_capacity);
    }

}  // namespace orvyquant

#endif
