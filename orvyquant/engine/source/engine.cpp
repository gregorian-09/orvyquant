#include "orvyquant/engine/headers/engine.hpp"

namespace orvyquant {

    std::optional<DepthSnapshotView> DepthBooksView::find(const DepthBookKey key) const {
        const auto book = books_.find(key);
        if (book == books_.end()) {
            return std::nullopt;
        }
        return book->second.view();
    }

    Result<OrderSubmissionReceipt, OrderSubmissionError> ExecutionReplayContext::submit(
        const OrderSubmissionId key, const OrderRequest& request) const {
        return state_.submit(key, request, now_);
    }

    Result<OrderCancelReceipt, OrderCancelError> ExecutionReplayContext::cancel(
            const OrderCancelRequestId request_id, const OrderId order_id) const {
        return state_.cancel(request_id, order_id, now_, replay_);
    }


    Result<OrderReplaceReceipt, OrderReplaceError> ExecutionReplayContext::replace(
            const OrderCancelRequestId cancel_id, const OrderSubmissionId submission_id,
            const OrderId old_order_id, const OrderRequest &requested_total) const {
        using Outcome = Result<OrderReplaceReceipt, OrderReplaceError>;
        const auto previous = state_.order(old_order_id);
        if (!previous) {
            return Outcome::failure(OrderCancelError::UnknownOrder);
        }
        const auto old_request = previous->request();
        if (requested_total.instrument_id() != old_request.instrument_id()) {
            return Outcome::failure(OrderReplaceFailure::InstrumentMismatch);
        }
        if (requested_total.side() != old_request.side()) {
            return Outcome::failure(OrderReplaceFailure::SideMismatch);
        }

        const auto canceled = cancel(cancel_id, old_order_id);
        if (!canceled) {
            return Outcome::failure(canceled.error());
        }
        if (canceled.value().result == OrderCancelResult::TooLateToCancel) {
            return Outcome::failure(OrderReplaceFailure::TooLateToCancel);
        }

        const auto filled = previous->filled_quantity();
        std::optional<OrderSubmissionReceipt> replacement;
        if (requested_total.quantity().scaled_units() > filled.scaled_units()) {
            const auto residual = requested_total.quantity().checked_subtract(filled);
            if (!residual) {
                return Outcome::failure(OrderReplaceFailure::InvalidQuantity);
            }
            const auto adjusted = requested_total.with_quantity(*residual);
            if (!adjusted) {
                return Outcome::failure(OrderReplaceFailure::InvalidQuantity);
            }
            const auto submitted = submit(submission_id, *adjusted);
            if (!submitted) {
                return Outcome::failure(submitted.error());
            }
            replacement = submitted.value();
        }
        return Outcome::success(OrderReplaceReceipt{
                .cancellation = canceled.value(),
                .replacement = replacement,
                .filled_before_replace = filled,
                .replaced_order = old_order_id,
        });
    }

    std::optional<WorkingOrder> ExecutionReplayContext::order(const OrderId id) const noexcept {
        return state_.order(id);
    }

    std::optional<Money> ExecutionReplayContext::cash(const CurrencyId currency_id) const noexcept {
        return state_.cash(currency_id);
    }

    std::optional<Position> ExecutionReplayContext::position(const InstrumentId instrument_id) const noexcept {
        return state_.position(instrument_id);
    }

    namespace detail {

        Result<void, DepthReplayError> DepthReplayState::deliver(const ReplayEvent& event) {
            using Outcome = Result<void, DepthReplayError>;
            const auto* frame = std::get_if<DepthFrame>(&event.payload());
            if (!frame) {
                return Outcome::success();
            }

            const auto reject = [&](const auto issue) {
                return Outcome::failure(DepthReplayDiagnostic{event.available_at(), frame->book, issue});
            };
            const auto found = books_.find(frame->book);
            if (const auto* snapshot = std::get_if<DepthSnapshotView>(&frame->observation)) {
                DepthBook initial;
                auto& book = found == books_.end() ? initial : found->second;
                if (const auto applied = book.replace_snapshot(*snapshot); !applied) {
                    return reject(applied.error());
                }
                if (found == books_.end()) {
                    books_.emplace(frame->book, std::move(initial));
                }
            } else {
                if (found == books_.end()) {
                    return reject(DepthReplayFailure::MissingSnapshot);
                }
                const auto updates = std::get<std::span<const DepthUpdate>>(frame->observation);
                if (const auto applied = found->second.apply_frame(updates); !applied) {
                    return reject(applied.error());
                }
            }
            return Outcome::success();
        }

        Result<OrderSubmissionReceipt, OrderSubmissionError> ExecutionReplayState::submit(
                const OrderSubmissionId key, const OrderRequest &request, const MarketTimestamp now) {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            if (submitting_ || canceling_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            struct SubmissionGuard {
                volatile bool& active;
                ~SubmissionGuard() { active = false; }
            };
            submitting_ = true;
            const SubmissionGuard guard{submitting_};
            const auto admit = [](const OrderRequest&) { return true; };

            if (!queue_working_orders_) {
                return orders_.submit(key, request, admit, now);
            }

            // Allocate tracking storage before accepting the order in the registry.
            auto& pending = pending_[request.instrument_id()];
            pending.push_back({.accepted_at = now, .id = OrderId{}});
            try {
                const auto receipt = orders_.submit(key, request, admit, now);
                if (receipt && receipt.value().is_new && receipt.value().order_id) {
                    pending.back().id = *receipt.value().order_id;
                } else {
                    pending.pop_back();
                }
                return receipt;
            } catch (...) {
                pending.pop_back();
                throw;
            }
        }

        Result<OrderCancelReceipt, OrderCancelError> ExecutionReplayState::cancel(
                const OrderCancelRequestId request_id, const OrderId order_id,
                const MarketTimestamp now, const ReplayContext &replay) {
            using Outcome = Result<OrderCancelReceipt, OrderCancelError>;
            if (canceling_ || submitting_) {
                return Outcome::failure(OrderCancelError::MutationInProgress);
            }
            struct CancellationGuard {
                explicit CancellationGuard(bool &active) noexcept : active_{&active} {}

                CancellationGuard(const CancellationGuard &) = delete;
                CancellationGuard &operator=(const CancellationGuard &) = delete;
                CancellationGuard(CancellationGuard &&) = delete;
                CancellationGuard &operator=(CancellationGuard &&) = delete;

                ~CancellationGuard() noexcept { *active_ = false; }

            private:
                bool *active_;
            };
            canceling_ = true;
            const CancellationGuard guard{canceling_};

            if (const auto existing = cancel_requests_.find(request_id);
                existing != cancel_requests_.end()) {
                if (existing->second.order_id != order_id) {
                    return Outcome::failure(OrderCancelError::ConflictingRequest);
                }
                auto receipt = existing->second.receipt;
                receipt.is_new = false;
                return Outcome::success(receipt);
            }

            const auto before = orders_.find(order_id);
            if (!before) {
                return Outcome::failure(OrderCancelError::UnknownOrder);
            }
            auto result = is_terminal(before->status())
                                  ? OrderCancelResult::TooLateToCancel
                                  : OrderCancelResult::Canceled;
            auto receipt = OrderCancelReceipt{
                    .request_id = request_id,
                    .order_id = order_id,
                    .result = result,
                    .is_new = true,
            };
            const auto decision = cancel_requests_.emplace(
                                                          request_id, CancelDecision{.order_id = order_id, .receipt = receipt})
                                          .first;
            try {
                std::optional<OrderSubmissions::PreparedOrderClosure> prepared;
                if (result == OrderCancelResult::Canceled) {
                    auto staged = orders_.prepare_close_order(
                            order_id, false, OrderClosureReason::UserRequest, now);
                    if (!staged) {
                        cancel_requests_.erase(decision);
                        return Outcome::failure(OrderCancelError::MutationInProgress);
                    }
                    prepared.emplace(std::move(staged).value());
                    if (!prepared->update()) {
                        result = OrderCancelResult::TooLateToCancel;
                        receipt.result = result;
                        decision->second.receipt = receipt;
                    }
                }

                const auto report = OrderCancelReport::from_order(
                        request_id, result, prepared ? prepared->after() : *before, now, now);
                const auto report_event = ReplayEvent::from_payload(report, now);
                if (!report_event) {
                    cancel_requests_.erase(decision);
                    return Outcome::failure(OrderCancelError::SchedulingRejected);
                }
                if (!replay.schedule(*report_event)) {
                    cancel_requests_.erase(decision);
                    return Outcome::failure(OrderCancelError::SchedulingRejected);
                }
                if (result == OrderCancelResult::Canceled && prepared) {
                    prepared->commit();
                }
                return Outcome::success(receipt);
            } catch (...) {
                cancel_requests_.erase(decision);
                throw;
            }
        }

        void ExecutionReplayState::expire_standing_quotes(const MarketTimestamp now) {
            while (!standing_by_observation_.empty()) {
                const auto oldest = standing_by_observation_.begin();
                const auto& [observed, instrument] = *oldest;
                if (quote_age_within(observed, now, *standing_quote_age_)) {
                    return;
                }
                standing_quotes_->erase(instrument);
                standing_by_observation_.erase(oldest);
            }
        }

        void ExecutionReplayState::update_standing_quote(
            const QuoteEvent& quote, const MarketTimestamp now, const bool usable) {
            auto& cache = *standing_quotes_;
            const auto instrument = quote.instrument_id;
            const auto previous = cache.find(instrument);
            if (!usable || (standing_quote_age_ && !quote_age_within(quote.timestamp, now, *standing_quote_age_))) {
                if (previous != cache.end()) {
                    standing_by_observation_.erase({previous->second.timestamp, instrument});
                    cache.erase(previous);
                }
                return;
            }
            if (standing_quote_age_ && previous != cache.end() && previous->second.timestamp != quote.timestamp) {
                // Reuse the index node when an instrument receives a new observation.
                auto entry = standing_by_observation_.extract({previous->second.timestamp, instrument});
                entry.value().first = quote.timestamp;
                standing_by_observation_.insert(std::move(entry));
            }
            if (!standing_quote_age_ || previous != cache.end()) {
                cache.insert_or_assign(instrument, quote);
                return;
            }
            const auto entry = cache.emplace(instrument, quote).first;
            try {
                standing_by_observation_.emplace(quote.timestamp, instrument);
            } catch (...) {
                cache.erase(entry);
                throw;
            }
        }

        std::optional<InstrumentId> ExecutionReplayState::observed_instrument(const ReplayEvent& event) {
            return std::visit([]<typename Payload>(const Payload& payload) -> std::optional<InstrumentId> {
                if constexpr (std::same_as<Payload, BarEvent>) {
                    return payload.instrument_id();
                } else if constexpr (std::same_as<Payload, MarketEvent> ||
                                     std::same_as<Payload, BarOpenEvent> ||
                                     std::same_as<Payload, QuoteEvent> ||
                                     std::same_as<Payload, TradePrintEvent>) {
                    return payload.instrument_id;
                } else {
                    return std::nullopt;
                }
            }, event.payload());
        }

        Result<void, ExecutionReplayError> ExecutionReplayState::apply(
            const Fill& fill, const WorkingOrder& order, const ExecutionId execution,
            const MarketTimestamp now, const ReplayContext& replay) {
            using Outcome = Result<void, ExecutionReplayError>;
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

            // Queue first so successful application cannot lose its report to an allocation
            // failure. If application fails, replay stops before delivering the report.
            const auto report = ReplayEvent::from_payload(fill, now).value();
            if (const auto queued = replay.schedule(report); !queued) {
                return Outcome::failure(queued.error());
            }
            auto prepared = orders_.prepare_fill(fill);
            if (!prepared) {
                return Outcome::failure(prepared.error());
            }
            auto& staged = prepared.value();
            if (staged.application() == FillApplication::AlreadyApplied) {
                return Outcome::success();
            }
            auto visibility = stage_visibility(fill, staged.before(), staged.after());
            staged.commit();
            visibility.commit();
            return Outcome::success();
        }

    }  // namespace detail

}  // namespace orvyquant
