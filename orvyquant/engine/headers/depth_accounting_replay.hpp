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
        MarketTimestamp attempted_at; ///< Order arrival time in Unix-epoch nanoseconds.
        BookId book_id;               ///< Book within `quote.instrument_id`.
        QuoteQualityDiagnostic quote; ///< Observed top of book and the reason it was rejected.
    };

    /// Identifies the update whose replenishment rule returned an invalid size.
    struct DepthReplenishmentDiagnostic {
        MarketTimestamp available_at; ///< Delivery time of the update.
        DepthBookKey book;              ///< Affected instrument and book.
        DepthUpdate update;             ///< Level update rejected by the simulation.
    };

    /// Failure while applying a depth frame, planning a sweep, or accounting for a fill.
    using DepthAccountingReplayError = std::variant<ReplayScheduleError, ReplayFeedMergeDiagnostic, ApplyFillError,
        ExecutionReplayFailure, TradePostingError, QuoteQualityDiagnostic, LifecycleReplayError,
        DepthReplayDiagnostic, DepthSweepError,
        DepthQuoteDiagnostic, DepthReplenishmentDiagnostic>;

    namespace detail {
        using DepthAccountingOutcome = Result<void, DepthAccountingReplayError>;

        template <typename... Errors>
        [[nodiscard]] DepthAccountingOutcome depth_replay_failure(const std::variant<Errors...>& error) {
            return std::visit([](const auto& issue) { return DepthAccountingOutcome::failure(issue); }, error);
        }

        class DepthSweepLiquidity {
        public:
            /// Reports retained per-level consumption entries.
            [[nodiscard]] std::size_t tracked_levels() const noexcept { return levels_.size(); }

            template <DepthReplenishmentPolicy Replenishment>
            [[nodiscard]] DepthAccountingOutcome observe(const DepthFrame& frame,
                const MarketTimestamp available_at, const Replenishment& replenish) {
                if (std::holds_alternative<DepthSnapshotView>(frame.observation)) {
                    levels_.clear();
                    asks_exhausted_through_.reset();
                    bids_exhausted_through_.reset();
                } else {
                    for (const auto& update : std::get<std::span<const DepthUpdate>>(frame.observation)) {
                        // Positive updates can restore liquidity inside an exhausted prefix.
                        if (!update.removes_level()) {
                            invalidate_exhausted(update.side(), update.price().scaled_units());
                        }
                        const auto level = levels_.find({update.side(), update.price().scaled_units()});
                        if (level == levels_.end()) {
                            continue;
                        }
                        if (update.removes_level()) {
                            levels_.erase(level);
                            continue;
                        }
                        const auto next = level->second.after_update(update.displayed_size(), replenish);
                        if (!next) {
                            return DepthAccountingOutcome::failure(
                                DepthReplenishmentDiagnostic{available_at, frame.book, update});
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
                return DepthAccountingOutcome::success();
            }

            [[nodiscard]] std::optional<QuoteQualityIssue> issue(const TopOfBook& top, const MarketTimestamp now,
                                                                const QuoteQualityPolicy& quality) const noexcept {
                switch (top.spread_state()) {
                case SpreadState::Incomplete: return QuoteQualityIssue::Incomplete;
                case SpreadState::Crossed: return QuoteQualityIssue::Crossed;
                case SpreadState::Locked: return QuoteQualityIssue::Locked;
                case SpreadState::Positive: break;
                }
                if (quality.maximum_quote_age && !quote_age_within(observed_at_, now, *quality.maximum_quote_age)) {
                    return QuoteQualityIssue::Stale;
                }
                return std::nullopt;
            }

            [[nodiscard]] DepthQuoteDiagnostic diagnostic(const DepthBookKey key, const TopOfBook& top,
                const MarketTimestamp now, const QuoteQualityIssue issue) const noexcept {
                return {now, key.book_id, quote_quality_diagnostic(
                    QuoteEvent{.top_of_book = top, .timestamp = observed_at_, .instrument_id = key.instrument_id},
                    available_at_, issue, QuoteQualityAction::StopReplay)};
            }

            template <typename Commit>
            [[nodiscard]] DepthAccountingOutcome sweep(const WorkingOrder& order, const DepthSweepBookView& book,
                std::vector<DepthFillProposal>& buffer, Commit&& commit) {
                const auto side = order.request().side() == OrderSide::Buy ? BookSide::Ask : BookSide::Bid;
                const auto& exhausted_through = side == BookSide::Ask
                    ? asks_exhausted_through_ : bids_exhausted_through_;
                auto levels = side == BookSide::Ask ? book.depth.asks : book.depth.bids;
                if (exhausted_through) {
                    // Skip levels through the last committed price known to be exhausted.
                    const auto project_price = [](const DepthLevel& level) { return level.price.scaled_units(); };
                    const auto after_exhausted = side == BookSide::Ask
                        ? std::ranges::upper_bound(levels, *exhausted_through, std::ranges::less{}, project_price)
                        : std::ranges::upper_bound(levels, *exhausted_through, std::ranges::greater{}, project_price);
                    levels = levels.subspan(static_cast<std::size_t>(after_exhausted - levels.begin()));
                }
                DepthSnapshotView reachable = book.depth;
                if (side == BookSide::Ask) {
                    reachable.asks = levels;
                } else {
                    reachable.bids = levels;
                }
                const auto lookup = [this](const DepthBookKey&, const BookSide lookup_side,
                                           const DepthLevel& observed) {
                    const auto found = levels_.find({lookup_side, observed.price.scaled_units()});
                    return found != levels_.end() ? found->second : DepthLevelLiquidity{observed.displayed_size};
                };
                const DepthSweepBookView reachable_book{reachable, book.key};
                auto planned = plan_depth_sweep(order, reachable_book, lookup,
                    std::span<DepthFillProposal>{buffer.data(), buffer.size()});
                while (!planned && planned.error() == DepthSweepError::OutputTooSmall &&
                       buffer.size() < levels.size()) {
                    const auto next_size = buffer.empty() ? std::size_t{1}
                        : buffer.size() > levels.size() / 2 ? levels.size() : buffer.size() * 2;
                    buffer.resize(next_size);
                    planned = plan_depth_sweep(order, reachable_book, lookup,
                        std::span<DepthFillProposal>{buffer.data(), buffer.size()});
                }
                if (!planned) {
                    return DepthAccountingOutcome::failure(planned.error());
                }
                auto observed = levels.begin();
                auto& cursor = side == BookSide::Ask ? asks_exhausted_through_ : bids_exhausted_through_;
                for (const auto& proposal : planned.value().fills) {
                    const auto price = proposal.price.scaled_units();
                    observed = std::ranges::find(observed, levels.end(), price, [](const DepthLevel& level) {
                        return level.price.scaled_units();
                    });
                    if (observed == levels.end()) {
                        return DepthAccountingOutcome::failure(DepthSweepError::LiquidityMismatch);
                    }
                    // Acquire storage before the transaction so publishing consumption cannot allocate.
                    const auto [entry, inserted] = levels_.try_emplace(std::pair{side, price}, observed->displayed_size);
                    struct PendingLevel {
                        Levels* owner{};
                        Levels::iterator entry;
                        ~PendingLevel() {
                            if (owner) {
                                owner->erase(entry);
                            }
                        }
                    } pending{inserted ? &levels_ : nullptr, entry};
                    const auto next = entry->second.after_consumption(proposal.quantity);
                    if (!next) {
                        return DepthAccountingOutcome::failure(DepthSweepError::LiquidityMismatch);
                    }
                    if (const auto applied = std::invoke(commit, proposal); !applied) {
                        return applied;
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
                }
                if (!levels.empty() && planned.value().unfilled.scaled_units() > 0) {
                    cursor = levels.back().price.scaled_units();
                }
                return DepthAccountingOutcome::success();
            }

        private:
            using Levels = std::map<std::pair<BookSide, std::int64_t>, DepthLevelLiquidity>;
            void invalidate_exhausted(const BookSide side, const std::int64_t price) noexcept {
                auto& cursor = side == BookSide::Ask ? asks_exhausted_through_ : bids_exhausted_through_;
                if (cursor && (side == BookSide::Ask ? price <= *cursor : price >= *cursor)) {
                    cursor.reset();
                }
            }

            Levels levels_;
            std::optional<std::int64_t> asks_exhausted_through_;
            std::optional<std::int64_t> bids_exhausted_through_;
            MarketTimestamp observed_at_{};
            MarketTimestamp available_at_{};
        };

        class DepthAccountingReplay {
        public:
            explicit DepthAccountingReplay(PortfolioLedger& ledger) noexcept : execution_{&ledger} {}

            template <DepthReplenishmentPolicy Replenishment>
            [[nodiscard]] DepthAccountingOutcome prepare(const ReplayEvent& event,
                                                          const Replenishment& replenish) {
                if (const auto* frame = std::get_if<DepthFrame>(&event.payload())) {
                    if (const auto delivered = history_.deliver(event); !delivered) {
                        return depth_replay_failure(delivered.error());
                    }
                    if (const auto updated = liquidity_[frame->book].observe(*frame, event.available_at(), replenish);
                        !updated) {
                        return updated;
                    }
                }
                if (const auto fee = execution_.apply_fee_event(event); !fee) {
                    return depth_replay_failure(fee.error());
                }
                return DepthAccountingOutcome::success();
            }

            template <DepthOrderRouter Router, CashPostingModel CashModel, FeeModel Model, typename Handler>
            [[nodiscard]] DepthAccountingOutcome notify(const ReplayEvent& event, const ReplayContext& replay,
                Router& route, CashModel& cash_model, Model& fees, Handler& strategy,
                const QuoteQualityPolicy& quality) {
                const auto previously_accepted = execution_.orders_.last_accepted_id();
                const auto now = event.available_at();
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    execution_.publish_fill_report(*fill);
                }
                const auto view = execution_.context(now, replay.metadata());
                std::invoke(strategy, event, view);
                const auto last = static_cast<std::uint64_t>(execution_.orders_.last_accepted_id());
                for (auto id = static_cast<std::uint64_t>(previously_accepted); id < last;) {
                    const auto order = execution_.order(OrderId{++id});
                    const auto book_id = std::invoke(route, *order);
                    if (!book_id) {
                        continue;
                    }
                    const DepthBookKey key{order->request().instrument_id(), *book_id};
                    const auto snapshot = history_.view().find(key);
                    if (!snapshot) {
                        continue;
                    }
                    auto& liquidity = liquidity_.find(key)->second;
                    const auto top = snapshot->top_of_book();
                    if (const auto issue = liquidity.issue(top, now, quality); issue &&
                        quality.invalid_quote_action != QuoteQualityAction::AllowForExecution) {
                        if (quality.invalid_quote_action == QuoteQualityAction::SkipForExecution) {
                            continue;
                        }
                        return DepthAccountingOutcome::failure(liquidity.diagnostic(key, top, now, *issue));
                    }
                    const auto swept = liquidity.sweep(*order, DepthSweepBookView{*snapshot, key}, buffer_,
                        [&](const DepthFillProposal& proposal) -> DepthAccountingOutcome {
                            auto& sequence = execution_.last_execution_;
                            if (sequence == std::numeric_limits<std::uint64_t>::max()) {
                                return DepthAccountingOutcome::failure(ExecutionReplayFailure::ExecutionIdsExhausted);
                            }
                            const auto current = execution_.order(order->id());
                            const ExecutionId execution{sequence + 1};
                            const auto fill = Fill::from_execution(execution, order->id(), key.instrument_id,
                                order->request().side(), proposal.price, proposal.quantity, now);
                            if (const auto posted = execution_.apply_accounted(*fill, *current, execution, now,
                                    replay, cash_model, fees); !posted) {
                                return depth_replay_failure(posted.error());
                            }
                            ++sequence;
                            return DepthAccountingOutcome::success();
                        });
                    if (!swept) {
                        return swept;
                    }
                }
                return DepthAccountingOutcome::success();
            }

        private:
            ExecutionReplayState execution_;
            DepthReplayState history_;
            std::map<DepthBookKey, DepthSweepLiquidity> liquidity_;
            std::vector<DepthFillProposal> buffer_;
        };
    }  // namespace detail

    /**
     * @brief Sweeps the visible L2 book on order arrival and accounts for each fill independently.
     * @param events Historical feed in nondecreasing availability order, or a
     *               `merge_replay_feeds()` result. Each book starts with a valid
     *               snapshot and depth arrays stay valid through delivery.
     * @param route Selects a book ID for each new order in that order's instrument.
     * @param replenish Policy for updates to already tracked levels.
     * @param cash_model Computes instrument-specific trade cash for each proposed fill.
     * @param fee_model Prepares fees and commits model state with each successful fill.
     * @param ledger Portfolio ledger owned by the run thread, with required cash balances opened.
     * @param strategy Receives the event and submits orders through the callback context.
     * @param pending_capacity Initial reservation for queued events.
     * @param quote_quality Response to an incomplete, locked, crossed, or stale selected book.
     *                      Maximum age is measured from its latest frame's source time to arrival.
     * @return Success or the first replay, planning, or accounting failure.
     *
     * After strategy returns, each newly accepted order gets one attempt in acceptance order.
     * Unrouted orders, missing books, and unfilled remainders stay working. A later failure
     * leaves prior committed fills intact. Same-time fill reports precede the next historical
     * event, and strategy snapshots advance as each report is delivered. Errors stop replay
     * before further callbacks.
     */
    template <ReplayEventRange Events, DepthOrderRouter Router, DepthReplenishmentPolicy Replenishment,
              typename CashModel, typename Model, typename Handler>
        requires CashPostingModel<std::remove_reference_t<CashModel>> &&
                 FeeModel<std::remove_reference_t<Model>> &&
                 std::invocable<Handler&, const ReplayEvent&, const ExecutionReplayContext&>
    [[nodiscard]] Result<void, DepthAccountingReplayError> replay_with_depth_accounting(
        Events&& events, Router&& route, const Replenishment& replenish, CashModel&& cash_model,
        Model&& fee_model, PortfolioLedger& ledger, Handler&& strategy, const std::size_t pending_capacity = 0,
        const QuoteQualityPolicy quote_quality = {}) {
        using Outcome = detail::DepthAccountingOutcome;
        if (quote_quality.maximum_quote_age && quote_quality.maximum_quote_age->count() < 0) {
            return Outcome::failure(ExecutionReplayFailure::InvalidQuoteQualityPolicy);
        }
        detail::DepthAccountingReplay state{ledger};
        return detail::run_scheduled_replay<DepthAccountingReplayError>(std::forward<Events>(events),
            [&](const ReplayEvent& event, const ReplayContext&) {
                return state.prepare(event, replenish);
            }, [&](const ReplayEvent& event, const ReplayContext& replay) {
                return state.notify(event, replay, route, cash_model, fee_model, strategy, quote_quality);
            }, [](const ReplayEvent& historical) -> Outcome {
                if (std::holds_alternative<Fill>(historical.payload())) {
                    return Outcome::failure(ExecutionReplayFailure::HistoricalFill);
                }
                return Outcome::success();
            }, pending_capacity);
    }

}  // namespace orvyquant

#endif
