#ifndef ORVYQUANT_ENGINE_INSTRUMENT_LIFECYCLE_REPLAY_HPP
#define ORVYQUANT_ENGINE_INSTRUMENT_LIFECYCLE_REPLAY_HPP

#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"

#include <algorithm>
#include <functional>
#include <ranges>
#include <utility>

namespace orvyquant {

    /**
     * @brief Delivers a lifecycle announcement and schedules or applies its effective transition.
     * @tparam Context Scheduler context exposing `schedule(const ReplayEvent&)`.
     * @tparam Observer Strategy-visible callback for the source announcement.
     * @param replay_event Compact announcement or effective replay event.
     * @param events Sidecar store containing immutable event payloads.
     * @param terms Versioned terms catalog queried point-in-time.
     * @param model Selected family or user lifecycle model.
     * @param ledger Portfolio accounting state.
     * @param orders Working-order registry.
     * @param context Run scheduler context used for a future effective transition.
     * @param observe Called once at `known_at`, before applying an event already effective.
     * @return Success or a store, terms, lifecycle, or scheduling error.
     * @throws std::bad_alloc If event or replay scheduling needs storage.
     *
     * A late-known event applies at its knowledge time while retaining its
     * original effective time in the audit record. An early announcement is
     * visible immediately and its accounting effect is queued for effective time.
     */
    template <InstrumentLifecycleModel Model, typename Context, typename Observer>
        requires std::invocable<Observer &, const InstrumentLifecycleEvent &> &&
                 requires(Context &context, const ReplayEvent &event) {
                     { context.schedule(event) } -> std::same_as<Result<void, ReplayScheduleError>>;
                 }
    [[nodiscard]] Result<void, LifecycleReplayError> dispatch_instrument_lifecycle(
            const LifecycleReplayEvent &replay_event, InstrumentLifecycleEventStore &events,
            const InstrumentTermsCatalog &terms, Model &model, PortfolioLedger &ledger,
            OrderSubmissions &orders, Context &context,
            Observer &&observe) { // NOLINT(cppcoreguidelines-missing-std-forward): observer is borrowed and may be invoked for multiple revisions.
        using Outcome = Result<void, LifecycleReplayError>;
        const auto *event = events.find(replay_event.handle);
        if (!event) {
            return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::UnknownHandle});
        }
        if (event->envelope.action == LifecycleRevisionAction::Original) {
            if (event->envelope.supersedes) {
                return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::SupersedesMismatch});
            }
        } else {
            if (!event->envelope.supersedes) {
                return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::MissingSupersededRevision});
            }
            const auto superseded_handle = events.handle_for(*event->envelope.supersedes);
            const auto *superseded = superseded_handle ? events.find(*superseded_handle) : nullptr;
            if (!superseded) {
                return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::UnknownSupersededRevision});
            }
            const auto &prior_key = superseded->envelope.key;
            const auto &current_key = event->envelope.key;
            if (prior_key.source_namespace != current_key.source_namespace ||
                prior_key.source != current_key.source || prior_key.event_id != current_key.event_id ||
                prior_key.revision >= current_key.revision) {
                return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::SupersedesMismatch});
            }
        }
        const auto expected_effective = std::max(event->envelope.known_at, event->envelope.effective_at);
        if ((replay_event.phase == LifecycleReplayPhase::Announcement &&
             replay_event.available_at != event->envelope.known_at) ||
            (replay_event.phase == LifecycleReplayPhase::Effective &&
             replay_event.available_at != expected_effective)) {
            return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::InvalidReplayTime});
        }

        if (replay_event.phase == LifecycleReplayPhase::Announcement) {
            if (events.claim_announcement(replay_event.handle)) {
                std::invoke(observe, *event);
            }
            if (expected_effective > replay_event.available_at) {
                if (events.effective_is_queued(replay_event.handle)) {
                    return Outcome::success();
                }
                const auto followup = events.effective(replay_event.handle);
                if (!followup) {
                    return Outcome::failure(LifecycleReplayError{followup.error()});
                }
                const auto payload = ReplayPayload{followup.value()};
                const auto queued = ReplayEvent::from_payload(payload, followup.value().available_at);
                if (!queued) {
                    return Outcome::failure(LifecycleReplayError{LifecycleEventStoreError::InvalidReplayTime});
                }
                if (const auto scheduled = context.schedule(*queued); !scheduled) {
                    return Outcome::failure(LifecycleReplayError{scheduled.error()});
                }
                events.mark_effective_queued(replay_event.handle);
                return Outcome::success();
            }
        }

        if (std::ranges::find(event->envelope.affected_instruments,
                              event->envelope.terms_instrument_id) ==
            event->envelope.affected_instruments.end()) {
            return Outcome::failure(LifecycleReplayError{LifecycleApplyError{
                    LifecycleDiagnostic{.event = event->envelope.key, .instrument_id = std::nullopt, .issue = LifecyclePreparationIssue::UnsupportedPayload}}});
        }
        const auto instrument = event->envelope.terms_instrument_id;
        const auto revision = terms.find(instrument, replay_event.available_at,
                                         event->envelope.effective_at);
        if (!revision) {
            return Outcome::failure(LifecycleReplayError{revision.error()});
        }
        const auto applied = apply_instrument_lifecycle(model, *event, *revision.value(),
                                                        replay_event.available_at, ledger, orders, &terms);
        if (!applied) {
            return Outcome::failure(LifecycleReplayError{std::move(applied).error()});
        }
        return Outcome::success();
    }

} // namespace orvyquant

#endif
