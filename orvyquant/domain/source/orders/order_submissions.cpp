#include "orvyquant/domain/headers/orders/order_submissions.hpp"

namespace orvyquant {

    Result<FillApplication, ApplyFillError> OrderSubmissions::apply_fill(const Fill& fill) {
        using Outcome = Result<FillApplication, ApplyFillError>;
        if (active_key_) {
            return Outcome::failure(ApplyFillError::AdmissionInProgress);
        }
        const auto prior = executions_.find(fill.execution_id());
        if (prior != executions_.end()) {
            return prior->second == fill
                ? Outcome::success(FillApplication::AlreadyApplied)
                : Outcome::failure(ApplyFillError::ConflictingExecution);
        }
        const auto index = order_index(fill.order_id());
        if (!index) {
            return Outcome::failure(ApplyFillError::UnknownOrder);
        }

        // Keep the original order intact until the execution has been stored.
        auto updated = orders_[*index];
        const auto applied = updated.apply_fill(fill);
        if (!applied) {
            return Outcome::failure(applied.error());
        }
        executions_.emplace(fill.execution_id(), fill);
        orders_[*index] = updated;
        return Outcome::success(FillApplication::Applied);
    }

}  // namespace orvyquant
