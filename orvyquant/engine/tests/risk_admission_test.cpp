#include "orvyquant/engine/headers/risk_admission.hpp"

#include <variant>

namespace {

    using namespace orvyquant;

    /** @brief Keeps an order receipt and its reduction decision together. */
    bool accepted_submission_retains_risk_decision() {
        const RiskSubmissionReceipt receipt{
                OrderSubmissionReceipt{.order_id = OrderId{7}, .is_new = true},
                RiskSubmissionDecision{RiskGateDecision{
                        .disposition = RiskGateDisposition::Reduced,
                        .maximum_quantity = Quantity::from_scaled_units(4),
                        .diagnostics = {{.constraint_id = RiskConstraintId{2},
                                         .reason_code = RiskReasonCode{5}}}}},
        };
        return receipt.order_id == OrderId{7} &&
               receipt.decision.disposition == RiskGateDisposition::Reduced &&
               receipt.decision.maximum_quantity == Quantity::from_scaled_units(4) &&
               receipt.decision.diagnostics.size() == 1;
    }

    /** @brief Returns risk rejections with diagnostics, apart from ordinary submission errors. */
    bool rejection_and_gate_failure_are_typed() {
        const RiskGateDecision rejection{
                .disposition = RiskGateDisposition::Rejected,
                .maximum_quantity = std::nullopt,
                .diagnostics = {{.constraint_id = RiskConstraintId{3},
                                 .reason_code = RiskReasonCode{8}}},
        };
        const RiskSubmissionError rejected{rejection};
        const RiskSubmissionError gate_failure{HardRiskGateError::AllocationFailure};
        const RiskSubmissionError order_failure{OrderSubmissionError::OrderIdsExhausted};
        const auto *rejected_decision = std::get_if<RiskGateDecision>(&rejected);
        return rejected_decision &&
               rejected_decision->disposition == RiskGateDisposition::Rejected &&
               rejected_decision->diagnostics.size() == 1 &&
               std::get_if<HardRiskGateError>(&gate_failure) != nullptr &&
               std::get_if<OrderSubmissionError>(&order_failure) != nullptr;
    }

} // namespace

int main() {
    return accepted_submission_retains_risk_decision() && rejection_and_gate_failure_are_typed() ? 0 : 1;
}
