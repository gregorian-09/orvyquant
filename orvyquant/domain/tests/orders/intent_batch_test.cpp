#include "orvyquant/domain/headers/orders/intent_batch.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>
#include <variant>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    constexpr auto owner = test_support::must_have_value(TargetOwner::portfolio(PortfolioId{7}));
    constexpr auto target_key = test_support::must_have_value(
            PositionTargetKey::make(IntentProducerId{2}, owner, PositionTargetId{11}));
    constexpr auto set_key = test_support::must_have_value(
            PortfolioTargetSetKey::make(IntentProducerId{3}, owner, PortfolioTargetSetId{12}));
    constexpr auto revision = test_support::must_have_value(IntentRevision::from_value(1));
    constexpr auto timing = test_support::must_have_value(TargetIntentTiming::make(
            IntentTimes{.known_at = MarketTimestamp{std::chrono::nanoseconds{10}},
                        .effective_at = MarketTimestamp{std::chrono::nanoseconds{20}}}));

    Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    PositionTargetIntent position_intent(const std::uint64_t units) {
        const auto target = test_support::must_have_value(
                PositionTarget::make(InstrumentId{42}, PositionSide::Long, quantity(units)));
        return PositionTargetIntent{target_key, revision, timing, target};
    }

    DirectOrderIntent direct_intent(const OrderSubmissionId identity, const std::uint64_t units) {
        const auto request = test_support::must_have_value(OrderRequest::market(
                InstrumentId{42}, OrderSide::Buy, quantity(units)));
        return DirectOrderIntent{
                .submission_id = identity,
                .timing = timing.times,
                .request = request,
        };
    }

    PortfolioTargetSet portfolio_target_set(const std::uint64_t weight_numerator) {
        const auto weight = test_support::must_have_value(PortfolioWeight::make(
                PortfolioWeightRatio{.numerator = static_cast<std::int64_t>(weight_numerator),
                                     .denominator = 10}));
        return test_support::must_have_value(PortfolioTargetSet::make(
                set_key, revision, timing,
                {InstrumentPortfolioTarget{.instrument_id = InstrumentId{42}, .amount = weight}}));
    }

    bool matches_portfolio_target_set(const PortfolioTargetSet &actual,
                                      const PortfolioTargetSet &expected) noexcept {
        if (actual.key() != expected.key() || actual.revision() != expected.revision() ||
            actual.timing() != expected.timing() || actual.components().size() != 1) {
            return false;
        }
        const auto *actual_target = std::get_if<InstrumentPortfolioTarget>(&actual.components().front());
        const auto *expected_target = std::get_if<InstrumentPortfolioTarget>(&expected.components().front());
        if (actual_target == nullptr || expected_target == nullptr ||
            actual_target->instrument_id != expected_target->instrument_id) {
            return false;
        }
        const auto *actual_weight = std::get_if<PortfolioWeight>(&actual_target->amount);
        const auto *expected_weight = std::get_if<PortfolioWeight>(&expected_target->amount);
        return actual_weight != nullptr && expected_weight != nullptr && *actual_weight == *expected_weight;
    }

    /** @brief Keeps callback emission order and exact retries at their original index. */
    bool preserves_first_emission_order_for_exact_retries() {
        IntentBatch batch;
        const auto direct = direct_intent(OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{5}}, 4);
        const auto target = position_intent(10);
        const auto portfolio = portfolio_target_set(6);
        const auto first_direct = batch.add(direct);
        const auto first_target = batch.add(target);
        const auto first_portfolio = batch.add(portfolio);
        const auto retried_direct = batch.add(direct);
        const auto retried_target = batch.add(target);
        const auto retried_portfolio = batch.add(portfolio);

        return first_direct && first_direct.value().index == 0 &&
               first_direct.value().disposition == IntentBatchDisposition::Added &&
               first_target && first_target.value().index == 1 &&
               first_portfolio && first_portfolio.value().index == 2 &&
               retried_direct && retried_direct.value().index == 0 &&
               retried_direct.value().disposition == IntentBatchDisposition::Duplicate &&
               retried_target && retried_target.value().index == 1 &&
               retried_target.value().disposition == IntentBatchDisposition::Duplicate &&
               retried_portfolio && retried_portfolio.value().index == 2 &&
               retried_portfolio.value().disposition == IntentBatchDisposition::Duplicate &&
               batch.size() == 3 && std::holds_alternative<DirectOrderIntent>(batch.entries().at(0)) &&
               std::holds_alternative<PositionTargetIntent>(batch.entries().at(1)) &&
               std::holds_alternative<PortfolioTargetSet>(batch.entries().at(2));
    }

    /** @brief Rejects changed payloads under reused identities without altering prior entries. */
    bool rejects_conflicts_without_mutating_the_batch() {
        IntentBatch direct_batch;
        const auto original_direct = direct_intent(OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{5}}, 4);
        if (!direct_batch.add(original_direct)) {
            return false;
        }
        const auto direct_conflict = direct_batch.add(direct_intent(
                OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{5}}, 5));

        IntentBatch position_batch;
        const auto original_target = position_intent(10);
        if (!position_batch.add(original_target)) {
            return false;
        }
        const auto target_conflict = position_batch.add(position_intent(11));

        IntentBatch portfolio_batch;
        const auto original_portfolio = portfolio_target_set(6);
        if (!portfolio_batch.add(original_portfolio)) {
            return false;
        }
        const auto portfolio_conflict = portfolio_batch.add(portfolio_target_set(7));

        return !direct_conflict && direct_conflict.error() == IntentBatchError::ConflictingIdentity &&
               direct_batch.size() == 1 &&
               std::get_if<DirectOrderIntent>(&direct_batch.entries().front()) != nullptr &&
               *std::get_if<DirectOrderIntent>(&direct_batch.entries().front()) == original_direct &&
               !target_conflict && target_conflict.error() == IntentBatchError::ConflictingIdentity &&
               position_batch.size() == 1 &&
               std::get_if<PositionTargetIntent>(&position_batch.entries().front()) != nullptr &&
               *std::get_if<PositionTargetIntent>(&position_batch.entries().front()) == original_target &&
               !portfolio_conflict && portfolio_conflict.error() == IntentBatchError::ConflictingIdentity &&
               portfolio_batch.size() == 1 &&
               std::get_if<PortfolioTargetSet>(&portfolio_batch.entries().front()) != nullptr &&
               matches_portfolio_target_set(*std::get_if<PortfolioTargetSet>(&portfolio_batch.entries().front()),
                                            original_portfolio);
    }

    /** @brief Preserves distinct submission IDs and target revisions as separate ordered intents. */
    bool accepts_distinct_identity_and_revision() {
        IntentBatch batch;
        const auto first = batch.add(direct_intent(
                OrderSubmissionId{.sequence = 3, .submitter = OrderSubmitterId{5}}, 4));
        const auto second = batch.add(direct_intent(
                OrderSubmissionId{.sequence = 4, .submitter = OrderSubmitterId{5}}, 4));
        const auto target = batch.add(position_intent(10));
        const auto next_revision = test_support::must_have_value(IntentRevision::from_value(2));
        const auto next_target = PositionTargetIntent{
                target_key,
                next_revision,
                timing,
                test_support::must_have_value(
                        PositionTarget::make(InstrumentId{42}, PositionSide::Long, quantity(10))),
        };
        const auto revised = batch.add(next_target);
        return first && second && target && revised && batch.size() == 4 &&
               revised.value().disposition == IntentBatchDisposition::Added &&
               revised.value().index == 3;
    }

    /** @brief Clears collected values between callback cycles and restarts stable indexing. */
    bool clears_for_a_new_callback_cycle() {
        IntentBatch batch;
        const auto identity = OrderSubmissionId{.sequence = 5, .submitter = OrderSubmitterId{5}};
        if (!batch.add(direct_intent(identity, 2))) {
            return false;
        }
        batch.clear();
        const auto next_callback = batch.add(direct_intent(identity, 2));
        return batch.size() == 1 && next_callback && next_callback.value().index == 0 &&
               next_callback.value().disposition == IntentBatchDisposition::Added;
    }

    /** @brief Retains a position target's stream identity and timing for reconciliation. */
    bool normalizes_position_target_identity() {
        const auto normalized = normalize_position_target(position_intent(10));
        const PositionTargetIntent malformed{
                target_key,
                revision,
                timing,
                PositionTarget{.instrument_id = InstrumentId{42},
                               .direction = PositionSide::Flat,
                               .magnitude = quantity(2)},
        };
        const auto rejected = normalize_position_target(malformed);
        return normalized && std::get_if<PositionTargetKey>(&normalized.value().source) != nullptr &&
               *std::get_if<PositionTargetKey>(&normalized.value().source) == target_key &&
               normalized.value().revision == revision && normalized.value().timing == timing &&
               normalized.value().target.instrument_id == InstrumentId{42} && !rejected &&
               rejected.error() == IntentValidationError::InvalidTarget;
    }

    /** @brief Orders allocated quantity targets by source component, not policy output order. */
    bool normalizes_portfolio_allocation_in_source_order() {
        constexpr InstrumentId instrument_a{51};
        constexpr InstrumentId instrument_b{52};
        constexpr CurrencyId usd{840};
        const auto weight = test_support::must_have_value(PortfolioWeight::make(
                PortfolioWeightRatio{.numerator = 1, .denominator = 2}));
        const auto cash = test_support::must_have_value(Money::from_scaled_units(usd, 500, 2));
        const auto set = test_support::must_have_value(PortfolioTargetSet::make(
                set_key, revision, timing,
                {InstrumentPortfolioTarget{.instrument_id = instrument_b, .amount = weight},
                 CashPortfolioTarget{.currency_id = usd, .amount = cash},
                 InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight}}));
        const auto position_a = test_support::must_have_value(PositionTarget::make(
                instrument_a, PositionSide::Long, quantity(3)));
        const auto position_b = test_support::must_have_value(PositionTarget::make(
                instrument_b, PositionSide::Short, quantity(4)));
        const PortfolioAllocationResult allocation{
                .source_key = set_key,
                .source_revision = revision,
                .positions = {position_a, position_b},
                .cash_targets = {PortfolioCashAllocation{.currency_id = usd,
                                                         .target_amount = cash}},
        };
        const auto normalized = normalize_portfolio_allocation(set, allocation);
        if (!normalized || normalized.value().positions.size() != 2 ||
            normalized.value().cash_targets.size() != 1) {
            return false;
        }
        auto conflicting_allocation = allocation;
        conflicting_allocation.source_revision = test_support::must_have_value(IntentRevision::from_value(2));
        const auto rejected = normalize_portfolio_allocation(set, conflicting_allocation);
        const auto &targets = normalized.value().positions;
        const auto *first_source = std::get_if<PortfolioTargetSetKey>(&targets.front().source);
        const auto *second_source = std::get_if<PortfolioTargetSetKey>(&targets.back().source);
        return normalized.value().source_key == set_key && normalized.value().revision == revision &&
               normalized.value().timing == timing && first_source != nullptr && second_source != nullptr &&
               *first_source == set_key && *second_source == set_key &&
               targets.front().target.instrument_id == instrument_b &&
               targets.front().target.direction == PositionSide::Short &&
               targets.back().target.instrument_id == instrument_a &&
               normalized.value().cash_targets.front().currency_id == usd && !rejected &&
               rejected.error() == PortfolioAllocationError::MismatchedAllocation;
    }

} // namespace

int main() {
    try {
        return preserves_first_emission_order_for_exact_retries() &&
                               rejects_conflicts_without_mutating_the_batch() &&
                               accepts_distinct_identity_and_revision() &&
                               clears_for_a_new_callback_cycle() &&
                               normalizes_position_target_identity() &&
                               normalizes_portfolio_allocation_in_source_order()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
