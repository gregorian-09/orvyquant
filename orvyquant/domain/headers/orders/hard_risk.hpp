#ifndef ORVYQUANT_DOMAIN_HARD_RISK_HPP
#define ORVYQUANT_DOMAIN_HARD_RISK_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/target_order_template.hpp"

#include <concepts>
#include <cstdint>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Stable configuration identity for one user-defined hard-risk constraint.
    enum class RiskConstraintId : std::uint32_t {};

    /// Constraint-specific diagnostic code; zero is reserved as invalid.
    enum class RiskReasonCode : std::uint32_t {};

    /// Source identity retained while a candidate passes through risk evaluation.
    using RiskCandidateSource = std::variant<OrderSubmissionId, PositionTargetKey, PortfolioTargetSetKey>;

    /// Order proposal assessed against immutable, point-in-time risk inputs.
    struct RiskCandidate {
        RiskCandidateSource source; ///< Direct submission or persistent target source.
        OrderRequest request;       ///< Effective request whose quantity may be rejected or reduced.
    };

    /// Identifies the configured constraint and its user-defined rejection reason.
    struct RiskDiagnostic {
        RiskConstraintId constraint_id; ///< Constraint that produced this diagnostic.
        RiskReasonCode reason_code;     ///< Constraint-specific reason; interpretation stays with its owner.
    };

    /// One constraint's proposed treatment of a candidate order.
    enum class RiskAssessmentKind : std::uint8_t {
        Allow,  ///< This constraint imposes no restriction on the candidate.
        Reject, ///< The candidate must not be admitted.
        Reduce, ///< The candidate quantity must be capped at the proposed amount.
    };

    /// Read-only outcome emitted by one hard-risk constraint.
    struct RiskAssessment {
        RiskAssessmentKind kind{RiskAssessmentKind::Allow}; ///< Constraint outcome.
        std::optional<Quantity> maximum_quantity;           ///< Required only when `kind` is `Reduce`.
        std::optional<RiskDiagnostic> diagnostic;           ///< Required for reject and reduce outcomes.

        [[nodiscard]] static constexpr RiskAssessment allow() noexcept {
            return RiskAssessment{.kind = RiskAssessmentKind::Allow,
                                  .maximum_quantity = std::nullopt,
                                  .diagnostic = std::nullopt};
        }

        [[nodiscard]] static constexpr RiskAssessment reject(const RiskDiagnostic diagnostic) noexcept {
            return RiskAssessment{.kind = RiskAssessmentKind::Reject,
                                  .maximum_quantity = std::nullopt,
                                  .diagnostic = diagnostic};
        }

        [[nodiscard]] static constexpr RiskAssessment reduce_to(
                const Quantity maximum_quantity, const RiskDiagnostic diagnostic) noexcept {
            return RiskAssessment{.kind = RiskAssessmentKind::Reduce,
                                  .maximum_quantity = maximum_quantity,
                                  .diagnostic = diagnostic};
        }
    };

    /// Combined disposition after every configured hard-risk constraint evaluates.
    enum class RiskGateDisposition : std::uint8_t {
        Allowed,  ///< All constraints allow the original quantity.
        Rejected, ///< At least one constraint rejects; rejection overrides reductions.
        Reduced,  ///< No constraint rejects; the smallest proposed quantity is used.
    };

    /// Failures from malformed policy output or inability to retain audit diagnostics.
    enum class HardRiskGateError : std::uint8_t {
        InvalidCandidate,  ///< Candidate source or instrument identity is invalid.
        InvalidAssessment, ///< Constraint output is malformed or would increase quantity.
        AllocationFailure, ///< Diagnostic storage failed; the gate does not allow the candidate.
    };

    /// Deterministic result of applying the full configured constraint set.
    struct RiskGateDecision {
        RiskGateDisposition disposition;          ///< Combined allow, reject, or reduce outcome.
        std::optional<Quantity> maximum_quantity; ///< Present only when the combined outcome is `Reduced`.
        std::vector<RiskDiagnostic> diagnostics;  ///< Non-allow results in configured constraint order.
    };

    static_assert(sizeof(RiskConstraintId) == sizeof(std::uint32_t));
    static_assert(sizeof(RiskReasonCode) == sizeof(std::uint32_t));
    static_assert(sizeof(RiskAssessmentKind) == 1);
    static_assert(sizeof(RiskGateDisposition) == 1);
    static_assert(sizeof(HardRiskGateError) == 1);
    static_assert(std::is_trivially_copyable_v<RiskDiagnostic>);
    static_assert(std::is_trivially_copyable_v<RiskAssessment>);
    static_assert(std::is_trivially_copyable_v<RiskCandidate>);

    namespace detail {

        [[nodiscard]] inline bool valid_risk_candidate(const RiskCandidate &candidate) noexcept {
            if (candidate.request.instrument_id() == InstrumentId{} ||
                candidate.request.quantity().scaled_units() == 0) {
                return false;
            }
            if (const auto *direct = std::get_if<OrderSubmissionId>(&candidate.source)) {
                return direct->sequence != 0 && direct->submitter != OrderSubmitterId{};
            }
            if (const auto *position = std::get_if<PositionTargetKey>(&candidate.source)) {
                const bool valid_owner = position->owner.kind() == TargetOwnerKind::Account ||
                                         position->owner.kind() == TargetOwnerKind::Portfolio;
                return position->producer != IntentProducerId{} && position->owner.value() != 0 &&
                       valid_owner && position->target != PositionTargetId{};
            }
            const auto *portfolio = std::get_if<PortfolioTargetSetKey>(&candidate.source);
            if (portfolio == nullptr) {
                return false;
            }
            const bool valid_owner = portfolio->owner.kind() == TargetOwnerKind::Account ||
                                     portfolio->owner.kind() == TargetOwnerKind::Portfolio;
            return portfolio->producer != IntentProducerId{} && portfolio->owner.value() != 0 &&
                   valid_owner && portfolio->target != PortfolioTargetSetId{};
        }

        [[nodiscard]] inline bool valid_risk_diagnostic(const RiskDiagnostic &diagnostic) noexcept {
            return diagnostic.constraint_id != RiskConstraintId{} && diagnostic.reason_code != RiskReasonCode{};
        }

    } // namespace detail

    /**
     * @brief Combines every configured hard-risk constraint without allowing overrides.
     *
     * The gate owns one or more immutable constraint policies. It evaluates
     * them all in tuple order, even after a rejection, so the result retains
     * deterministic diagnostics. Any rejection overrides all reductions;
     * otherwise reductions combine by taking the smallest quantity. Invalid
     * policy output and diagnostic allocation failure return an error, never
     * an allow decision. This is a per-run value and is not thread-safe.
     *
     * A user-defined constraint receives a const snapshot and must inspect
     * only data available at `snapshot.as_of()`. The engine applies this gate
     * to direct and generated order candidates; it is separate from optional
     * risk/exit policies that may request cancellation or reduction actions.
     */
    template <typename... Constraints>
        requires(sizeof...(Constraints) > 0)
    class HardRiskGate {
    public:
        explicit HardRiskGate(Constraints... constraints)
            : constraints_{std::move(constraints)...} {}

        /**
         * @brief Evaluates all configured constraints against one decision snapshot.
         * @tparam Snapshot Immutable caller-defined risk inputs with `as_of()` time.
         * @param candidate Direct or generated order request and stable source identity.
         * @param snapshot Portfolio, P&L, market, and working-order data available at one time.
         * @return Combined hard-gate outcome; any error must be treated as rejection.
         */
        template <typename Snapshot>
            requires requires(const Snapshot &snapshot) {
                { snapshot.as_of() } -> std::same_as<MarketTimestamp>;
            } && (requires(const Constraints &constraint, const RiskCandidate &candidate,
                           const Snapshot &snapshot) {
                         { constraint.assess(candidate, snapshot) } noexcept -> std::same_as<RiskAssessment>;
                     } &&
                  ...)
        [[nodiscard]] Result<RiskGateDecision, HardRiskGateError> evaluate(
                const RiskCandidate &candidate, const Snapshot &snapshot) const {
            using Outcome = Result<RiskGateDecision, HardRiskGateError>;
            if (!detail::valid_risk_candidate(candidate)) {
                return Outcome::failure(HardRiskGateError::InvalidCandidate);
            }

            EvaluationState state;
            std::vector<RiskDiagnostic> diagnostics;
            try {
                std::apply([this, &candidate, &snapshot, &state, &diagnostics](const auto &...constraints) {
                    (assess_one(constraints, candidate, snapshot, state, diagnostics), ...);
                },
                           constraints_);
            } catch (const std::bad_alloc &) {
                return Outcome::failure(HardRiskGateError::AllocationFailure);
            }

            if (state.invalid_assessment) {
                return Outcome::failure(HardRiskGateError::InvalidAssessment);
            }
            if (state.rejected) {
                return Outcome::success(RiskGateDecision{
                        .disposition = RiskGateDisposition::Rejected,
                        .maximum_quantity = std::nullopt,
                        .diagnostics = std::move(diagnostics),
                });
            }
            if (state.maximum_quantity && *state.maximum_quantity != candidate.request.quantity()) {
                return Outcome::success(RiskGateDecision{
                        .disposition = RiskGateDisposition::Reduced,
                        .maximum_quantity = state.maximum_quantity,
                        .diagnostics = std::move(diagnostics),
                });
            }
            return Outcome::success(RiskGateDecision{
                    .disposition = RiskGateDisposition::Allowed,
                    .maximum_quantity = std::nullopt,
                    .diagnostics = std::move(diagnostics),
            });
        }

    private:
        struct EvaluationState {
            bool rejected{};
            bool invalid_assessment{};
            std::optional<Quantity> maximum_quantity;
        };

        static void append_diagnostic(const RiskDiagnostic &diagnostic,
                                      std::vector<RiskDiagnostic> &diagnostics) {
            if (diagnostics.empty()) {
                diagnostics.reserve(sizeof...(Constraints));
            }
            diagnostics.push_back(diagnostic);
        }

        template <typename Constraint, typename Snapshot>
        static void assess_one(const Constraint &constraint, const RiskCandidate &candidate,
                               const Snapshot &snapshot, EvaluationState &state,
                               std::vector<RiskDiagnostic> &diagnostics) {
            const auto assessment = constraint.assess(candidate, snapshot);
            switch (assessment.kind) {
            case RiskAssessmentKind::Allow:
                state.invalid_assessment = state.invalid_assessment || assessment.maximum_quantity.has_value() ||
                                           assessment.diagnostic.has_value();
                return;
            case RiskAssessmentKind::Reject:
                if (assessment.maximum_quantity || !assessment.diagnostic ||
                    !detail::valid_risk_diagnostic(*assessment.diagnostic)) {
                    state.invalid_assessment = true;
                    return;
                }
                append_diagnostic(*assessment.diagnostic, diagnostics);
                state.rejected = true;
                return;
            case RiskAssessmentKind::Reduce:
                if (!assessment.maximum_quantity || !assessment.diagnostic ||
                    assessment.maximum_quantity->scaled_units() == 0 ||
                    assessment.maximum_quantity->scaled_units() >= candidate.request.quantity().scaled_units() ||
                    !detail::valid_risk_diagnostic(*assessment.diagnostic)) {
                    state.invalid_assessment = true;
                    return;
                }
                append_diagnostic(*assessment.diagnostic, diagnostics);
                if (!state.maximum_quantity ||
                    assessment.maximum_quantity->scaled_units() < state.maximum_quantity->scaled_units()) {
                    state.maximum_quantity = assessment.maximum_quantity;
                }
                return;
            default:
                state.invalid_assessment = true;
                return;
            }
        }

        std::tuple<Constraints...> constraints_;
    };

} // namespace orvyquant

#endif
