#ifndef ORVYQUANT_ENGINE_DEPTH_ACCOUNTING_REPLAY_HPP
#define ORVYQUANT_ENGINE_DEPTH_ACCOUNTING_REPLAY_HPP

#include "orvyquant/domain/headers/execution/depth_sweep.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// A book that failed the configured quote-quality check at order arrival.
    struct DepthQuoteDiagnostic {
        MarketTimestamp
                attempted_at; ///< Order arrival time in Unix-epoch nanoseconds.
        BookId book_id;       ///< Book within `quote.instrument_id`.
        QuoteQualityDiagnostic
                quote; ///< Observed top of book and the reason it was rejected.
    };

    /// Identifies the update whose replenishment rule returned an invalid size.
    struct DepthReplenishmentDiagnostic {
        MarketTimestamp available_at; ///< Delivery time of the update.
        DepthBookKey book;            ///< Affected instrument and book.
        DepthUpdate update;           ///< Level update rejected by the simulation.
    };

    /// Failure while applying a depth frame, planning a sweep, or accounting for a
    /// fill.
    using DepthAccountingReplayError = std::variant<
            ReplayScheduleError, ReplayFeedMergeDiagnostic, ApplyFillError,
            ExecutionReplayFailure, TradePostingError, QuoteQualityDiagnostic,
            LifecycleReplayError, StopTriggerPolicyDiagnostic, CapitalPolicyDiagnostic,
            ReportDeliveryDiagnostic, StrategyInputRequirementDiagnostic,
            DepthReplayDiagnostic,
            DepthSweepError, DepthQuoteDiagnostic, DepthReplenishmentDiagnostic>;

    namespace detail {
        using DepthAccountingOutcome = Result<void, DepthAccountingReplayError>;
        using DepthSweepCommitResult = Result<Quantity, DepthAccountingReplayError>;

        template <typename... Errors>
        [[nodiscard]] DepthAccountingOutcome
        depth_replay_failure(const std::variant<Errors...> &error) {
            return std::visit(
                    [](const auto &issue) { return DepthAccountingOutcome::failure(issue); },
                    error);
        }

        class DepthSweepLiquidity {
        public:
            /// Reports retained per-level consumption entries.
            [[nodiscard]] std::size_t tracked_levels() const noexcept {
                return levels_.size();
            }

            template <DepthReplenishmentPolicy Replenishment>
            [[nodiscard]] DepthAccountingOutcome
            observe(const DepthFrame &frame, const MarketTimestamp available_at,
                    const Replenishment &replenish,
                    const std::uint64_t processing_sequence = 0) {
                if (std::holds_alternative<DepthSnapshotView>(frame.observation)) {
                    levels_.clear();
                    asks_exhausted_through_.reset();
                    bids_exhausted_through_.reset();
                } else {
                    for (const auto &update :
                         std::get<std::span<const DepthUpdate>>(frame.observation)) {
                        // Positive updates can restore liquidity inside an exhausted prefix.
                        if (!update.removes_level()) {
                            invalidate_exhausted(update.side(), update.price().scaled_units());
                        }
                        const auto level =
                                levels_.find({update.side(), update.price().scaled_units()});
                        if (level == levels_.end()) {
                            continue;
                        }
                        if (update.removes_level()) {
                            levels_.erase(level);
                            continue;
                        }
                        const auto next =
                                level->second.after_update(update.displayed_size(), replenish);
                        if (!next) {
                            return DepthAccountingOutcome::failure(
                                    DepthReplenishmentDiagnostic{.available_at = available_at,
                                                                 .book = frame.book,
                                                                 .update = update});
                        }
                        if (next->consumed().scaled_units() == 0) {
                            levels_.erase(level);
                        } else {
                            level->second = *next;
                        }
                    }
                }
                observed_at_ = frame.timestamp;
                available_at_ = available_at;
                processing_sequence_ = processing_sequence;
                return DepthAccountingOutcome::success();
            }

            /// Returns the causal sequence of the latest delivered frame for this book.
            [[nodiscard]] std::uint64_t processing_sequence() const noexcept {
                return processing_sequence_;
            }

            [[nodiscard]] std::optional<QuoteQualityIssue>
            issue(const TopOfBook &top, const MarketTimestamp now,
                  const QuoteQualityPolicy &quality) const noexcept {
                switch (top.spread_state()) {
                case SpreadState::Incomplete:
                    return QuoteQualityIssue::Incomplete;
                case SpreadState::Crossed:
                    return QuoteQualityIssue::Crossed;
                case SpreadState::Locked:
                    return QuoteQualityIssue::Locked;
                case SpreadState::Positive:
                    break;
                }
                if (quality.maximum_quote_age &&
                    !quote_age_within(observed_at_, now, *quality.maximum_quote_age)) {
                    return QuoteQualityIssue::Stale;
                }
                return std::nullopt;
            }

            [[nodiscard]] DepthQuoteDiagnostic
            diagnostic(const DepthBookKey key, const TopOfBook &top,
                       const MarketTimestamp now,
                       const QuoteQualityIssue issue) const noexcept {
                return DepthQuoteDiagnostic{
                        .attempted_at = now,
                        .book_id = key.book_id,
                        .quote = quote_quality_diagnostic(
                                QuoteEvent{.top_of_book = top,
                                           .timestamp = observed_at_,
                                           .instrument_id = key.instrument_id},
                                available_at_, issue, QuoteQualityAction::StopReplay),
                };
            }

            template <typename Commit>
            [[nodiscard]] DepthAccountingOutcome
            sweep(const WorkingOrder &order, const DepthSweepBookView &book,
                  std::vector<DepthFillProposal> &buffer,
                  Commit &&commit) { // NOLINT(cppcoreguidelines-missing-std-forward): the
                                     // commit callback is reused for every planned level.
                const auto side = order.request().side() == OrderSide::Buy ? BookSide::Ask
                                                                           : BookSide::Bid;
                const auto &exhausted_through = side == BookSide::Ask
                                                        ? asks_exhausted_through_
                                                        : bids_exhausted_through_;
                auto levels = side == BookSide::Ask ? book.depth.asks : book.depth.bids;
                if (exhausted_through) {
                    // Skip levels through the last committed price known to be exhausted.
                    const auto project_price = [](const DepthLevel &level) {
                        return level.price.scaled_units();
                    };
                    const auto after_exhausted =
                            side == BookSide::Ask
                                    ? std::ranges::upper_bound(levels, *exhausted_through,
                                                               std::ranges::less{}, project_price)
                                    : std::ranges::upper_bound(levels, *exhausted_through,
                                                               std::ranges::greater{}, project_price);
                    levels = levels.subspan(
                            static_cast<std::size_t>(after_exhausted - levels.begin()));
                }
                DepthSnapshotView reachable = book.depth;
                if (side == BookSide::Ask) {
                    reachable.asks = levels;
                } else {
                    reachable.bids = levels;
                }
                const auto lookup = [this](const DepthBookKey &, const BookSide lookup_side,
                                           const DepthLevel &observed) {
                    const auto found =
                            levels_.find({lookup_side, observed.price.scaled_units()});
                    return found != levels_.end()
                                   ? found->second
                                   : DepthLevelLiquidity{observed.displayed_size};
                };
                const DepthSweepBookView reachable_book{.depth = reachable,
                                                        .key = book.key};
                auto planned = plan_depth_sweep(
                        order, reachable_book, lookup,
                        std::span<DepthFillProposal>{buffer.data(), buffer.size()});
                while (!planned && planned.error() == DepthSweepError::OutputTooSmall &&
                       buffer.size() < levels.size()) {
                    auto next_size = std::size_t{1};
                    if (!buffer.empty()) {
                        next_size = buffer.size() > levels.size() / 2 ? levels.size()
                                                                      : buffer.size() * 2;
                    }
                    buffer.resize(next_size);
                    planned = plan_depth_sweep(
                            order, reachable_book, lookup,
                            std::span<DepthFillProposal>{buffer.data(), buffer.size()});
                }
                if (!planned) {
                    return DepthAccountingOutcome::failure(planned.error());
                }
                auto observed = levels.begin();
                auto &cursor = side == BookSide::Ask ? asks_exhausted_through_
                                                     : bids_exhausted_through_;
                for (const auto &proposal : planned.value().fills) {
                    const auto price = proposal.price.scaled_units();
                    observed = std::ranges::find(
                            observed, levels.end(), price,
                            [](const DepthLevel &level) { return level.price.scaled_units(); });
                    if (observed == levels.end()) {
                        return DepthAccountingOutcome::failure(
                                DepthSweepError::LiquidityMismatch);
                    }
                    // Acquire storage before the transaction so publishing consumption cannot
                    // allocate.
                    const auto [entry, inserted] =
                            levels_.try_emplace(std::pair{side, price}, observed->displayed_size);
                    struct PendingLevel {
                        Levels *owner{};
                        Levels::iterator entry;

                        PendingLevel(Levels *level_owner,
                                     const Levels::iterator level_entry) noexcept
                            : owner{level_owner}, entry{level_entry} {}

                        PendingLevel(const PendingLevel &) = delete;
                        PendingLevel &operator=(const PendingLevel &) = delete;
                        PendingLevel(PendingLevel &&) = delete;
                        PendingLevel &operator=(PendingLevel &&) = delete;

                        ~PendingLevel() {
                            if (owner != nullptr) {
                                owner->erase(entry);
                            }
                        }
                    } pending{inserted ? &levels_ : nullptr, entry};
                    const auto applied = std::invoke(commit, proposal);
                    if (!applied) {
                        return DepthAccountingOutcome::failure(applied.error());
                    }
                    auto consumed = proposal.quantity;
                    if constexpr (requires {
                                      { applied.value() } -> std::same_as<Quantity>;
                                  }) {
                        consumed = applied.value();
                        if (consumed.scaled_units() == 0) {
                            return DepthAccountingOutcome::success();
                        }
                    }
                    if (consumed.scaled_units() > proposal.quantity.scaled_units()) {
                        return DepthAccountingOutcome::failure(DepthSweepError::LiquidityMismatch);
                    }
                    const bool capital_reduced = consumed != proposal.quantity;
                    const auto next = entry->second.after_consumption(consumed);
                    if (!next) {
                        return DepthAccountingOutcome::failure(
                                DepthSweepError::LiquidityMismatch);
                    }
                    entry->second = *next;
                    pending.owner = nullptr;
                    const auto index = static_cast<std::size_t>(observed - levels.begin());
                    if (next->available().scaled_units() == 0) {
                        cursor = price;
                    } else if (index > 0) {
                        cursor = levels[index - 1].price.scaled_units();
                    }
                    ++observed;
                    if (capital_reduced) {
                        return DepthAccountingOutcome::success();
                    }
                }
                if (!levels.empty() && planned.value().unfilled.scaled_units() > 0) {
                    auto reachable_levels = levels;
                    if (const auto limit = order.request().limit_price()) {
                        const auto first_unreachable =
                                std::ranges::find_if(levels, [&](const DepthLevel &level) {
                                    const auto level_price = level.price.scaled_units();
                                    return side == BookSide::Ask
                                                   ? level_price > limit->scaled_units()
                                                   : level_price < limit->scaled_units();
                                });
                        reachable_levels = levels.first(
                                static_cast<std::size_t>(first_unreachable - levels.begin()));
                    }
                    if (!reachable_levels.empty()) {
                        cursor = reachable_levels.back().price.scaled_units();
                    }
                }
                return DepthAccountingOutcome::success();
            }

        private:
            using Levels =
                    std::map<std::pair<BookSide, std::int64_t>, DepthLevelLiquidity>;
            void invalidate_exhausted(const BookSide side,
                                      const std::int64_t price) noexcept {
                auto &cursor = side == BookSide::Ask ? asks_exhausted_through_
                                                     : bids_exhausted_through_;
                if (cursor &&
                    (side == BookSide::Ask ? price <= *cursor : price >= *cursor)) {
                    cursor.reset();
                }
            }

            Levels levels_;
            std::optional<std::int64_t> asks_exhausted_through_;
            std::optional<std::int64_t> bids_exhausted_through_;
            MarketTimestamp observed_at_;
            MarketTimestamp available_at_;
            std::uint64_t processing_sequence_{};
        };

        class DepthAccountingReplay {
        public:
            explicit DepthAccountingReplay(
                    PortfolioLedger &ledger,
                    const InstrumentTermsCatalog *terms = nullptr) noexcept
                : execution_{&ledger} {
                execution_.set_order_validation(terms, default_validation_);
                execution_.time_in_force_support_ =
                        [](const void *, const OrderRequest &request) noexcept {
                            return !request.is_stop() &&
                                   request.time_in_force() == TimeInForce::ImmediateOrCancel;
                        };
            }

            template <OrderRequestValidationPolicy ValidationPolicy>
            void set_order_validation(const InstrumentTermsCatalog *terms,
                                      ValidationPolicy &validation) noexcept {
                execution_.set_order_validation(terms, validation);
            }

            template <OrderEligibilityPolicy EligibilityPolicy>
            void set_order_eligibility_policy(const EligibilityPolicy &policy) noexcept {
                execution_.set_order_eligibility_policy(policy);
            }

            template <ReportDeliveryPolicy DeliveryPolicy>
            void set_report_delivery_policy(const DeliveryPolicy &policy) noexcept {
                execution_.set_report_delivery_policy(policy);
            }

            template <CapitalExecutionPolicy CapitalPolicyType>
            void set_execution_capital_policy(const CapitalPolicyType &policy) noexcept {
                execution_.set_execution_capital_policy(policy);
            }

            template <DepthReplenishmentPolicy Replenishment, DepthOrderRouter Router,
                      CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] DepthAccountingOutcome
            prepare(const ReplayEvent &event, const ReplayContext &replay, Router &route,
                    const Replenishment &replenish, CashModel &cash_model, Model &fees,
                    const QuoteQualityPolicy &quality) {
                const auto now = event.available_at();
                if (const auto expired =
                            execution_.template expire_orders_at<DepthAccountingReplayError>(
                                    now, false, replay);
                    !expired) {
                    return depth_replay_failure(expired.error());
                }
                execution_.set_lifecycle_fee_model(fees);
                if (const auto *control =
                            std::get_if<ReplayControlEvent>(&event.payload())) {
                    if (control->kind() == ReplayControlKind::OrderArrival) {
                        if (const auto matched = process_order(
                                    control->order_id(), now, replay, route, cash_model,
                                    fees, quality, std::nullopt);
                            !matched) {
                            return matched;
                        }
                    } else if (control->kind() ==
                               ReplayControlKind::CancellationEffectiveness) {
                        if (const auto canceled =
                                    execution_.template apply_cancellation_effective<
                                            DepthAccountingReplayError>(*control, replay);
                            !canceled) {
                            return depth_replay_failure(canceled.error());
                        }
                    }
                    if (const auto expired =
                                execution_.template expire_orders_at<DepthAccountingReplayError>(
                                        now, true, replay);
                        !expired) {
                        return depth_replay_failure(expired.error());
                    }
                } else if (const auto *frame = std::get_if<DepthFrame>(&event.payload())) {
                    if (const auto delivered = history_.deliver(event); !delivered) {
                        return depth_replay_failure(delivered.error());
                    }
                    auto &liquidity = liquidity_[frame->book];
                    if (const auto updated = liquidity.observe(
                                *frame, now, replenish, replay.metadata().processing_sequence);
                        !updated) {
                        return updated;
                    }
                    if (auto active = active_orders_by_instrument_.find(
                                frame->book.instrument_id);
                        active != active_orders_by_instrument_.end()) {
                        for (const auto id : active->second) {
                            if (const auto matched =
                                        process_order(id, now, replay, route, cash_model,
                                                      fees, quality, frame->book);
                                !matched) {
                                return matched;
                            }
                        }
                        std::erase_if(active->second, [this](const OrderId id) {
                            const auto order = execution_.registered_order(id);
                            return !order || is_terminal(order->status());
                        });
                        if (active->second.empty()) {
                            active_orders_by_instrument_.erase(active);
                        }
                    }
                    if (const auto expired =
                                execution_.template expire_orders_at<DepthAccountingReplayError>(
                                        now, true, replay);
                        !expired) {
                        return depth_replay_failure(expired.error());
                    }
                } else if (const auto expired =
                                   execution_
                                           .template expire_orders_at<DepthAccountingReplayError>(
                                                   now, true, replay);
                           !expired) {
                    return depth_replay_failure(expired.error());
                }
                if (const auto fee = execution_.apply_fee_event(event); !fee) {
                    return depth_replay_failure(fee.error());
                }
                return DepthAccountingOutcome::success();
            }

            template <DepthOrderRouter Router, CashPostingModel CashModel, FeeModel Model,
                      typename Handler>
            [[nodiscard]] DepthAccountingOutcome
            notify(const ReplayEvent &event, const ReplayContext &replay, Router &route,
                   CashModel &cash_model, Model &fees, Handler &strategy,
                   const QuoteQualityPolicy &quality) {
                if (std::holds_alternative<ReplayControlEvent>(event.payload())) {
                    return DepthAccountingOutcome::success();
                }
                const auto previously_accepted = execution_.orders_.last_accepted_id();
                const auto now = event.available_at();
                std::optional<ReportDeliveryTiming> report_timing;
                if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                    report_timing = execution_.publish_fill_report(*fill);
                } else if (const auto *update =
                                   std::get_if<OrderUpdate>(&event.payload())) {
                    report_timing = execution_.publish_order_update_report(*update, now);
                } else if (const auto *cancel =
                                   std::get_if<OrderCancelReport>(&event.payload())) {
                    report_timing = execution_.publish_cancel_report(*cancel);
                }
                const auto view = execution_.context(now, replay.metadata(), replay,
                                                     report_timing);
                std::invoke(strategy, event, view);
                const auto last =
                        static_cast<std::uint64_t>(execution_.orders_.last_accepted_id());
                for (auto ordinal = static_cast<std::uint64_t>(previously_accepted);
                     ordinal < last;) {
                    const auto id = OrderId{++ordinal};
                    const auto order = execution_.registered_order(id);
                    if (order && !is_terminal(order->status())) {
                        active_orders_by_instrument_[order->request().instrument_id()].push_back(id);
                    }
                }
                // A depth callback has already consumed its frame in `prepare`; an order
                // submitted in response to it cannot use that same observation.
                if (std::holds_alternative<DepthFrame>(event.payload())) {
                    return DepthAccountingOutcome::success();
                }
                for (auto ordinal = static_cast<std::uint64_t>(previously_accepted);
                     ordinal < last;) {
                    if (const auto matched =
                                process_order(OrderId{++ordinal}, now, replay, route, cash_model,
                                              fees, quality, std::nullopt);
                        !matched) {
                        return matched;
                    }
                }
                return DepthAccountingOutcome::success();
            }

            [[nodiscard]] DepthAccountingOutcome
            finish_at_run_end(const std::optional<MarketTimestamp> run_ended_at,
                              const ReplayContext &replay) {
                const auto finished =
                        execution_.template finish_at_run_end<DepthAccountingReplayError>(
                                run_ended_at, replay);
                return finished ? DepthAccountingOutcome::success()
                                : depth_replay_failure(finished.error());
            }

            [[nodiscard]] StrategyLifecycleContext lifecycle_context(
                    const StrategyLifecyclePhase phase) const noexcept {
                return execution_.lifecycle_context(phase);
            }

        private:
            template <DepthOrderRouter Router, CashPostingModel CashModel, FeeModel Model>
            [[nodiscard]] DepthAccountingOutcome
            process_order(const OrderId id, const MarketTimestamp now,
                          const ReplayContext &replay, Router &route,
                          CashModel &cash_model, Model &fees,
                          const QuoteQualityPolicy &quality,
                          const std::optional<DepthBookKey> required_book) {
                const auto order = execution_.registered_order(id);
                if (!order || is_terminal(order->status()) ||
                    order->status() == OrderStatus::Contingent ||
                    !execution_.execution_eligible_at(
                            id, replay.metadata().processing_sequence)) {
                    return DepthAccountingOutcome::success();
                }
                const auto effective_at = execution_.order_effective_at(id, now);
                if (now < effective_at) {
                    return DepthAccountingOutcome::success();
                }
                const auto book_id = std::invoke(route, *order);
                if (!book_id) {
                    return DepthAccountingOutcome::success();
                }
                const DepthBookKey key{order->request().instrument_id(), *book_id};
                if (required_book && key != *required_book) {
                    return DepthAccountingOutcome::success();
                }
                const auto snapshot = history_.view().find(key);
                const auto liquidity_entry = liquidity_.find(key);
                if (!snapshot || liquidity_entry == liquidity_.end() ||
                    (!required_book && liquidity_entry->second.processing_sequence() >=
                                               replay.metadata().processing_sequence)) {
                    return DepthAccountingOutcome::success();
                }
                auto &liquidity = liquidity_entry->second;
                const auto top = snapshot->top_of_book();
                if (const auto issue = liquidity.issue(top, now, quality);
                    issue &&
                    quality.invalid_quote_action != QuoteQualityAction::AllowForExecution) {
                    if (quality.invalid_quote_action ==
                        QuoteQualityAction::SkipForExecution) {
                        return DepthAccountingOutcome::success();
                    }
                    return DepthAccountingOutcome::failure(
                            liquidity.diagnostic(key, top, now, *issue));
                }
                std::optional<WorkingOrder> reduced_order;
                const WorkingOrder *executable = &*order;
                bool reduce_only_capped = false;
                if (order->request().reduce_only() ||
                    execution_.order_groups_.contains(order->id())) {
                    const auto capacity = execution_.reduce_only_capacity(*order);
                    if (!capacity.valid) {
                        return DepthAccountingOutcome::failure(
                                ApplyFillError::ReduceOnlyViolation);
                    }
                    if (!capacity.position_can_be_reduced) {
                        if (const auto closed =
                                    execution_.template close_order<DepthAccountingReplayError>(
                                            order->id(), false, OrderClosureReason::RiskPolicy, now,
                                            now, replay);
                            !closed) {
                            return closed;
                        }
                        return DepthAccountingOutcome::success();
                    }
                    if (capacity.quantity.scaled_units() == 0) {
                        return DepthAccountingOutcome::success();
                    }
                    if (capacity.quantity.scaled_units() <
                        order->open_quantity().scaled_units()) {
                        const auto view = order->execution_view(capacity.quantity);
                        if (!view) {
                            return DepthAccountingOutcome::failure(
                                    ApplyFillError::ReduceOnlyViolation);
                        }
                        reduced_order = *view;
                        executable = &*reduced_order;
                        reduce_only_capped = true;
                    }
                }
                if (order->request().time_in_force() == TimeInForce::FillOrKill) {
                    // The current ledger transaction commits one execution at a time. FOK
                    // needs a multi-level batch transaction and is rejected at admission.
                    return DepthAccountingOutcome::failure(
                            ExecutionReplayFailure::InvalidFill);
                }
                auto remaining = executable->open_quantity();
                execution_.last_fill_applied_ = true;
                auto swept = liquidity.sweep(
                        *executable, DepthSweepBookView{.depth = *snapshot, .key = key},
                        buffer_,
                        [&](const DepthFillProposal &proposal) -> DepthSweepCommitResult {
                            auto &sequence = execution_.last_execution_;
                            if (sequence == std::numeric_limits<std::uint64_t>::max()) {
                                return DepthSweepCommitResult::failure(
                                        ExecutionReplayFailure::ExecutionIdsExhausted);
                            }
                            const auto current = execution_.registered_order(order->id());
                            if (!current) {
                                return DepthSweepCommitResult::failure(
                                        ApplyFillError::UnknownOrder);
                            }
                            const bool final_proposal = remaining == proposal.quantity;
                            auto reason = OrderClosureReason::None;
                            if (final_proposal && order->request().time_in_force() ==
                                                          TimeInForce::ImmediateOrCancel) {
                                reason = OrderClosureReason::TimeInForce;
                            } else if (final_proposal && reduce_only_capped) {
                                reason = OrderClosureReason::RiskPolicy;
                            }
                            const ExecutionId execution{sequence + 1};
                            const auto fill = Fill::from_execution(
                                    execution, order->id(), key.instrument_id,
                                    order->request().side(), proposal.price, proposal.quantity, now);
                            const auto posted = execution_.apply_accounted_resolving_capital(
                                    *fill, *current, execution, now, replay, cash_model,
                                    fees, reason);
                            if (!posted) {
                                const auto failure = std::visit(
                                        [](const auto &issue) {
                                            return DepthAccountingReplayError{issue};
                                        },
                                        posted.error());
                                return DepthSweepCommitResult::failure(failure);
                            }
                            if (!execution_.last_fill_applied_) {
                                return DepthSweepCommitResult::success(Quantity{});
                            }
                            const auto accepted_quantity = execution_.last_applied_fill_->quantity();
                            remaining = *remaining.checked_subtract(accepted_quantity);
                            ++sequence;
                            return DepthSweepCommitResult::success(accepted_quantity);
                        });
                if (!swept) {
                    return swept;
                }
                if (!execution_.last_fill_applied_) {
                    return DepthAccountingOutcome::success();
                }
                if (order->request().time_in_force() == TimeInForce::ImmediateOrCancel) {
                    const auto after = execution_.registered_order(id);
                    if (after && !is_terminal(after->status())) {
                        return execution_.template close_order<DepthAccountingReplayError>(
                                id, false, OrderClosureReason::TimeInForce, now, now, replay);
                    }
                }
                return DepthAccountingOutcome::success();
            }

            DefaultOrderValidationPolicy default_validation_{};
            ExecutionReplayState execution_;
            DepthReplayState history_;
            std::map<DepthBookKey, DepthSweepLiquidity> liquidity_;
            std::map<InstrumentId, std::vector<OrderId>> active_orders_by_instrument_;
            std::vector<DepthFillProposal> buffer_;
        };
    } // namespace detail

    /**
     * @brief Sweeps the visible L2 book on order arrival and accounts for each fill
     * independently.
     * @param events Historical feed in nondecreasing availability order, or a
     *               `merge_replay_feeds()` result. Each book starts with a valid
     *               snapshot and depth arrays stay valid through delivery.
     * @param route Selects a book ID for each new order in that order's instrument.
     * @param replenish Policy for updates to already tracked levels.
     * @param cash_model Computes instrument-specific trade cash for each proposed
     * fill.
     * @param fee_model Prepares fees and commits model state with each successful
     * fill.
     * @param ledger Portfolio ledger owned by the run thread, with required cash
     * balances opened.
     * @param strategy Receives the event and submits orders through the callback
     * context.
     * @param pending_capacity Initial reservation for queued events.
     * @param quote_quality Response to an incomplete, locked, crossed, or stale
     * selected book. Maximum age is measured from its latest frame's source time to
     * arrival.
     * @param order_terms Optional point-in-time catalog used by the built-in tick
     * and quantity rules.
     * @param order_validation Policy that accepts or explicitly adjusts the request
     * before risk checks.
     * @param order_eligibility Determines venue-effective time for accepted orders.
     * The zero-latency model is the default.
     * @param report_delivery Selects report delay, optional ordered stream, route,
     * and profile attribution. The immediate policy is the default.
     * @param input_capabilities Feed-declared historical inputs by instrument. An
     * optional strategy requirement declaration is checked against this contract
     * before lifecycle hooks or event delivery.
     * @return Success or the first replay, planning, or accounting failure.
     *
     * After strategy returns, each newly accepted order gets one attempt in
     * acceptance order. A delayed order gets an internal wake at its exact
     * venue-effective time and sweeps only the latest delivered book then.
     * Unrouted orders, missing books, and unfilled remainders stay working. A
     * later failure leaves prior committed fills intact. Same-time
     * fill reports precede the next historical event, and strategy snapshots
     * advance as each report is delivered. Errors stop replay before further
     * callbacks.
     * A strategy may provide optional command-free `on_start` and `on_finish`
     * hooks accepting a borrowed `StrategyLifecycleContext` and returning
     * `void`. Start runs after scheduler setup and before the first event;
     * finish runs after successful run-end processing and delivery of its
     * reports. Hook exceptions propagate, and finish is skipped on failure.
     */
    template <ReplayEventRange Events, DepthOrderRouter Router,
              DepthReplenishmentPolicy Replenishment, typename CashModel,
              typename Model, typename Handler,
              typename ValidationPolicy = DefaultOrderValidationPolicy,
              typename CapitalPolicyType = UnrestrictedExecutionCapitalPolicy,
              typename OrderEligibilityPolicyType = ZeroLatencyOrderEligibility,
              typename ReportDeliveryPolicyType = ImmediateReportDeliveryPolicy>
        requires CashPostingModel<std::remove_reference_t<CashModel>> &&
                 OrderRequestValidationPolicy<ValidationPolicy> &&
                 CapitalExecutionPolicy<CapitalPolicyType> &&
                 OrderEligibilityPolicy<OrderEligibilityPolicyType> &&
                 ReportDeliveryPolicy<ReportDeliveryPolicyType> &&
                 FeeModel<std::remove_reference_t<Model>> &&
                 StrategyLifecycleHooks<Handler> &&
                 StrategySubscriptionDeclaration<Handler> &&
                 StrategyInputRequirementDeclaration<Handler> &&
                 StrategyEventHandler<Handler>
    [[nodiscard]] Result<void, DepthAccountingReplayError>
    replay_with_depth_accounting(
            Events &&events,
            Router &&route, // NOLINT(cppcoreguidelines-missing-std-forward): the route
                            // is borrowed repeatedly during replay.
            const Replenishment &replenish,
            CashModel &&cash_model, // NOLINT(cppcoreguidelines-missing-std-forward):
                                    // replay invokes the model repeatedly as an lvalue.
            Model &&fee_model,      // NOLINT(cppcoreguidelines-missing-std-forward): replay
                                    // invokes the model repeatedly as an lvalue.
            PortfolioLedger &ledger,
            Handler &&strategy, // NOLINT(cppcoreguidelines-missing-std-forward): replay
                                // invokes the strategy repeatedly as an lvalue.
            const std::size_t pending_capacity = 0,
            const QuoteQualityPolicy quote_quality = {},
            const InstrumentTermsCatalog *order_terms = nullptr,
            ValidationPolicy &&order_validation = // NOLINT(cppcoreguidelines-missing-std-forward):
                                                  // replay state borrows this policy.
            {},
            const CapitalPolicyType &capital_policy = {},
            const OrderEligibilityPolicyType &order_eligibility = {},
            const ReportDeliveryPolicyType &report_delivery = {},
            const ReplayInputCapabilities input_capabilities = {}) { // NOLINT(cppcoreguidelines-missing-std-forward): validation
                                                                    // policy is borrowed by the replay state.
        using Outcome = detail::DepthAccountingOutcome;
        if (quote_quality.maximum_quote_age &&
            quote_quality.maximum_quote_age->count() < 0) {
            return Outcome::failure(ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        const detail::ReplayPolicyGuard validation_guard{order_validation};
        if (!validation_guard.acquired()) {
            return Outcome::failure(ExecutionReplayFailure::PolicyInUse);
        }
        const detail::ReplayPolicyGuard capital_guard{capital_policy};
        if (!capital_guard.acquired()) {
            return Outcome::failure(ExecutionReplayFailure::PolicyInUse);
        }
        detail::DepthAccountingReplay state{ledger, order_terms};
        state.set_order_eligibility_policy(order_eligibility);
        state.set_report_delivery_policy(report_delivery);
        state.set_order_validation(order_terms, order_validation);
        if constexpr (!std::same_as<CapitalPolicyType,
                                    UnrestrictedExecutionCapitalPolicy>) {
            state.set_execution_capital_policy(capital_policy);
        }
        return detail::run_strategy_with_lifecycle<DepthAccountingReplayError>(
                strategy, state, input_capabilities, [&](auto &&start, auto &callback) {
                    return detail::run_scheduled_replay<DepthAccountingReplayError>(
                            std::forward<Events>(events),
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.prepare(event, replay, route, replenish,
                                                     cash_model, fee_model,
                                                     quote_quality);
                            },
                            [&](const ReplayEvent &event, const ReplayContext &replay) {
                                return state.notify(event, replay, route, cash_model,
                                                    fee_model, callback, quote_quality);
                            },
                            [](const ReplayEvent &historical) -> Outcome {
                                if (std::holds_alternative<Fill>(historical.payload())) {
                                    return Outcome::failure(
                                            ExecutionReplayFailure::HistoricalFill);
                                }
                                return Outcome::success();
                            },
                            pending_capacity, true,
                            [&](const std::optional<MarketTimestamp> run_ended_at,
                                const ReplayContext &replay) {
                                return state.finish_at_run_end(run_ended_at, replay);
                            },
                            std::forward<decltype(start)>(start));
                });
    }

} // namespace orvyquant

#endif
