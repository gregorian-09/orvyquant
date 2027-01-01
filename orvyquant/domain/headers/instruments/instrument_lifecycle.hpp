#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_LIFECYCLE_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_LIFECYCLE_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/common/rounding.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Stable identity of one source-provided lifecycle event revision.
    struct LifecycleEventKey {
        std::string source_namespace; ///< Namespace in which the source event ID is unique.
        std::string source;           ///< Adapter or vendor that supplied the event.
        std::string event_id;         ///< Source-scoped event identity, independent of revision.
        std::uint64_t revision;       ///< Payload revision for this identity.
        friend auto operator<=>(const LifecycleEventKey &, const LifecycleEventKey &) = default;
    };

    /// Revision action supplied by an adapter.
    enum class LifecycleRevisionAction : std::uint8_t { Original,
                                                        Correction,
                                                        Cancellation,
                                                        Superseding };

    /// Common point-in-time and provenance envelope for a family event.
    struct LifecycleEventEnvelope {
        LifecycleEventKey key;                          ///< Source-scoped identity and revision.
        InstrumentId terms_instrument_id;               ///< Instrument whose family terms select this event's model.
        LifecycleRevisionAction action;                 ///< Original, correcting, cancelling, or superseding revision.
        std::vector<InstrumentId> affected_instruments; ///< Every instrument whose state can change.
        MarketTimestamp known_at;                       ///< Earliest time this event may be visible in replay.
        MarketTimestamp effective_at;                   ///< Economic or operational effective time.
        std::optional<LifecycleEventKey> supersedes;    ///< Explicit prior event revision changed by this one.
        friend bool operator==(const LifecycleEventEnvelope &, const LifecycleEventEnvelope &) = default;
    };

    /// Exact policy for rounding a calculated fractional monetary posting.
    using LifecycleRounding = RoundingMode;

    /// Signed quantity snapshot with its adapter-supplied decimal convention.
    struct LifecycleSignedQuantity {
        std::uint64_t scaled_units;  ///< Magnitude in units of the declared decimal scale.
        std::uint8_t decimal_places; ///< Scale used by the magnitude.
        bool negative;               ///< True for a short/debit quantity; zero must be nonnegative.
        friend constexpr bool operator==(LifecycleSignedQuantity, LifecycleSignedQuantity) noexcept = default;
    };

    /// Stock split ratio. Numerator and denominator are positive exact integers.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): cash-in-lieu rounding is required when a residual is settled.
    struct StockSplitEvent {
        std::uint64_t new_units_numerator{};                    ///< New units per old unit, numerator.
        std::uint64_t old_units_denominator{};                  ///< New units per old unit, denominator.
        std::optional<Money> cash_in_lieu_price_per_whole_unit; ///< Per-unit cash price if a residual is unrepresentable.
        LifecycleRounding cash_in_lieu_rounding;                ///< Explicit monetary rounding policy.
        friend constexpr bool operator==(const StockSplitEvent &, const StockSplitEvent &) noexcept = default;
    };

    /// Source-supplied position snapshot and per-unit amount for a distribution entitlement.
    struct CashDistributionEntitlementEvent {
        LifecycleSignedQuantity eligible_position; ///< Supplied eligible balance at the declared entitlement cutoff.
        Money amount_per_whole_unit;               ///< Signed amount for one whole adapter-normalized unit.
        std::uint8_t quantity_decimal_places;      ///< Scale of `eligible_position` and one whole unit.
        MarketTimestamp ex_at;                     ///< Supplied ex-date instant; not used to infer eligibility.
        MarketTimestamp record_at;                 ///< Supplied record-date instant; not used to infer eligibility.
        MarketTimestamp payable_at;                ///< Time when a separate payment event may settle the receivable.
        LifecycleRounding rounding;                ///< Currency rounding chosen by the event source or adapter.
        friend constexpr bool operator==(const CashDistributionEntitlementEvent &,
                                         const CashDistributionEntitlementEvent &) noexcept = default;
    };

    /// Clears a receivable created by one exact entitlement revision.
    struct CashDistributionPaymentEvent {
        LifecycleEventKey entitlement; ///< Entitlement event revision paid by this event.
        friend bool operator==(const CashDistributionPaymentEvent &, const CashDistributionPaymentEvent &) = default;
    };

    /// Official futures settlement input; any variation amount is model-calculated or explicitly supplied.
    struct FuturesSettlementEvent {
        Price official_settlement;                    ///< Source-published settlement price, never a bar or last-trade substitute.
        bool final_settlement;                        ///< Final cash settlement closes a cash-settled contract position.
        std::optional<Money> authoritative_variation; ///< Optional source-calculated variation for adapter products.
        friend constexpr bool operator==(const FuturesSettlementEvent &, const FuturesSettlementEvent &) noexcept = default;
    };

    /// Reports the configured first-position, notice, or delivery cutoff for a physical contract.
    struct PhysicalDeliveryCutoffEvent {
        MarketTimestamp cutoff_at; ///< Contract-specific cutoff time.
        friend constexpr bool operator==(PhysicalDeliveryCutoffEvent, PhysicalDeliveryCutoffEvent) noexcept = default;
    };

    /// One signed asset movement due at a later lifecycle settlement.
    struct LifecycleAssetLeg {
        InstrumentId instrument_id;       ///< Asset position affected when the obligation settles.
        LifecycleSignedQuantity quantity; ///< Signed change in adapter-normalized asset units.
        friend constexpr bool operator==(LifecycleAssetLeg, LifecycleAssetLeg) noexcept = default;
    };

    /// One signed cash movement due at a later lifecycle settlement.
    struct LifecycleCashLeg {
        Money amount; ///< Positive credits and negative debits the named currency balance.
        friend constexpr bool operator==(LifecycleCashLeg, LifecycleCashLeg) noexcept = default;
    };

    /// Asset and cash legs retained separately from current positions and spendable cash.
    using LifecycleSettlementLeg = std::variant<LifecycleAssetLeg, LifecycleCashLeg>;

    /// Explicit exercise of a long option position.
    struct OptionExerciseEvent {
        Quantity contracts;                           ///< Long contracts to exercise, in the option's configured unit.
        MarketTimestamp settlement_at;                ///< Supplied delivery or cash-settlement date.
        std::vector<LifecycleSettlementLeg> due_legs; ///< Prepared from full deliverable terms by the selected family model.
        friend bool operator==(const OptionExerciseEvent &, const OptionExerciseEvent &) = default;
    };

    /// Explicit assignment notice for a short option position.
    struct OptionAssignmentEvent {
        Quantity contracts;                           ///< Short contracts assigned, in the option's configured unit.
        MarketTimestamp settlement_at;                ///< Supplied delivery or cash-settlement date.
        std::vector<LifecycleSettlementLeg> due_legs; ///< Supplied or model-derived delivery and cash legs.
        friend bool operator==(const OptionAssignmentEvent &, const OptionAssignmentEvent &) = default;
    };

    /// Explicit expiration outcome; no moneyness-based inference is performed.
    struct OptionExpirationEvent {
        enum class Outcome : std::uint8_t { Worthless,
                                            Exercised,
                                            Assigned,
                                            CashSettled,
                                            Unresolved };
        Outcome outcome;                              ///< Authoritative source outcome or unresolved marker.
        Quantity contracts;                           ///< Contracts covered by this outcome.
        MarketTimestamp settlement_at;                ///< Supplied settlement time for any due legs.
        std::vector<LifecycleSettlementLeg> due_legs; ///< Exact resulting legs, empty for worthless/unresolved.
        friend bool operator==(const OptionExpirationEvent &, const OptionExpirationEvent &) = default;
    };

    /// Settles one previously recorded due obligation by its originating event revision.
    struct LifecycleObligationSettlementEvent {
        LifecycleEventKey obligation; ///< Event revision that created the obligation.
        friend bool operator==(const LifecycleObligationSettlementEvent &,
                               const LifecycleObligationSettlementEvent &) = default;
    };

    /// Creates deferred currency legs for a deliverable spot execution.
    struct FxDeliverableSpotTradeEvent {
        ExecutionId execution_id;           ///< Fill whose economics created these due currency legs.
        MarketTimestamp value_at;           ///< Adapter- or pair-calendar-supplied value-date instant.
        std::vector<LifecycleCashLeg> legs; ///< Signed base and quote currency amounts.
        friend bool operator==(const FxDeliverableSpotTradeEvent &,
                               const FxDeliverableSpotTradeEvent &) = default;
    };

    /// Rolls an open spot value date and posts explicit adjustment legs.
    struct FxTomNextRolloverEvent {
        LifecycleEventKey obligation;                  ///< Existing spot obligation whose value date is rolled.
        MarketTimestamp previous_value_date;           ///< Value date being replaced.
        MarketTimestamp next_value_date;               ///< Explicit new value date.
        std::vector<LifecycleCashLeg> adjustment_legs; ///< Signed cash adjustments supplied or calculated by the selected model.
        friend bool operator==(const FxTomNextRolloverEvent &, const FxTomNextRolloverEvent &) = default;
    };

    /// Publishes an NDF fixing independently from its later cash settlement.
    struct FxNdfFixingEvent {
        Price fixing_rate;         ///< Supplied fixing in the contract's exact rate scale.
        MarketTimestamp fixing_at; ///< Time at which the source fixed the rate.
        friend constexpr bool operator==(const FxNdfFixingEvent &, const FxNdfFixingEvent &) noexcept = default;
    };

    /// Settles an NDF using an authoritative amount or a selected contract calculator.
    struct FxNdfSettlementEvent {
        std::optional<Money> authoritative_amount; ///< Exact signed payout, when supplied by the source.
        LifecycleEventKey fixing;                  ///< Fixing revision used by a selected payout calculator.
        friend bool operator==(const FxNdfSettlementEvent &, const FxNdfSettlementEvent &) = default;
    };

    /// Cancels or supersedes a prior event without deleting its audit record.
    struct LifecycleCancellationEvent {
        LifecycleEventKey target; ///< Exact prior event revision being cancelled or superseded.
        friend bool operator==(const LifecycleCancellationEvent &, const LifecycleCancellationEvent &) = default;
    };

    /// User-family event payload retained for a configured custom adapter.
    struct CustomLifecycleEvent {
        std::string family_key;         ///< Adapter key selected by run configuration.
        std::string normalized_payload; ///< Adapter-owned normalized event representation.
        friend bool operator==(const CustomLifecycleEvent &, const CustomLifecycleEvent &) = default;
    };

    /// Supported normalized lifecycle event payloads.
    using InstrumentLifecyclePayload = std::variant<StockSplitEvent,
                                                    CashDistributionEntitlementEvent, CashDistributionPaymentEvent,
                                                    FuturesSettlementEvent, PhysicalDeliveryCutoffEvent, OptionExerciseEvent,
                                                    OptionAssignmentEvent, OptionExpirationEvent, LifecycleObligationSettlementEvent,
                                                    FxDeliverableSpotTradeEvent, FxTomNextRolloverEvent, FxNdfFixingEvent, FxNdfSettlementEvent,
                                                    LifecycleCancellationEvent, CustomLifecycleEvent>;

    /// Missing or invalid inputs reported by a family lifecycle model before accounting begins.
    enum class LifecyclePreparationIssue : std::uint8_t {
        UnsupportedPayload,           ///< The selected family model does not handle this event type.
        WrongInstrumentFamily,        ///< Event payload, terms, and instrument classification disagree.
        MissingTerms,                 ///< No point-in-time terms revision is available.
        MissingPosition,              ///< The event requires an open position that is absent.
        MissingRequiredInput,         ///< A selected built-in model lacks a supplied source value.
        InsufficientPosition,         ///< Exercise, assignment, or settlement exceeds eligible exposure.
        InvalidEventData,             ///< A required source field or event relationship is invalid.
        ArithmeticOutOfRange,         ///< Exact conversion or checked arithmetic cannot represent the result.
        UnresolvedFractionalQuantity, ///< Split remainder needs an explicit cash-in-lieu amount or policy.
        UnresolvedDeliveryExposure,   ///< Physical cutoff has residual exposure without a delivery model.
        UnresolvedExpirationOutcome,  ///< Expiration lacks an explicit exercise, assignment, or cash outcome.
        UnresolvedNdfSettlement,      ///< Neither an authoritative payout nor a selected calculator is available.
        MissingLifecycleReference,    ///< A referenced entitlement, fixing, or obligation is absent.
    };

    /// Structured preparation diagnostic; no ledger state is changed when returned.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): diagnostics always carry the issue that explains their rejection.
    struct LifecycleDiagnostic {
        LifecycleEventKey event;                   ///< Source event revision that could not be prepared.
        std::optional<InstrumentId> instrument_id; ///< Instrument involved, when unambiguous.
        LifecyclePreparationIssue issue;           ///< Missing input or invalid contract condition.
        friend bool operator==(const LifecycleDiagnostic &, const LifecycleDiagnostic &) = default;
    };

    /// A complete normalized lifecycle record retained outside compact replay events.
    struct InstrumentLifecycleEvent {
        LifecycleEventEnvelope envelope;    ///< Provenance, revision, and point-in-time metadata.
        InstrumentLifecyclePayload payload; ///< Typed family-specific lifecycle input.
        friend bool operator==(const InstrumentLifecycleEvent &, const InstrumentLifecycleEvent &) = default;
    };

    /// Compact handle used to refer to a large lifecycle record from the replay queue.
    struct LifecycleEventHandle {
        std::uint64_t value; ///< One-based index in the run-owned event store.
        friend constexpr auto operator<=>(LifecycleEventHandle, LifecycleEventHandle) noexcept = default;
    };

    /// Errors returned when registering a lifecycle record.
    enum class LifecycleEventStoreError : std::uint8_t {
        InvalidIdentity,           ///< Namespace, source, event ID, or revision is missing.
        InvalidReplayTime,         ///< Announcement or effective delivery does not match the two-time contract.
        MissingAffectedInstrument, ///< At least one affected instrument is required.
        MissingSupersededRevision, ///< A correction, cancellation, or superseding record needs a target.
        SupersedesMismatch,        ///< A cancellation payload and envelope identify different prior revisions.
        UnknownSupersededRevision, ///< A correction or cancellation references no registered revision.
        ConflictingRevision,       ///< A source reused a revision identity with different content.
        UnknownHandle,             ///< Replay refers to an unregistered event handle.
        HandlesExhausted,          ///< The one-based handle space is exhausted.
    };

    /// Whether replay first exposes an announcement or applies an effective transition.
    enum class LifecycleReplayPhase : std::uint8_t { Announcement,
                                                     Effective };

    /// Handle and registration status returned by the event store.
    struct LifecycleEventReceipt {
        LifecycleEventHandle handle; ///< Stable sidecar handle for replay.
        bool is_new;                 ///< False when an exact source revision was already registered.
    };

    /// Small trivially-copyable replay payload referring to a sidecar event record.
    struct LifecycleReplayEvent {
        LifecycleEventHandle handle;  ///< Handle resolved through the run's lifecycle event store.
        MarketTimestamp available_at; ///< Announcement or effective delivery time.
        LifecycleReplayPhase phase;   ///< Announcement visibility or effective state transition.
        friend constexpr bool operator==(LifecycleReplayEvent, LifecycleReplayEvent) noexcept = default;
    };

    static_assert(sizeof(LifecycleEventHandle) == sizeof(std::uint64_t));
    static_assert(sizeof(LifecycleSignedQuantity) <= 16);
    static_assert(std::is_trivially_copyable_v<LifecycleSignedQuantity>);
    static_assert(sizeof(LifecycleReplayEvent) <= 24);
    static_assert(std::is_trivially_copyable_v<LifecycleReplayEvent>);

    /**
     * @brief Owns large lifecycle payloads and assigns compact replay handles.
     *
     * Identical retries of a source revision reuse their handle. Reusing the
     * same source-scoped revision key with different content is rejected. The
     * deque keeps event addresses stable as additional records are registered.
     */
    class InstrumentLifecycleEventStore {
    public:
        /**
         * @brief Stores a lifecycle record or returns its existing retry handle.
         * @param event Normalized event with source identity and two-time metadata.
         * @return A stable handle or a validation/conflict error.
         * @throws std::bad_alloc If event history or its index cannot grow.
         */
        [[nodiscard]] Result<LifecycleEventReceipt, LifecycleEventStoreError> insert(
                InstrumentLifecycleEvent event) {
            using Outcome = Result<LifecycleEventReceipt, LifecycleEventStoreError>;
            const auto &envelope = event.envelope;
            if (envelope.key.source_namespace.empty() || envelope.key.source.empty() ||
                envelope.key.event_id.empty() || envelope.key.revision == 0) {
                return Outcome::failure(LifecycleEventStoreError::InvalidIdentity);
            }
            if (envelope.affected_instruments.empty()) {
                return Outcome::failure(LifecycleEventStoreError::MissingAffectedInstrument);
            }
            if (std::ranges::find(envelope.affected_instruments, envelope.terms_instrument_id) ==
                        envelope.affected_instruments.end() ||
                std::ranges::any_of(envelope.affected_instruments, [&](const auto instrument) {
                    return std::ranges::count(envelope.affected_instruments, instrument) != 1;
                })) {
                return Outcome::failure(LifecycleEventStoreError::MissingAffectedInstrument);
            }
            const auto superseded_key = envelope.supersedes;
            if (envelope.action != LifecycleRevisionAction::Original && !superseded_key) {
                return Outcome::failure(LifecycleEventStoreError::MissingSupersededRevision);
            }
            if (envelope.action == LifecycleRevisionAction::Cancellation) {
                const auto *cancellation = std::get_if<LifecycleCancellationEvent>(&event.payload);
                if ((cancellation == nullptr) || !superseded_key ||
                    cancellation->target != superseded_key.value()) {
                    return Outcome::failure(LifecycleEventStoreError::SupersedesMismatch);
                }
            }
            if (const auto existing = index_.find(envelope.key); existing != index_.end()) {
                const auto &prior = events_[static_cast<std::size_t>(existing->second.value - 1)];
                if (prior == event) {
                    return Outcome::success({existing->second, false});
                }
                return Outcome::failure(LifecycleEventStoreError::ConflictingRevision);
            }
            if (events_.size() >= std::numeric_limits<std::uint64_t>::max()) {
                return Outcome::failure(LifecycleEventStoreError::HandlesExhausted);
            }
            const auto handle = LifecycleEventHandle{static_cast<std::uint64_t>(events_.size()) + 1};
            events_.push_back(std::move(event));
            try {
                phase_state_.push_back(0);
                index_.emplace(events_.back().envelope.key, handle);
            } catch (...) {
                if (phase_state_.size() == events_.size()) {
                    phase_state_.pop_back();
                }
                events_.pop_back();
                throw;
            }
            return Outcome::success({handle, true});
        }

        /// Resolves a registered handle to immutable event data.
        [[nodiscard]] const InstrumentLifecycleEvent *find(const LifecycleEventHandle handle) const & noexcept {
            if (handle.value == 0 || handle.value > events_.size()) {
                return nullptr;
            }
            return &events_[static_cast<std::size_t>(handle.value - 1)];
        }

        /// Returns registered normalized records in their stable one-based handle order.
        [[nodiscard]] const std::deque<InstrumentLifecycleEvent> &records() const noexcept {
            return events_;
        }

        /// Resolves a source revision key to its compact event handle.
        [[nodiscard]] std::optional<LifecycleEventHandle> handle_for(
                const LifecycleEventKey &key) const noexcept {
            const auto entry = index_.find(key);
            return entry == index_.end() ? std::nullopt
                                         : std::optional<LifecycleEventHandle>{entry->second};
        }

        /// Creates the compact event delivered when the source record becomes known.
        [[nodiscard]] Result<LifecycleReplayEvent, LifecycleEventStoreError> announcement(
                const LifecycleEventHandle handle) const & noexcept {
            const auto *event = find(handle);
            if (event == nullptr) {
                return Result<LifecycleReplayEvent, LifecycleEventStoreError>::failure(
                        LifecycleEventStoreError::UnknownHandle);
            }
            return Result<LifecycleReplayEvent, LifecycleEventStoreError>::success(
                    {handle, event->envelope.known_at, LifecycleReplayPhase::Announcement});
        }

        /// Creates the compact effective transition, applying late-known events at knowledge time.
        [[nodiscard]] Result<LifecycleReplayEvent, LifecycleEventStoreError> effective(
                const LifecycleEventHandle handle) const & noexcept {
            const auto *event = find(handle);
            if (event == nullptr) {
                return Result<LifecycleReplayEvent, LifecycleEventStoreError>::failure(
                        LifecycleEventStoreError::UnknownHandle);
            }
            const auto available_at = std::max(event->envelope.known_at, event->envelope.effective_at);
            return Result<LifecycleReplayEvent, LifecycleEventStoreError>::success(
                    {handle, available_at, LifecycleReplayPhase::Effective});
        }

        /// Marks an announcement visible once; retries return false and do not repeat the callback.
        [[nodiscard]] bool claim_announcement(const LifecycleEventHandle handle) noexcept {
            if (!valid_handle(handle)) {
                return false;
            }
            auto &state = phase_state_[static_cast<std::size_t>(handle.value - 1)];
            if ((state & announcement_visible) != 0) {
                return false;
            }
            state |= announcement_visible;
            return true;
        }

        /// Reports whether the effective replay transition has already been queued.
        [[nodiscard]] bool effective_is_queued(const LifecycleEventHandle handle) const noexcept {
            return valid_handle(handle) &&
                   (phase_state_[static_cast<std::size_t>(handle.value - 1)] & effective_queued) != 0;
        }

        /// Marks a future effective transition queued after scheduler insertion succeeds.
        void mark_effective_queued(const LifecycleEventHandle handle) noexcept {
            if (valid_handle(handle)) {
                phase_state_[static_cast<std::size_t>(handle.value - 1)] |= effective_queued;
            }
        }

        [[nodiscard]] const InstrumentLifecycleEvent *find(LifecycleEventHandle) const && = delete;
        Result<LifecycleReplayEvent, LifecycleEventStoreError> announcement(LifecycleEventHandle) const && = delete;
        Result<LifecycleReplayEvent, LifecycleEventStoreError> effective(LifecycleEventHandle) const && = delete;

    private:
        [[nodiscard]] bool valid_handle(const LifecycleEventHandle handle) const noexcept {
            return handle.value != 0 && handle.value <= phase_state_.size();
        }

        static constexpr std::uint8_t announcement_visible = 1U;
        static constexpr std::uint8_t effective_queued = 2U;
        std::deque<InstrumentLifecycleEvent> events_;
        std::vector<std::uint8_t> phase_state_;
        std::map<LifecycleEventKey, LifecycleEventHandle> index_;
    };

} // namespace orvyquant

#endif
