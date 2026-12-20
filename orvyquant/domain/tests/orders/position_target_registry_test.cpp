#include "orvyquant/domain/headers/orders/position_target_registry.hpp"

#include <cassert>
#include <bit>
#include <chrono>
#include <cstdint>
#include <optional>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    template <typename Value>
    bool has_error(const Result<Value, PositionTargetRegistryError> &result,
                   const PositionTargetRegistryError expected) noexcept {
        if (result.has_value()) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    PositionTargetKey make_key() {
        const auto owner = TargetOwner::account(AccountId{10});
        assert(owner);
        const auto key = PositionTargetKey::make(IntentProducerId{2}, owner.value(), PositionTargetId{8});
        assert(key);
        return key.value();
    }

    PositionTargetIntent make_target(const PositionTargetKey &key, const std::uint64_t revision,
                                     const PositionSide direction, const std::uint64_t quantity,
                                     const MarketTimestamp known_at, const MarketTimestamp effective_at,
                                     const std::optional<MarketTimestamp> expiry = std::nullopt) {
        const auto revision_value = IntentRevision::from_value(revision);
        assert(revision_value);
        const auto size = Quantity::from_scaled_units(quantity);
        assert(size);
        const auto target_value = PositionTarget::make(InstrumentId{42}, direction, size.value());
        assert(target_value);
        const auto times = IntentTimes::make(known_at, effective_at);
        assert(times);
        const auto target_timing = TargetIntentTiming::make(times.value(), expiry);
        assert(target_timing);
        return PositionTargetIntent{key, revision_value.value(), target_timing.value(), target_value.value()};
    }

    void exact_retries_are_noops_and_reused_revisions_conflict() {
        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto first = make_target(key, 1, PositionSide::Long, 5, MarketTimestamp{10ns}, MarketTimestamp{10ns});

        const auto accepted = registry.submit(first);
        assert(accepted && accepted.value().disposition == PositionTargetRegistryDisposition::Accepted);
        const auto retry = registry.submit(first);
        assert(retry && retry.value().disposition == PositionTargetRegistryDisposition::Duplicate);

        const auto changed = make_target(key, 1, PositionSide::Long, 6, MarketTimestamp{10ns}, MarketTimestamp{10ns});
        assert(has_error(registry.submit(changed), PositionTargetRegistryError::RevisionConflict));
        const auto active = registry.active_target(key, MarketTimestamp{10ns});
        assert(active && active->target.magnitude.scaled_units() == 5);
    }

    void newer_revisions_are_effective_at_their_own_time_and_old_retries_remain_idempotent() {
        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto first = make_target(key, 1, PositionSide::Long, 5, MarketTimestamp{10ns}, MarketTimestamp{10ns});
        const auto second = make_target(key, 2, PositionSide::Short, 8, MarketTimestamp{20ns}, MarketTimestamp{30ns});
        assert(registry.submit(first));
        assert(registry.submit(second));

        const auto before = registry.active_target(key, MarketTimestamp{29ns});
        const auto after = registry.active_target(key, MarketTimestamp{30ns});
        assert(before && before->revision.value() == 1 && before->target.direction == PositionSide::Long);
        assert(after && after->revision.value() == 2 && after->target.direction == PositionSide::Short);
        const auto old_retry = registry.submit(first);
        assert(old_retry && old_retry.value().disposition == PositionTargetRegistryDisposition::Duplicate);
        const auto changed_old = make_target(key, 1, PositionSide::Long, 6,
                                             MarketTimestamp{10ns}, MarketTimestamp{10ns});
        assert(has_error(registry.submit(changed_old), PositionTargetRegistryError::RevisionConflict));
        const auto still_current = registry.active_target(key, MarketTimestamp{30ns});
        assert(still_current && still_current->revision.value() == 2);

        PositionTargetRegistry stale_registry;
        assert(stale_registry.submit(second));
        assert(has_error(stale_registry.submit(first), PositionTargetRegistryError::StaleRevision));
        const auto unchanged = stale_registry.active_target(key, MarketTimestamp{30ns});
        assert(unchanged && unchanged->revision.value() == 2);
    }

    void cancellation_takes_effect_at_its_timestamp_and_can_be_superseded() {
        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto first = make_target(key, 1, PositionSide::Long, 4, MarketTimestamp{10ns}, MarketTimestamp{10ns});
        assert(registry.submit(first));
        const auto cancellation_revision = IntentRevision::from_value(2);
        assert(cancellation_revision);
        const PositionTargetCancellation cancellation{
                key, cancellation_revision.value(),
                IntentTimes{.known_at = MarketTimestamp{20ns}, .effective_at = MarketTimestamp{30ns}}};
        const auto canceled = registry.cancel(cancellation);
        assert(canceled && canceled.value().disposition == PositionTargetRegistryDisposition::Accepted);
        const auto cancel_retry = registry.cancel(cancellation);
        assert(cancel_retry && cancel_retry.value().disposition == PositionTargetRegistryDisposition::Duplicate);
        const PositionTargetCancellation changed_cancellation{
                key, cancellation_revision.value(),
                IntentTimes{.known_at = MarketTimestamp{20ns}, .effective_at = MarketTimestamp{31ns}}};
        assert(has_error(registry.cancel(changed_cancellation), PositionTargetRegistryError::RevisionConflict));

        assert(registry.active_target(key, MarketTimestamp{29ns}));
        assert(!registry.active_target(key, MarketTimestamp{30ns}));

        const auto restarted = make_target(key, 3, PositionSide::Long, 2, MarketTimestamp{40ns}, MarketTimestamp{40ns});
        assert(registry.submit(restarted));
        const auto active = registry.active_target(key, MarketTimestamp{40ns});
        assert(active && active->revision.value() == 3 && active->target.magnitude.scaled_units() == 2);
    }

    void expiry_is_exclusive_and_does_not_resurrect_superseded_state() {
        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto first = make_target(key, 1, PositionSide::Long, 4, MarketTimestamp{10ns},
                                       MarketTimestamp{10ns}, MarketTimestamp{30ns});
        const auto second = make_target(key, 2, PositionSide::Short, 3, MarketTimestamp{20ns},
                                        MarketTimestamp{40ns});
        assert(registry.submit(first));
        assert(registry.submit(second));
        const auto before_expiry = registry.active_target(key, MarketTimestamp{29ns});
        const auto after_expiry = registry.active_target(key, MarketTimestamp{30ns});
        assert(before_expiry && before_expiry->revision.value() == 1);
        assert(!after_expiry);
        const auto active_later = registry.active_target(key, MarketTimestamp{40ns});
        assert(active_later && active_later->revision.value() == 2);
    }

    void invalid_aggregate_inputs_and_run_end_cannot_mutate_registry_state() {
        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto invalid_target = PositionTarget{.instrument_id = InstrumentId{42},
                                                   .direction = PositionSide::Long,
                                                   .magnitude = Quantity{}};
        const auto revision = IntentRevision::from_value(1);
        assert(revision);
        const PositionTargetIntent malformed{
                key, revision.value(),
                TargetIntentTiming{.times = IntentTimes{.known_at = MarketTimestamp{20ns},
                                                        .effective_at = MarketTimestamp{10ns}},
                                   .expires_at = std::nullopt},
                invalid_target};
        assert(has_error(registry.submit(malformed), PositionTargetRegistryError::InvalidTiming));
        assert(!registry.active_target(key, MarketTimestamp{30ns}));

        const PositionTargetIntent invalid_direction_magnitude{
                key, revision.value(),
                TargetIntentTiming{.times = IntentTimes{.known_at = MarketTimestamp{10ns},
                                                        .effective_at = MarketTimestamp{10ns}},
                                   .expires_at = std::nullopt},
                invalid_target};
        assert(has_error(registry.submit(invalid_direction_magnitude),
                         PositionTargetRegistryError::InvalidTarget));
        assert(!registry.active_target(key, MarketTimestamp{30ns}));

        const auto valid = make_target(key, 1, PositionSide::Flat, 0, MarketTimestamp{10ns}, MarketTimestamp{10ns});
        assert(registry.submit(valid));
        registry.end_run();
        assert(registry.is_ended());
        assert(!registry.active_target(key, MarketTimestamp{10ns}));
        const auto later = make_target(key, 2, PositionSide::Long, 1, MarketTimestamp{20ns}, MarketTimestamp{20ns});
        assert(has_error(registry.submit(later), PositionTargetRegistryError::RunEnded));
        registry.end_run();
        assert(registry.is_ended());
    }

    void zero_revisions_are_rejected_for_targets_and_cancellations() {
        static_assert(sizeof(IntentRevision) == sizeof(std::uint64_t));
        const auto zero_revision = std::bit_cast<IntentRevision>(std::uint64_t{0});
        assert(zero_revision.value() == 0);

        PositionTargetRegistry registry;
        const auto key = make_key();
        const auto valid = make_target(key, 1, PositionSide::Long, 3,
                                       MarketTimestamp{10ns}, MarketTimestamp{10ns});
        const PositionTargetIntent zero_target{key, zero_revision, valid.timing, valid.target};
        assert(has_error(registry.submit(zero_target), PositionTargetRegistryError::InvalidRevision));

        const PositionTargetCancellation zero_cancellation{
                key, zero_revision,
                IntentTimes{.known_at = MarketTimestamp{10ns}, .effective_at = MarketTimestamp{10ns}}};
        assert(has_error(registry.cancel(zero_cancellation), PositionTargetRegistryError::InvalidRevision));
        assert(!registry.active_target(key, MarketTimestamp{10ns}));

        const auto accepted = registry.submit(valid);
        assert(accepted && accepted.value().disposition == PositionTargetRegistryDisposition::Accepted);
        const auto active = registry.active_target(key, MarketTimestamp{10ns});
        assert(active && active->revision.value() == 1);
    }

} // namespace

int main() {
    try {
        exact_retries_are_noops_and_reused_revisions_conflict();
        newer_revisions_are_effective_at_their_own_time_and_old_retries_remain_idempotent();
        cancellation_takes_effect_at_its_timestamp_and_can_be_superseded();
        expiry_is_exclusive_and_does_not_resurrect_superseded_state();
        invalid_aggregate_inputs_and_run_end_cannot_mutate_registry_state();
        zero_revisions_are_rejected_for_targets_and_cancellations();
    } catch (...) {
        return 1;
    }
}
