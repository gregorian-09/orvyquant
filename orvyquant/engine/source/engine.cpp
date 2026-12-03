#include "orvyquant/engine/headers/engine.hpp"

namespace orvyquant {

    Result<OrderSubmissionReceipt, OrderSubmissionError> ExecutionReplayContext::submit(
        const OrderSubmissionId key, const OrderRequest& request) const {
        return state_.submit(key, request, now_);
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

        Result<OrderSubmissionReceipt, OrderSubmissionError> ExecutionReplayState::submit(
            const OrderSubmissionId key, const OrderRequest& request, const MarketTimestamp now) {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            if (submitting_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            struct SubmissionGuard {
                volatile bool& active;
                ~SubmissionGuard() { active = false; }
            };
            submitting_ = true;
            const SubmissionGuard guard{submitting_};

            // Allocate tracking storage before accepting the order in the registry.
            auto& pending = pending_[request.instrument_id()];
            pending.push_back({now, OrderId{}});
            try {
                const auto receipt = orders_.submit(key, request, [](const OrderRequest&) { return true; });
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

        std::optional<InstrumentId> ExecutionReplayState::observed_instrument(const ReplayEvent& event) {
            return std::visit([]<typename Payload>(const Payload& payload) -> std::optional<InstrumentId> {
                if constexpr (std::same_as<Payload, BarEvent>) {
                    return payload.instrument_id();
                } else if constexpr (std::same_as<Payload, MarketEvent> ||
                                     std::same_as<Payload, BarOpenEvent> ||
                                     std::same_as<Payload, QuoteEvent>) {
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
            if (const auto applied = orders_.apply_fill(fill); !applied) {
                return Outcome::failure(applied.error());
            }
            return Outcome::success();
        }

    }  // namespace detail

}  // namespace orvyquant
