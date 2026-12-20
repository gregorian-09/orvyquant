#include "orvyquant/domain/headers/orders/order_intent.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    template <typename Value>
    bool has_error(const Result<Value, IntentValidationError> &result,
                   const IntentValidationError expected) noexcept {
        if (result.has_value()) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    void target_identity_is_scoped_by_producer_and_owner() {
        const auto account = TargetOwner::account(AccountId{7});
        const auto portfolio = TargetOwner::portfolio(PortfolioId{7});
        assert(account && portfolio);
        assert(account.value().kind() == TargetOwnerKind::Account);
        assert(portfolio.value().kind() == TargetOwnerKind::Portfolio);

        const auto first = PositionTargetKey::make(IntentProducerId{3}, account.value(), PositionTargetId{9});
        const auto same = PositionTargetKey::make(IntentProducerId{3}, account.value(), PositionTargetId{9});
        const auto other_owner = PositionTargetKey::make(IntentProducerId{3}, portfolio.value(), PositionTargetId{9});
        const auto other_producer = PositionTargetKey::make(IntentProducerId{4}, account.value(), PositionTargetId{9});
        assert(first && same && other_owner && other_producer);
        assert(first.value() == same.value());
        assert(first.value() != other_owner.value());
        assert(first.value() != other_producer.value());
        assert(has_error(TargetOwner::account(AccountId{}), IntentValidationError::InvalidOwnerId));
        assert(has_error(TargetOwner::portfolio(PortfolioId{}), IntentValidationError::InvalidOwnerId));
        assert(has_error(PositionTargetKey::make(IntentProducerId{}, account.value(), PositionTargetId{9}),
                         IntentValidationError::InvalidProducerId));
        assert(has_error(PositionTargetKey::make(IntentProducerId{3}, account.value(), PositionTargetId{}),
                         IntentValidationError::InvalidTargetId));
        assert(has_error(PortfolioTargetSetKey::make(IntentProducerId{3}, portfolio.value(), PortfolioTargetSetId{}),
                         IntentValidationError::InvalidTargetId));
    }

    void revisions_are_positive_and_orderable() {
        const auto first = IntentRevision::from_value(1);
        const auto later = IntentRevision::from_value(2);
        const auto maximum = IntentRevision::from_value(std::numeric_limits<std::uint64_t>::max());
        assert(first && later && maximum);
        assert(first.value() < later.value());
        assert(later.value() < maximum.value());
        assert(maximum.value() == IntentRevision::from_value(std::numeric_limits<std::uint64_t>::max()).value());
        assert(has_error(IntentRevision::from_value(0), IntentValidationError::InvalidRevision));
    }

    void intent_timing_rejects_retroactive_and_empty_intervals() {
        const MarketTimestamp known{100ns};
        const MarketTimestamp effective{200ns};
        const auto valid_times = IntentTimes::make(known, effective);
        const auto no_expiry = TargetIntentTiming::make(valid_times.value());
        const auto valid = TargetIntentTiming::make(valid_times.value(), MarketTimestamp{300ns});
        assert(valid_times && valid && no_expiry);
        assert(valid.value().times.known_at == known);
        assert(valid.value().times.effective_at == effective);
        assert(valid.value().expires_at == MarketTimestamp{300ns});
        const MarketTimestamp retroactive_known{200ns};
        const MarketTimestamp retroactive_effective{100ns};
        assert(has_error(IntentTimes::make(retroactive_known, retroactive_effective),
                         IntentValidationError::InvalidTiming));
        const IntentTimes unchecked_times{.known_at = retroactive_known,
                                          .effective_at = retroactive_effective};
        assert(has_error(TargetIntentTiming::make(unchecked_times), IntentValidationError::InvalidTiming));
        assert(has_error(TargetIntentTiming::make(unchecked_times, MarketTimestamp{300ns}),
                         IntentValidationError::InvalidTiming));
        assert(has_error(TargetIntentTiming::make(valid_times.value(), effective),
                         IntentValidationError::InvalidTiming));
        assert(has_error(TargetIntentTiming::make(valid_times.value(), known),
                         IntentValidationError::InvalidTiming));
    }

    void position_target_validates_direction_and_magnitude() {
        const auto flat = PositionTarget::make(InstrumentId{17}, PositionSide::Flat, Quantity{});
        const auto long_size = Quantity::from_scaled_units(25);
        const auto short_size = Quantity::from_scaled_units(1);
        const auto nonzero_size = Quantity::from_scaled_units(1);
        assert(long_size && short_size && nonzero_size);
        const auto long_target = PositionTarget::make(InstrumentId{17}, PositionSide::Long, long_size.value());
        const auto short_target = PositionTarget::make(InstrumentId{17}, PositionSide::Short, short_size.value());
        assert(flat && long_target && short_target);
        assert(flat.value().direction == PositionSide::Flat);
        assert(flat.value().magnitude.scaled_units() == 0);
        assert(long_target.value().magnitude.scaled_units() == 25);
        assert(short_target && short_target.value().direction == PositionSide::Short);
        assert(has_error(PositionTarget::make(InstrumentId{17}, PositionSide::Flat, nonzero_size.value()),
                         IntentValidationError::InvalidTarget));
        assert(has_error(PositionTarget::make(InstrumentId{17}, PositionSide::Long, Quantity{}),
                         IntentValidationError::InvalidTarget));

        const auto largest = Quantity::from_scaled_units(std::numeric_limits<std::uint64_t>::max());
        assert(largest);
        assert(PositionTarget::make(InstrumentId{17}, PositionSide::Long, largest.value()));
    }

    void direct_order_envelope_keeps_retry_identity_without_assigning_order_id() {
        const auto size = Quantity::from_scaled_units(4);
        assert(size);
        const auto request = OrderRequest::market(InstrumentId{12}, OrderSide::Buy, size.value());
        const auto timing = IntentTimes::make(MarketTimestamp{10ns}, MarketTimestamp{10ns});
        assert(request && timing);

        const DirectOrderIntent intent{.submission_id = {.sequence = 5, .submitter = OrderSubmitterId{2}},
                                       .timing = timing.value(),
                                       .request = request.value()};
        assert((intent.submission_id == OrderSubmissionId{5, OrderSubmitterId{2}}));
        assert(intent.request.instrument_id() == InstrumentId{12});
        assert(intent.request.quantity().scaled_units() == 4);
        assert(intent.timing.effective_at == intent.timing.known_at);
    }

} // namespace

int main() {
    try {
        target_identity_is_scoped_by_producer_and_owner();
        revisions_are_positive_and_orderable();
        intent_timing_rejects_retroactive_and_empty_intervals();
        position_target_validates_direction_and_magnitude();
        direct_order_envelope_keeps_retry_identity_without_assigning_order_id();
    } catch (...) {
        return 1;
    }
}
