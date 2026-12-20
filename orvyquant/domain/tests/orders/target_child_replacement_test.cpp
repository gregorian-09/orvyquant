#include "orvyquant/domain/headers/orders/target_child_replacement.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <cstdint>
#include <limits>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    constexpr InstrumentId instrument{31};
    constexpr auto owner = test_support::must_have_value(TargetOwner::account(AccountId{6}));
    constexpr auto key = test_support::must_have_value(
            PositionTargetKey::make(IntentProducerId{4}, owner, PositionTargetId{9}));
    constexpr auto revision_one = test_support::must_have_value(IntentRevision::from_value(1));
    constexpr auto revision_two = test_support::must_have_value(IntentRevision::from_value(2));
    constexpr auto profile = test_support::must_have_value(ExecutionProfileId::from_value(3));
    constexpr auto price = test_support::must_have_value(Price::from_scaled_units(100));

    template <typename Value>
    bool has_error(const Result<Value, TargetChildReplacementError> &result,
                   const TargetChildReplacementError expected) noexcept {
        if (result) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr TargetOrderCandidate candidate(const OrderSide side, const std::uint64_t units,
                                             const IntentRevision revision = revision_two,
                                             const PositionTargetKey &target_key = key) {
        const auto request = test_support::must_have_value(
                OrderRequest::market(instrument, side, quantity(units)));
        return test_support::must_have_value(
                TargetOrderCandidate::make(request, profile, target_key, revision));
    }

    constexpr WorkingOrder accepted_order(const std::uint64_t units, const OrderSide side = OrderSide::Buy) {
        const auto request = test_support::must_have_value(
                OrderRequest::market(instrument, side, quantity(units)));
        return WorkingOrder::from_accepted(OrderId{1}, request);
    }

    constexpr TargetChildOrderLink link(const TargetOrderCandidate &target_candidate,
                                        const OrderId order_id = OrderId{1}) {
        const OrderSubmissionReceipt receipt{.order_id = order_id, .is_new = true};
        return test_support::must_have_value(TargetChildOrderLink::from_submission(
                target_candidate,
                OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{2}}, receipt));
    }

    constexpr Fill execution(const std::uint64_t units) {
        return test_support::must_have_value(Fill::from_execution(
                ExecutionId{1}, OrderId{1}, instrument, OrderSide::Buy, price,
                quantity(units), MarketTimestamp{}));
    }

    TargetChildReplacementPlan plan_for(
            const TargetOrderCandidate &next, const bool partially_filled = false,
            const bool pending_cancel = false, const bool canceled = false) {
        const auto old = candidate(OrderSide::Buy, 100, revision_one);
        auto working = accepted_order(100);
        if (partially_filled) {
            (void)working.apply_fill(execution(40));
        }
        if (pending_cancel) {
            (void)working.request_cancel();
        }
        if (canceled) {
            (void)working.cancel();
        }
        return test_support::must_have_value(TargetChildReplacementPlan::make(link(old), working, next));
    }

    /** @brief Rebuilds chain-total size so replacement subtracts earlier fills once. */
    bool same_side_replacement_accounts_for_prior_partial_fills() {
        const auto plan = plan_for(candidate(OrderSide::Buy, 20), true);
        if (!plan.next_candidate()) {
            return false;
        }
        const auto &requested_total = plan.next_candidate()->request();
        return plan.action() == TargetChildReplacementAction::CancelThenReplace &&
               plan.previous_order_id() == OrderId{1} &&
               requested_total.quantity().scaled_units() == 120 &&
               requested_total.side() == OrderSide::Buy;
    }

    /** @brief Requires cancellation before submitting a replacement that reverses side. */
    bool side_change_uses_sequential_cancel_then_submit() {
        const auto next = candidate(OrderSide::Sell, 60);
        const auto plan = plan_for(next);
        return plan.action() == TargetChildReplacementAction::CancelThenSubmit &&
               plan.next_candidate().has_value() &&
               plan.next_candidate()->request().quantity().scaled_units() == 60 &&
               plan.next_candidate()->request().side() == OrderSide::Sell;
    }

    /** @brief Waits for pending cancellation and resubmits only after it is effective. */
    bool pending_cancel_requires_fresh_reconciliation() {
        const auto plan = plan_for(candidate(OrderSide::Buy, 20), false, true);
        return plan.action() == TargetChildReplacementAction::AwaitCancellation &&
               !plan.next_candidate().has_value();
    }

    /** @brief Submits directly when the previous child is already terminal. */
    bool terminal_child_does_not_receive_a_second_cancel() {
        const auto plan = plan_for(candidate(OrderSide::Buy, 20), false, false, true);
        return plan.action() == TargetChildReplacementAction::Submit &&
               plan.next_candidate().has_value() &&
               plan.next_candidate()->request().quantity().scaled_units() == 20;
    }

    /** @brief Uses the current replacement request when advancing another revision. */
    bool repeated_replacement_uses_current_child_total() {
        const auto prior_candidate = candidate(OrderSide::Buy, 120, revision_two);
        auto current_order = accepted_order(80);
        (void)current_order.apply_fill(execution(10));
        const auto next = candidate(OrderSide::Buy, 10,
                                    test_support::must_have_value(IntentRevision::from_value(3)));
        const auto result = TargetChildReplacementPlan::make(link(prior_candidate), current_order, next);
        if (!result || !result.value().next_candidate()) {
            return false;
        }
        return result.value().next_candidate()->request().quantity().scaled_units() == 90;
    }

    /** @brief Rejects wrong target identities and non-increasing revisions. */
    bool rejects_unrelated_or_stale_candidates() {
        const auto old = candidate(OrderSide::Buy, 100, revision_one);
        const auto working = accepted_order(100);
        const auto other_key = test_support::must_have_value(
                PositionTargetKey::make(IntentProducerId{4}, owner, PositionTargetId{10}));
        const auto different_target = TargetChildReplacementPlan::make(
                link(old), working, candidate(OrderSide::Buy, 20, revision_two, other_key));
        const auto same_revision = TargetChildReplacementPlan::make(
                link(old), working, candidate(OrderSide::Buy, 20, revision_one));
        return has_error(different_target, TargetChildReplacementError::DifferentTarget) &&
               has_error(same_revision, TargetChildReplacementError::NonIncreasingRevision);
    }

    /** @brief Rejects chain totals that exceed the quantity range. */
    bool rejects_chain_total_overflow_without_mutating_order() {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto old_candidate = candidate(OrderSide::Buy, maximum, revision_one);
        const auto next_candidate = candidate(OrderSide::Buy, 1);
        const auto request = test_support::must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, quantity(maximum)));
        const auto working = WorkingOrder::from_accepted(OrderId{1}, request);
        const auto result = TargetChildReplacementPlan::make(link(old_candidate), working, next_candidate);
        return has_error(result, TargetChildReplacementError::QuantityOutOfRange) &&
               working.open_quantity().scaled_units() == maximum &&
               working.status() == OrderStatus::Working;
    }

    /** @brief Rejects rejected receipts and a mismatched accepted child ID. */
    bool rejects_missing_or_wrong_child_links() {
        const auto original = candidate(OrderSide::Buy, 100, revision_one);
        const OrderSubmissionReceipt rejected{.order_id = std::nullopt, .is_new = true};
        const OrderSubmissionReceipt malformed{.order_id = OrderId{}, .is_new = true};
        const auto rejected_link = TargetChildOrderLink::from_submission(
                original, OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{2}}, rejected);
        const auto malformed_link = TargetChildOrderLink::from_submission(
                original, OrderSubmissionId{.sequence = 3, .submitter = OrderSubmitterId{2}}, malformed);
        const auto wrong_order = accepted_order(100);
        const auto other_link = link(original, OrderId{2});
        const auto plan = TargetChildReplacementPlan::make(
                other_link, wrong_order, candidate(OrderSide::Buy, 20));
        return has_error(rejected_link, TargetChildReplacementError::SubmissionRejected) &&
               has_error(malformed_link, TargetChildReplacementError::SubmissionRejected) &&
               has_error(plan, TargetChildReplacementError::ChildOrderMismatch);
    }

    /** @brief Uses cancel-then-submit if a revision redirects the target to another instrument. */
    bool instrument_change_uses_sequential_cancel_then_submit() {
        const auto old_candidate = candidate(OrderSide::Buy, 100, revision_one);
        const auto other_instrument_request = test_support::must_have_value(
                OrderRequest::market(InstrumentId{32}, OrderSide::Buy, quantity(20)));
        const auto next_candidate = test_support::must_have_value(TargetOrderCandidate::make(
                other_instrument_request, profile, key, revision_two));
        const auto plan = TargetChildReplacementPlan::make(
                link(old_candidate), accepted_order(100), next_candidate);
        return plan && plan.value().action() == TargetChildReplacementAction::CancelThenSubmit &&
               plan.value().next_candidate().has_value() &&
               plan.value().next_candidate()->request().instrument_id() == InstrumentId{32};
    }

} // namespace

int main() {
    return same_side_replacement_accounts_for_prior_partial_fills() &&
                           side_change_uses_sequential_cancel_then_submit() &&
                           pending_cancel_requires_fresh_reconciliation() &&
                           terminal_child_does_not_receive_a_second_cancel() &&
                           repeated_replacement_uses_current_child_total() &&
                           rejects_unrelated_or_stale_candidates() &&
                           rejects_chain_total_overflow_without_mutating_order() &&
                           rejects_missing_or_wrong_child_links() &&
                           instrument_change_uses_sequential_cancel_then_submit()
                   ? 0
                   : 1;
}
