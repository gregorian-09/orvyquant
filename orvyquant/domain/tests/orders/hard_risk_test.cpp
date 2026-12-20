#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <utility>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    struct Snapshot {
        MarketTimestamp available_at;

        [[nodiscard]] constexpr MarketTimestamp as_of() const noexcept { return available_at; }
    };

    constexpr auto owner = test_support::must_have_value(TargetOwner::portfolio(PortfolioId{9}));
    constexpr auto position_key = test_support::must_have_value(
            PositionTargetKey::make(IntentProducerId{2}, owner, PositionTargetId{3}));
    constexpr RiskDiagnostic first_diagnostic{.constraint_id = RiskConstraintId{1},
                                              .reason_code = RiskReasonCode{10}};
    constexpr RiskDiagnostic second_diagnostic{.constraint_id = RiskConstraintId{2},
                                               .reason_code = RiskReasonCode{20}};
    constexpr RiskDiagnostic third_diagnostic{.constraint_id = RiskConstraintId{3},
                                              .reason_code = RiskReasonCode{30}};
    constexpr auto timestamp = MarketTimestamp{std::chrono::nanoseconds{100}};

    Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    OrderRequest market_buy(const std::uint64_t units) {
        return test_support::must_have_value(
                OrderRequest::market(InstrumentId{42}, OrderSide::Buy, quantity(units)));
    }

    RiskCandidate direct_candidate(const std::uint64_t units) {
        return RiskCandidate{
                .source = OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{4}},
                .request = market_buy(units),
        };
    }

    RiskCandidate target_candidate(const std::uint64_t units) {
        return RiskCandidate{
                .source = position_key,
                .request = market_buy(units),
        };
    }

    struct AllowConstraint {
        [[nodiscard]] static RiskAssessment assess([[maybe_unused]] const RiskCandidate &candidate,
                                                   [[maybe_unused]] const Snapshot &snapshot) noexcept {
            return RiskAssessment::allow();
        }
    };

    struct ReductionConstraint {
        Quantity maximum;
        RiskDiagnostic diagnostic;

        [[nodiscard]] RiskAssessment assess([[maybe_unused]] const RiskCandidate &candidate,
                                            [[maybe_unused]] const Snapshot &snapshot) const noexcept {
            return RiskAssessment::reduce_to(maximum, diagnostic);
        }
    };

    struct RejectionConstraint {
        RiskDiagnostic diagnostic;

        [[nodiscard]] RiskAssessment assess([[maybe_unused]] const RiskCandidate &candidate,
                                            [[maybe_unused]] const Snapshot &snapshot) const noexcept {
            return RiskAssessment::reject(diagnostic);
        }
    };

    struct InvalidAssessmentConstraint {
        [[nodiscard]] static RiskAssessment assess([[maybe_unused]] const RiskCandidate &candidate,
                                                   [[maybe_unused]] const Snapshot &snapshot) noexcept {
            return RiskAssessment::reduce_to(quantity(101), first_diagnostic);
        }
    };

    struct InvalidKindConstraint {
        [[nodiscard]] static RiskAssessment assess([[maybe_unused]] const RiskCandidate &candidate,
                                                   [[maybe_unused]] const Snapshot &snapshot) noexcept {
            return RiskAssessment{
                    .kind = static_cast<RiskAssessmentKind>(std::numeric_limits<std::uint8_t>::max()),
                    .maximum_quantity = std::nullopt,
                    .diagnostic = std::nullopt,
            };
        }
    };

    static_assert(RiskDecisionSnapshot<Snapshot>);
    static_assert(HardRiskConstraint<AllowConstraint, Snapshot>);
    static_assert(HardRiskConstraint<ReductionConstraint, Snapshot>);
    static_assert(HardRiskConstraint<RejectionConstraint, Snapshot>);

    /** @brief Allows the original request only when every configured constraint passes. */
    bool allows_only_after_all_constraints_pass() {
        const HardRiskGate gate{AllowConstraint{}, AllowConstraint{}};
        const auto candidate = direct_candidate(100);
        const auto decision = gate.evaluate(candidate, Snapshot{timestamp});
        return decision && decision.value().disposition == RiskGateDisposition::Allowed &&
               !decision.value().maximum_quantity && decision.value().diagnostics.empty() &&
               candidate.request.quantity().scaled_units() == 100;
    }

    /** @brief Combines multiple reduction limits by the smallest quantity and retains order. */
    bool reductions_select_the_strictest_limit() {
        const HardRiskGate gate{
                ReductionConstraint{.maximum = quantity(70), .diagnostic = first_diagnostic},
                ReductionConstraint{.maximum = quantity(35), .diagnostic = second_diagnostic},
                AllowConstraint{},
        };
        const auto decision = gate.evaluate(target_candidate(100), Snapshot{timestamp});
        return decision && decision.value().disposition == RiskGateDisposition::Reduced &&
               decision.value().maximum_quantity == quantity(35) &&
               decision.value().diagnostics.size() == 2 &&
               decision.value().diagnostics.at(0).constraint_id == RiskConstraintId{1} &&
               decision.value().diagnostics.at(1).constraint_id == RiskConstraintId{2};
    }

    /** @brief Makes any rejection override reductions while still collecting ordered diagnostics. */
    bool rejection_overrides_reductions_and_evaluates_the_full_set() {
        const HardRiskGate gate{
                ReductionConstraint{.maximum = quantity(80), .diagnostic = first_diagnostic},
                RejectionConstraint{second_diagnostic},
                ReductionConstraint{.maximum = quantity(60), .diagnostic = third_diagnostic},
        };
        const auto decision = gate.evaluate(direct_candidate(100), Snapshot{timestamp});
        return decision && decision.value().disposition == RiskGateDisposition::Rejected &&
               !decision.value().maximum_quantity && decision.value().diagnostics.size() == 3 &&
               decision.value().diagnostics.at(0).constraint_id == RiskConstraintId{1} &&
               decision.value().diagnostics.at(1).constraint_id == RiskConstraintId{2} &&
               decision.value().diagnostics.at(2).constraint_id == RiskConstraintId{3};
    }

    /** @brief Fails closed for malformed constraint output and invalid candidate identities. */
    bool rejects_malformed_assessments_and_candidates() {
        const HardRiskGate invalid_gate{InvalidAssessmentConstraint{}};
        const auto invalid_assessment = invalid_gate.evaluate(direct_candidate(100), Snapshot{timestamp});
        const HardRiskGate invalid_kind_gate{InvalidKindConstraint{}};
        const auto invalid_kind = invalid_kind_gate.evaluate(direct_candidate(100), Snapshot{timestamp});
        const auto invalid_candidate = RiskCandidate{
                .source = OrderSubmissionId{.sequence = 0, .submitter = OrderSubmitterId{}},
                .request = market_buy(100),
        };
        const HardRiskGate allow_gate{AllowConstraint{}};
        const auto invalid_identity = allow_gate.evaluate(invalid_candidate, Snapshot{timestamp});
        return !invalid_assessment && invalid_assessment.error() == HardRiskGateError::InvalidAssessment &&
               !invalid_kind && invalid_kind.error() == HardRiskGateError::InvalidAssessment &&
               !invalid_identity && invalid_identity.error() == HardRiskGateError::InvalidCandidate;
    }

    /** @brief Uses the same hard constraints for direct orders and target-generated requests. */
    bool constrains_direct_and_generated_candidates_equally() {
        const HardRiskGate gate{
                ReductionConstraint{.maximum = quantity(40), .diagnostic = first_diagnostic}};
        const auto direct = gate.evaluate(direct_candidate(100), Snapshot{timestamp});
        const auto generated = gate.evaluate(target_candidate(100), Snapshot{timestamp});
        return direct && generated && direct.value().disposition == RiskGateDisposition::Reduced &&
               generated.value().disposition == direct.value().disposition &&
               generated.value().maximum_quantity == direct.value().maximum_quantity &&
               direct_candidate(100).request.quantity().scaled_units() == 100;
    }

} // namespace

int main() {
    try {
        return allows_only_after_all_constraints_pass() && reductions_select_the_strictest_limit() &&
                               rejection_overrides_reductions_and_evaluates_the_full_set() &&
                               rejects_malformed_assessments_and_candidates() &&
                               constrains_direct_and_generated_candidates_equally()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
