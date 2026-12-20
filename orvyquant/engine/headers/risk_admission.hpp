#ifndef ORVYQUANT_ENGINE_HEADERS_RISK_ADMISSION_HPP
#define ORVYQUANT_ENGINE_HEADERS_RISK_ADMISSION_HPP

#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <variant>

namespace orvyquant {

    /**
     * @brief Accepted order receipt paired with its hard-risk outcome.
     *
     * A reduced decision describes the effective quantity submitted to the
     * order registry. An allowed decision preserves the caller's validated
     * quantity. A rejected decision is returned as `RiskSubmissionError` and
     * never appears in this receipt.
     */
    struct RiskSubmissionReceipt {
        OrderSubmissionReceipt submission; ///< Registry receipt and assigned ID, when accepted.
        RiskGateDecision decision;         ///< Hard-risk decision for the accepted request.
    };

    /**
     * @brief Failure of a risk-aware order submission.
     *
     * `OrderSubmissionError` reports ordinary admission failures.
     * `HardRiskGateError` reports malformed constraints or evaluation failure.
     * A `RiskGateDecision` alternative is a hard-risk rejection and retains its
     * diagnostics. Risk failures do not record a submission or consume an ID.
     */
    using RiskSubmissionError =
            std::variant<OrderSubmissionError, HardRiskGateError, RiskGateDecision>;

    using RiskSubmissionResult = Result<RiskSubmissionReceipt, RiskSubmissionError>;

} // namespace orvyquant

#endif
