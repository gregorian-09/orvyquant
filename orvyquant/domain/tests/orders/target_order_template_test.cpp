#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/orders/target_order_template.hpp"
#include "orvyquant/domain/headers/orders/target_rebalance_policy.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <cstdint>
#include <limits>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    template <typename Value>
    bool has_error(const Result<Value, TargetOrderTemplateError> &result,
                   const TargetOrderTemplateError expected) noexcept {
        if (result) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    constexpr InstrumentId instrument{23};
    constexpr auto one = test_support::must_have_value(Quantity::from_scaled_units(1));
    constexpr auto desired = test_support::must_have_value(
            PositionTarget::make(instrument, PositionSide::Long, one));
    constexpr TargetOrderDelta buy_one{.quantity = one, .side = OrderSide::Buy};
    constexpr auto profile = test_support::must_have_value(ExecutionProfileId::from_value(7));
    constexpr auto owner = test_support::must_have_value(TargetOwner::account(AccountId{1}));
    constexpr auto key = test_support::must_have_value(
            PositionTargetKey::make(IntentProducerId{2}, owner, PositionTargetId{3}));
    constexpr auto revision = test_support::must_have_value(IntentRevision::from_value(1));
    constexpr auto timing = test_support::must_have_value(TargetIntentTiming::make(
            IntentTimes{.known_at = MarketTimestamp{}, .effective_at = MarketTimestamp{}}));
    constexpr PositionTargetIntent intent{key, revision, timing, desired};

    struct LimitTemplate {
        ExecutionProfileId selected_profile;
        Price limit_price;

        [[nodiscard]] constexpr Result<TargetOrderCandidate, TargetOrderTemplateError> create(
                const PositionTargetIntent &target_intent, const TargetOrderDelta &delta) const noexcept {
            const auto request = OrderRequest::limit(
                    target_intent.target.instrument_id, delta.side, delta.quantity,
                    limit_price, OrderValidity::day());
            if (!request) {
                return Result<TargetOrderCandidate, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidDelta);
            }
            return TargetOrderCandidate::make(
                    *request, selected_profile, target_intent.key, target_intent.revision);
        }
    };

    struct WrongSideTemplate {
        [[nodiscard]] static constexpr Result<TargetOrderCandidate, TargetOrderTemplateError> create(
                const PositionTargetIntent &target_intent, const TargetOrderDelta &delta) noexcept {
            const auto request = OrderRequest::market(
                    target_intent.target.instrument_id, OrderSide::Sell, delta.quantity);
            if (!request) {
                return Result<TargetOrderCandidate, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidDelta);
            }
            return TargetOrderCandidate::make(
                    *request, profile, target_intent.key, target_intent.revision);
        }
    };

    static_assert(TargetOrderTemplatePolicy<MarketTargetOrderTemplate>);
    static_assert(TargetOrderTemplatePolicy<LimitTemplate>);
    static_assert(TargetOrderTemplatePolicy<WrongSideTemplate>);
    static_assert(TargetRebalancePolicy<OnTargetRevisionRebalance>);

    /** @brief Builds a market candidate with the selected profile and validity. */
    bool market_template_preserves_delta_and_profile() {
        constexpr auto template_result = MarketTargetOrderTemplate::make(OrderValidity::good_till_canceled(), profile);
        if constexpr (!template_result) {
            return false;
        }
        const auto candidate = create_target_order_candidate(template_result.value(), intent, buy_one);
        if (!candidate) {
            return false;
        }
        const auto &request = candidate.value().request();
        return request.type() == OrderType::Market && request.instrument_id() == instrument &&
               request.side() == OrderSide::Buy && request.quantity() == one &&
               request.time_in_force() == TimeInForce::GoodTillCanceled &&
               candidate.value().execution_profile() == profile &&
               candidate.value().target_key() == key && candidate.value().revision() == revision &&
               validate_target_order_candidate(intent, buy_one, candidate.value());
    }

    /** @brief Confirms custom order types use the same candidate consistency check. */
    bool custom_limit_template_is_supported() {
        const auto price = test_support::must_have_value(Price::from_scaled_units(101));
        const LimitTemplate policy{.selected_profile = profile, .limit_price = price};
        const auto candidate = create_target_order_candidate(policy, intent, buy_one);
        return candidate && candidate.value().request().type() == OrderType::Limit &&
               candidate.value().request().validity() == OrderValidity::day() &&
               validate_target_order_candidate(intent, buy_one, candidate.value());
    }

    /** @brief Rejects profile zero, malformed targets, and zero deltas. */
    bool rejects_invalid_template_inputs() {
        const auto invalid_profile = ExecutionProfileId::from_value(0);
        const auto invalid_template = MarketTargetOrderTemplate::make(
                OrderValidity::good_till_canceled(), ExecutionProfileId{});
        const auto invalid_target = PositionTarget{
                .instrument_id = instrument, .direction = PositionSide::Flat, .magnitude = one};
        const PositionTargetIntent malformed_intent{key, revision, timing, invalid_target};
        const auto template_result = MarketTargetOrderTemplate::make(
                OrderValidity::good_till_canceled(), profile);
        const TargetOrderDelta zero_delta{.quantity = Quantity{}, .side = OrderSide::Buy};
        if (invalid_profile || invalid_template || !template_result) {
            return false;
        }
        return !template_result.value().create(malformed_intent, buy_one) &&
               !template_result.value().create(intent, zero_delta);
    }

    /** @brief Accepts only candidate requests matching the reconciled delta. */
    bool detects_custom_candidate_mismatch() {
        const auto request = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Sell, one, OrderValidity::immediate_or_cancel()));
        const auto policy_candidate = TargetOrderCandidate::make(request, profile, key, revision);
        if (!policy_candidate) {
            return false;
        }
        const auto candidate = validate_target_order_candidate(intent, buy_one, policy_candidate.value());
        const auto invalid_profile = TargetOrderCandidate::make(request, ExecutionProfileId{}, key, revision);
        const auto wrong_side = create_target_order_candidate(WrongSideTemplate{}, intent, buy_one);
        return has_error(candidate, TargetOrderTemplateError::CandidateMismatch) && !invalid_profile &&
               has_error(wrong_side, TargetOrderTemplateError::CandidateMismatch);
    }

    /** @brief Evaluates new revisions by default and leaves repeat triggers opt-in. */
    bool rebalance_trigger_is_explicit() {
        const TargetRebalanceEvent new_revision{
                MarketTimestamp{}, key, revision, TargetRebalanceCause::TargetRevision};
        const TargetRebalanceEvent fill{
                MarketTimestamp{}, key, revision, TargetRebalanceCause::FillCommitted};
        return OnTargetRevisionRebalance::should_reconcile(new_revision) &&
               !OnTargetRevisionRebalance::should_reconcile(fill);
    }

} // namespace

int main() {
    return market_template_preserves_delta_and_profile() && custom_limit_template_is_supported() &&
                           rejects_invalid_template_inputs() && detects_custom_candidate_mismatch() &&
                           rebalance_trigger_is_explicit()
                   ? 0
                   : 1;
}
