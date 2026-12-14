#include "orvyquant/domain/headers/orders/order_submissions.hpp"

namespace orvyquant {

    std::optional<OrderUpdate> OrderSubmissions::order_update(
        const OrderSubmissionId id, const MarketTimestamp effective_at) const noexcept {
        const auto entry = submissions_.find(id);
        if (entry == submissions_.end() || active_key_ == id) {
            return std::nullopt;
        }
        const auto& submission = entry->second;
        if (submission.order_id) {
            const auto index = *order_index(*submission.order_id);
            return OrderUpdate::from_order(id, orders_[index], effective_at);
        }
        return OrderUpdate::rejected(id, submission.request.instrument_id(), effective_at);
    }

    Result<FillApplication, ApplyFillError> OrderSubmissions::apply_fill(const Fill& fill) {
        using Outcome = Result<FillApplication, ApplyFillError>;
        auto prepared = prepare_fill(fill);
        if (!prepared) {
            return Outcome::failure(prepared.error());
        }
        const auto application = prepared.value().application();
        if (application == FillApplication::Applied) {
            prepared.value().commit();
        }
        return Outcome::success(application);
    }

    Result<OrderSubmissions::PreparedFill, ApplyFillError> OrderSubmissions::prepare_fill(
        const Fill& fill) {
        using Outcome = Result<PreparedFill, ApplyFillError>;
        if (active_key_ || fill_active_) {
            return Outcome::failure(ApplyFillError::AdmissionInProgress);
        }
        const auto prior = executions_.find(fill.execution_id());
        if (prior != executions_.end()) {
            if (prior->second != fill) {
                return Outcome::failure(ApplyFillError::ConflictingExecution);
            }
            const auto index = order_index(fill.order_id());
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            const auto& current = orders_[*index];
            return Outcome::success(PreparedFill{nullptr, *index, fill.execution_id(),
                FillApplication::AlreadyApplied, current, current});
        }
        const auto index = order_index(fill.order_id());
        if (!index) {
            return Outcome::failure(ApplyFillError::UnknownOrder);
        }

        const auto before = orders_[*index];
        const auto cutoff = instrument_cutoffs_.find(before.request().instrument_id());
        if (cutoff != instrument_cutoffs_.end() && fill.executed_at() >= cutoff->second) {
            return Outcome::failure(ApplyFillError::InstrumentClosed);
        }
        auto updated = before;
        const auto applied = updated.apply_fill(fill);
        if (!applied) {
            return Outcome::failure(applied.error());
        }
        fill_active_ = true;
        try {
            const auto [entry, inserted] = executions_.emplace(fill.execution_id(), fill);
            (void)entry;
            if (!inserted) {
                fill_active_ = false;
                return Outcome::failure(ApplyFillError::ConflictingExecution);
            }
        } catch (...) {
            fill_active_ = false;
            throw;
        }
        return Outcome::success(PreparedFill{this, *index, fill.execution_id(),
            FillApplication::Applied, before, updated});
    }

}  // namespace orvyquant
