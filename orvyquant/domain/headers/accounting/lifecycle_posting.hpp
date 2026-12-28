#ifndef ORVYQUANT_DOMAIN_LIFECYCLE_POSTING_HPP
#define ORVYQUANT_DOMAIN_LIFECYCLE_POSTING_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/instruments/instrument_lifecycle.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"

#include <cstdint>
#include <variant>
#include <vector>

namespace orvyquant {

    /// A checked signed quantity change for one instrument position.
    struct LifecyclePositionAdjustment {
        InstrumentId instrument_id; ///< Position affected by the lifecycle event.
        PositionSide direction;     ///< Long is positive; Short is negative.
        Quantity quantity;          ///< Nonnegative magnitude in the instrument's units.
        friend constexpr bool operator==(LifecyclePositionAdjustment,
                                         LifecyclePositionAdjustment) noexcept = default;
    };

    /// A signed change to settled cash, separate from an unsettled cash obligation.
    struct LifecycleCashAdjustment {
        Money amount; ///< Positive credits cash; negative debits cash.
        friend constexpr bool operator==(LifecycleCashAdjustment,
                                         LifecycleCashAdjustment) noexcept = default;
    };

    /// Outstanding settled-date asset recorded separately from currency cash.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): both values require caller-supplied settlement data.
    struct LifecycleReceivableBalance {
        Money amount;           ///< Signed amount still due.
        MarketTimestamp due_at; ///< Payment time supplied by the event or terms.
        friend constexpr bool operator==(LifecycleReceivableBalance,
                                         LifecycleReceivableBalance) noexcept = default;
    };

    /// Creates a receivable or payable that is excluded from settled cash.
    struct CreateLifecycleReceivable {
        LifecycleEventKey id;   ///< Event revision that owns this receivable.
        Money amount;           ///< Signed due amount in its explicit currency and scale.
        MarketTimestamp due_at; ///< Supplied payment time.
        friend bool operator==(const CreateLifecycleReceivable &,
                               const CreateLifecycleReceivable &) = default;
    };

    /// Applies a compensating adjustment to a previously recognized receivable.
    struct AdjustLifecycleReceivable {
        LifecycleEventKey id; ///< Existing entitlement revision being adjusted.
        Money delta;          ///< Signed change to the outstanding amount.
        friend bool operator==(const AdjustLifecycleReceivable &,
                               const AdjustLifecycleReceivable &) = default;
    };

    /// Removes an unpaid receivable without posting settled cash.
    struct CancelLifecycleReceivable {
        LifecycleEventKey id; ///< Existing receivable revision being cancelled.
        friend bool operator==(const CancelLifecycleReceivable &,
                               const CancelLifecycleReceivable &) = default;
    };

    /// Clears an outstanding receivable and credits or debits its amount to cash.
    struct PayLifecycleReceivable {
        LifecycleEventKey id; ///< Existing entitlement revision being paid.
        friend bool operator==(const PayLifecycleReceivable &,
                               const PayLifecycleReceivable &) = default;
    };

    /// A receivable action prepared for one lifecycle transaction.
    using LifecycleReceivableMutation = std::variant<CreateLifecycleReceivable,
                                                     AdjustLifecycleReceivable, CancelLifecycleReceivable, PayLifecycleReceivable>;

    /// Creates an unsettled delivery or cash obligation.
    struct CreateLifecycleObligation {
        LifecycleEventKey id;                     ///< Event revision that owns the obligation.
        MarketTimestamp due_at;                   ///< Supplied value or delivery date.
        std::vector<LifecycleSettlementLeg> legs; ///< Asset and currency legs kept out of settled state.
        friend bool operator==(const CreateLifecycleObligation &,
                               const CreateLifecycleObligation &) = default;
    };

    /// Outstanding delivery or currency legs retained outside positions and cash.
    struct LifecycleDueObligation {
        MarketTimestamp due_at;                   ///< Supplied settlement or delivery time.
        std::vector<LifecycleSettlementLeg> legs; ///< Exact signed legs to apply atomically.
        friend bool operator==(const LifecycleDueObligation &,
                               const LifecycleDueObligation &) = default;
    };

    /// Settles all legs from a previously recorded obligation atomically.
    struct SettleLifecycleObligation {
        LifecycleEventKey id; ///< Event revision that created the due legs.
        friend bool operator==(const SettleLifecycleObligation &,
                               const SettleLifecycleObligation &) = default;
    };

    /// Changes a rolling spot obligation's value date while preserving its due legs.
    struct RollLifecycleObligation {
        LifecycleEventKey id;            ///< Existing obligation to roll.
        MarketTimestamp previous_due_at; ///< Expected current value date; mismatch rejects the transaction.
        MarketTimestamp next_due_at;     ///< Explicit new value date.
        friend constexpr bool operator==(const RollLifecycleObligation &,
                                         const RollLifecycleObligation &) noexcept = default;
    };

    /// Replaces or cancels a due obligation after a source correction.
    struct AmendLifecycleObligation {
        LifecycleEventKey id;                              ///< Existing obligation being changed.
        MarketTimestamp expected_due_at;                   ///< Current date the model observed during preparation.
        std::optional<LifecycleDueObligation> replacement; ///< New obligation, or empty to cancel it.
        friend bool operator==(const AmendLifecycleObligation &,
                               const AmendLifecycleObligation &) = default;
    };

    /// An obligation action prepared for one lifecycle transaction.
    using LifecycleObligationMutation = std::variant<CreateLifecycleObligation,
                                                     SettleLifecycleObligation, RollLifecycleObligation, AmendLifecycleObligation>;

    /// All side-effect-free accounting intents prepared for a lifecycle event.
    struct LifecyclePostingPlan {
        std::vector<LifecyclePositionAdjustment> positions;   ///< Net holdings changes.
        std::vector<LifecycleCashAdjustment> cash;            ///< Settled cash movements.
        std::vector<LifecycleReceivableMutation> receivables; ///< Unsettled distribution balances.
        std::vector<LifecycleObligationMutation> obligations; ///< Deferred delivery or currency legs.
        friend bool operator==(const LifecyclePostingPlan &, const LifecyclePostingPlan &) = default;
    };

    /// Result of committing a lifecycle accounting transaction.
    enum class LifecyclePostingStatus : std::uint8_t { Applied,
                                                       AlreadyApplied };

    /// Failures that must leave ledger state and event history unchanged.
    enum class LifecyclePostingError : std::uint8_t {
        WrongThread,                     ///< Mutation was attempted outside the ledger owner thread.
        MutationInProgress,              ///< A nested lifecycle or trade mutation was attempted.
        ConflictingRevision,             ///< The same source revision was submitted with different content.
        CashBalanceMissing,              ///< A posting currency has no opened cash balance.
        CashMismatch,                    ///< A posting has a different currency or decimal scale than the balance.
        CashOutOfRange,                  ///< Checked cash arithmetic overflowed or underflowed.
        PositionOverflow,                ///< A position adjustment exceeds the supported quantity range.
        InvalidPositionAdjustment,       ///< A position adjustment has a zero quantity or flat direction.
        DuplicateReceivable,             ///< The source revision already owns a different receivable.
        MissingReceivable,               ///< An adjustment or payment has no matching receivable.
        ReceivableMismatch,              ///< The receivable's currency or scale differs from the adjustment.
        ReceivableOutOfRange,            ///< Checked receivable arithmetic overflowed or underflowed.
        DuplicateObligation,             ///< The source revision already owns a different obligation.
        MissingObligation,               ///< No due obligation exists for the requested settlement.
        ObligationNotDue,                ///< The event attempts settlement before the supplied due time.
        InvalidPostingPlan,              ///< The plan contains an empty or internally inconsistent operation.
        MissingExecutionReference,       ///< An FX spot obligation does not refer to a posted fill.
        DuplicateExecutionReference,     ///< One posted fill already owns an FX spot obligation.
        InstrumentTermsUnavailable,      ///< An asset leg cannot be checked against point-in-time terms.
        AssetQuantityScaleMismatch,      ///< An asset leg uses a different decimal quantity scale than its instrument.
        AccountingSequenceExhausted,     ///< No further committed position-accounting event can be sequenced.
        PositionHistoryCapacityExceeded, ///< The ledger cannot retain another position transition.
    };

} // namespace orvyquant

#endif
