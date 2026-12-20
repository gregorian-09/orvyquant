#ifndef ORVYQUANT_DOMAIN_TARGET_CHILD_REPLACEMENT_HPP
#define ORVYQUANT_DOMAIN_TARGET_CHILD_REPLACEMENT_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/orders/target_order_template.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Failure while planning a sequential target-child replacement.
    enum class TargetChildReplacementError : std::uint8_t {
        SubmissionRejected,    ///< A rejected candidate has no accepted child order to link.
        DifferentTarget,       ///< Old and new children belong to different target streams.
        NonIncreasingRevision, ///< The replacement must use a newer target revision.
        ChildOrderMismatch,    ///< The recorded old candidate does not identify the working order.
        QuantityOutOfRange,    ///< Chain-total request quantity cannot be represented.
    };

    /**
     * @brief Links one accepted child order to its target candidate and submission key.
     *
     * Rejected submissions create no link and consume no `OrderId`. Exact
     * submission retries reuse the receipt's accepted order ID; the
     * `OrderSubmissions` registry remains the source of retry idempotency.
     */
    class TargetChildOrderLink {
    public:
        /**
         * @brief Creates a link only for an accepted submission receipt.
         * @param candidate Target candidate submitted to the order flow.
         * @param submission_id Idempotency key used for that candidate.
         * @param receipt Original accepted or rejected submission decision.
         * @return Link to the accepted child, or `SubmissionRejected` when no order ID was assigned.
         */
        [[nodiscard]] static constexpr Result<TargetChildOrderLink, TargetChildReplacementError> from_submission(
                const TargetOrderCandidate &candidate, const OrderSubmissionId submission_id,
                const OrderSubmissionReceipt &receipt) noexcept {
            if (!receipt.order_id || *receipt.order_id == OrderId{}) {
                return Result<TargetChildOrderLink, TargetChildReplacementError>::failure(
                        TargetChildReplacementError::SubmissionRejected);
            }
            return Result<TargetChildOrderLink, TargetChildReplacementError>::success(
                    TargetChildOrderLink{candidate, submission_id, *receipt.order_id});
        }

        [[nodiscard]] constexpr const TargetOrderCandidate &candidate() const noexcept { return candidate_; }
        [[nodiscard]] constexpr OrderSubmissionId submission_id() const noexcept { return submission_id_; }
        [[nodiscard]] constexpr OrderId order_id() const noexcept { return order_id_; }

    private:
        constexpr TargetChildOrderLink(const TargetOrderCandidate &candidate,
                                       const OrderSubmissionId submission_id,
                                       const OrderId order_id) noexcept
            : candidate_{candidate}, submission_id_{submission_id}, order_id_{order_id} {}

        TargetOrderCandidate candidate_;
        OrderSubmissionId submission_id_;
        OrderId order_id_;
    };

    /// Next action for replacing or superseding one target child order.
    enum class TargetChildReplacementAction : std::uint8_t {
        Submit,            ///< Prior child is terminal; submit the new candidate.
        CancelThenReplace, ///< Cancel the old child, then submit the chain-total request.
        CancelThenSubmit,  ///< Instrument or side changed; cancel the old child, then submit the new delta.
        AwaitCancellation, ///< Cancellation is already pending; wait and reconcile again.
    };

    /**
     * @brief Read-only plan for changing a target's working child order.
     *
     * The plan does not mutate orders or submit requests. Callers execute its
     * action through the replay context and existing cancellation/submission
     * contracts. An order in `PendingCancel` is not replaced from a stale
     * snapshot because it may still fill before cancellation takes effect.
     */
    class TargetChildReplacementPlan {
    public:
        /**
         * @brief Plans a sequential child replacement for a newer target revision.
         * @param previous_link Accepted child-order association from the prior target revision.
         * @param previous_order Current accepted child-order snapshot.
         * @param next_candidate Candidate generated from the newer target revision.
         * @return The action and candidate to submit, or a diagnostic without mutation.
         *
         * For same-side replacement, the existing replacement API expects a
         * desired total across the old and new order chain. The new request
         * therefore adds the old request's total quantity to the new
         * reconciliation delta. The replacement API subtracts prior fills,
         * leaving the required post-cancellation remainder. If the side
         * changes, the old child must be canceled before submitting the new
         * instrument or side, so no atomic venue replacement is assumed.
         */
        [[nodiscard]] static Result<TargetChildReplacementPlan, TargetChildReplacementError> make(
                const TargetChildOrderLink &previous_link, const WorkingOrder &previous_order,
                const TargetOrderCandidate &next_candidate) noexcept {
            using Outcome = Result<TargetChildReplacementPlan, TargetChildReplacementError>;
            const auto &previous_candidate = previous_link.candidate();
            if (previous_order.id() != previous_link.order_id()) {
                return Outcome::failure(TargetChildReplacementError::ChildOrderMismatch);
            }
            if (previous_candidate.target_key() != next_candidate.target_key()) {
                return Outcome::failure(TargetChildReplacementError::DifferentTarget);
            }
            if (next_candidate.revision() <= previous_candidate.revision()) {
                return Outcome::failure(TargetChildReplacementError::NonIncreasingRevision);
            }
            const auto &previous_request = previous_candidate.request();
            const auto current_request = previous_order.request();
            if (current_request.instrument_id() != previous_request.instrument_id() ||
                current_request.side() != previous_request.side()) {
                return Outcome::failure(TargetChildReplacementError::ChildOrderMismatch);
            }
            if (previous_order.status() == OrderStatus::PendingCancel) {
                return Outcome::success(TargetChildReplacementPlan{
                        TargetChildReplacementAction::AwaitCancellation, previous_order.id(), std::nullopt});
            }
            if (is_terminal(previous_order.status())) {
                return Outcome::success(TargetChildReplacementPlan{
                        TargetChildReplacementAction::Submit, previous_order.id(), next_candidate});
            }
            const auto &next_request = next_candidate.request();
            if (previous_request.instrument_id() != next_request.instrument_id() ||
                previous_request.side() != next_request.side()) {
                return Outcome::success(TargetChildReplacementPlan{
                        TargetChildReplacementAction::CancelThenSubmit, previous_order.id(), next_candidate});
            }

            const auto chain_total = current_request.quantity().checked_add(
                    next_candidate.request().quantity());
            if (!chain_total) {
                return Outcome::failure(TargetChildReplacementError::QuantityOutOfRange);
            }
            const auto replacement = next_candidate.with_quantity(*chain_total);
            if (!replacement) {
                return Outcome::failure(TargetChildReplacementError::QuantityOutOfRange);
            }
            return Outcome::success(TargetChildReplacementPlan{
                    TargetChildReplacementAction::CancelThenReplace,
                    previous_order.id(), replacement});
        }

        /// Returns the required action for the current child state.
        [[nodiscard]] TargetChildReplacementAction action() const noexcept { return action_; }
        /// Returns the accepted child that must be canceled or awaited.
        [[nodiscard]] OrderId previous_order_id() const noexcept { return previous_order_id_; }
        /// Returns the candidate to submit, or empty while cancellation is pending.
        [[nodiscard]] const std::optional<TargetOrderCandidate> &next_candidate() const noexcept {
            return next_candidate_;
        }

    private:
        TargetChildReplacementPlan(const TargetChildReplacementAction action,
                                   const OrderId previous_order_id,
                                   std::optional<TargetOrderCandidate> next_candidate) noexcept
            : action_{action}, previous_order_id_{previous_order_id},
              next_candidate_{next_candidate} {}

        TargetChildReplacementAction action_;
        OrderId previous_order_id_;
        std::optional<TargetOrderCandidate> next_candidate_;
    };

    static_assert(sizeof(TargetChildReplacementAction) == 1);
    static_assert(sizeof(TargetChildOrderLink) <= 160);
    static_assert(std::is_trivially_copyable_v<TargetChildOrderLink>);
    static_assert(std::is_trivially_copyable_v<TargetChildReplacementPlan>);

} // namespace orvyquant

#endif
