#ifndef ORVYQUANT_DOMAIN_ORDER_INTENT_HPP
#define ORVYQUANT_DOMAIN_ORDER_INTENT_HPP

#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Producer namespace for caller-assigned persistent target identities.
    enum class IntentProducerId : std::uint32_t {};

    /// Account namespace used to scope persistent target identities.
    enum class AccountId : std::uint64_t {};

    /// Portfolio namespace used to scope persistent target identities.
    enum class PortfolioId : std::uint64_t {};

    /// Stable identifier for a position target within its producer and owner scope.
    enum class PositionTargetId : std::uint64_t {};

    /// Stable identifier for a portfolio target set within its producer and owner scope.
    enum class PortfolioTargetSetId : std::uint64_t {};

    /// Errors reported while constructing target identity and timing values.
    enum class IntentValidationError : std::uint8_t {
        InvalidProducerId, ///< Producer ID zero is reserved.
        InvalidOwnerId,    ///< Account or portfolio ID zero is reserved.
        InvalidTargetId,   ///< Target ID zero is reserved.
        InvalidRevision,   ///< Revisions start at one and increase monotonically.
        InvalidTiming,     ///< Effective time precedes known time or expiry is not later than effective time.
        InvalidTarget,     ///< Flat targets have zero magnitude; long/short targets are positive.
    };

    /// Distinguishes account-owned targets from portfolio-owned targets.
    enum class TargetOwnerKind : std::uint8_t { Account,
                                                Portfolio };

    /**
     * @brief Identifies the account or portfolio that owns persistent targets.
     *
     * Construct through the typed factories so an account ID cannot be confused
     * with a portfolio ID. Zero is reserved for an invalid owner.
     */
    class TargetOwner {
    public:
        /**
         * @brief Creates an account scope for a nonzero account ID.
         * @param id Caller-assigned account ID.
         * @return The scope or `InvalidOwnerId` when `id` is zero.
         */
        [[nodiscard]] static constexpr Result<TargetOwner, IntentValidationError> account(
                const AccountId id) noexcept {
            if (id == AccountId{}) {
                return Result<TargetOwner, IntentValidationError>::failure(IntentValidationError::InvalidOwnerId);
            }
            return Result<TargetOwner, IntentValidationError>::success(
                    TargetOwner{TargetOwnerKind::Account, static_cast<std::uint64_t>(id)});
        }

        /**
         * @brief Creates a portfolio scope for a nonzero portfolio ID.
         * @param id Caller-assigned portfolio ID.
         * @return The scope or `InvalidOwnerId` when `id` is zero.
         */
        [[nodiscard]] static constexpr Result<TargetOwner, IntentValidationError> portfolio(
                const PortfolioId id) noexcept {
            if (id == PortfolioId{}) {
                return Result<TargetOwner, IntentValidationError>::failure(IntentValidationError::InvalidOwnerId);
            }
            return Result<TargetOwner, IntentValidationError>::success(
                    TargetOwner{TargetOwnerKind::Portfolio, static_cast<std::uint64_t>(id)});
        }

        /// Returns whether this owner scope is an account or portfolio.
        [[nodiscard]] constexpr TargetOwnerKind kind() const noexcept { return kind_; }
        /// Returns the caller-assigned ID in the namespace identified by `kind()`.
        [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

        friend constexpr bool operator==(TargetOwner, TargetOwner) noexcept = default;
        friend constexpr auto operator<=>(TargetOwner, TargetOwner) noexcept = default;

    private:
        constexpr TargetOwner(const TargetOwnerKind kind, const std::uint64_t value) noexcept
            : kind_{kind}, value_{value} {}

        TargetOwnerKind kind_;
        std::uint64_t value_;
    };

    /**
     * @brief Composite identity for one persistent position-target stream.
     *
     * The same target ID may be used by different producers or owners. Within
     * one composite identity, revisions are ordered and retries are compared
     * against the exact target content.
     */
    struct PositionTargetKey {
        IntentProducerId producer{}; ///< Component that owns this target stream.
        TargetOwner owner;           ///< Account or portfolio scope.
        PositionTargetId target{};   ///< Producer-assigned stable target ID.

        /**
         * @brief Creates a complete, nonzero position-target identity.
         * @param producer_id Producer namespace.
         * @param target_owner Account or portfolio owner scope.
         * @param target_id Stable producer-assigned target ID.
         * @return The key or a diagnostic for a zero producer or target ID.
         */
        [[nodiscard]] static constexpr Result<PositionTargetKey, IntentValidationError> make(
                const IntentProducerId producer_id, const TargetOwner target_owner,
                const PositionTargetId target_id) noexcept {
            if (producer_id == IntentProducerId{}) {
                return Result<PositionTargetKey, IntentValidationError>::failure(
                        IntentValidationError::InvalidProducerId);
            }
            if (target_id == PositionTargetId{}) {
                return Result<PositionTargetKey, IntentValidationError>::failure(
                        IntentValidationError::InvalidTargetId);
            }
            return Result<PositionTargetKey, IntentValidationError>::success(
                    PositionTargetKey{.producer = producer_id, .owner = target_owner, .target = target_id});
        }

        friend constexpr bool operator==(const PositionTargetKey &, const PositionTargetKey &) noexcept = default;
        friend constexpr auto operator<=>(const PositionTargetKey &, const PositionTargetKey &) noexcept = default;
    };

    /**
     * @brief Composite identity for one persistent portfolio-target-set stream.
     *
     * A target-set ID is distinct from every generated position target, order,
     * and execution ID.
     */
    struct PortfolioTargetSetKey {
        IntentProducerId producer{};   ///< Component that owns this target-set stream.
        TargetOwner owner;             ///< Account or portfolio scope.
        PortfolioTargetSetId target{}; ///< Producer-assigned stable target-set ID.

        /**
         * @brief Creates a complete, nonzero portfolio-target-set identity.
         * @param producer_id Producer namespace.
         * @param target_owner Account or portfolio owner scope.
         * @param target_id Stable producer-assigned target-set ID.
         * @return The key or a diagnostic for a zero producer or target ID.
         */
        [[nodiscard]] static constexpr Result<PortfolioTargetSetKey, IntentValidationError> make(
                const IntentProducerId producer_id, const TargetOwner target_owner,
                const PortfolioTargetSetId target_id) noexcept {
            if (producer_id == IntentProducerId{}) {
                return Result<PortfolioTargetSetKey, IntentValidationError>::failure(
                        IntentValidationError::InvalidProducerId);
            }
            if (target_id == PortfolioTargetSetId{}) {
                return Result<PortfolioTargetSetKey, IntentValidationError>::failure(
                        IntentValidationError::InvalidTargetId);
            }
            return Result<PortfolioTargetSetKey, IntentValidationError>::success(
                    PortfolioTargetSetKey{.producer = producer_id, .owner = target_owner, .target = target_id});
        }

        friend constexpr bool operator==(const PortfolioTargetSetKey &, const PortfolioTargetSetKey &) noexcept = default;
        friend constexpr auto operator<=>(const PortfolioTargetSetKey &, const PortfolioTargetSetKey &) noexcept = default;
    };

    /**
     * @brief Positive, monotonically increasing revision number for a target.
     */
    class IntentRevision {
    public:
        /**
         * @brief Creates a positive target revision.
         * @param value Caller-assigned revision beginning at one.
         * @return The revision or `InvalidRevision` when `value` is zero.
         */
        [[nodiscard]] static constexpr Result<IntentRevision, IntentValidationError> from_value(
                const std::uint64_t value) noexcept {
            if (value == 0) {
                return Result<IntentRevision, IntentValidationError>::failure(IntentValidationError::InvalidRevision);
            }
            return Result<IntentRevision, IntentValidationError>::success(IntentRevision{value});
        }

        /// Returns the positive caller-assigned revision number.
        [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

        friend constexpr bool operator==(IntentRevision, IntentRevision) noexcept = default;
        friend constexpr auto operator<=>(IntentRevision, IntentRevision) noexcept = default;

    private:
        explicit constexpr IntentRevision(const std::uint64_t value) noexcept : value_{value} {}

        std::uint64_t value_;
    };

    /**
     * @brief Knowledge and application times for an intent.
     *
     * An intent cannot take effect before it is known to the run. Direct-order
     * expiry remains part of `OrderRequest` validity.
     */
    struct IntentTimes {
        MarketTimestamp known_at;     ///< Earliest replay time this intent is available.
        MarketTimestamp effective_at; ///< Time at which the intent begins to apply.

        /**
         * @brief Validates that an intent does not take effect before it is known.
         * @param known Earliest replay availability time.
         * @param effective Time at which the intent begins to apply.
         * @return The timestamps or `InvalidTiming` for retroactive application.
         */
        [[nodiscard]] static constexpr Result<IntentTimes, IntentValidationError> make(
                const MarketTimestamp known, const MarketTimestamp effective) noexcept {
            if (effective < known) {
                return Result<IntentTimes, IntentValidationError>::failure(IntentValidationError::InvalidTiming);
            }
            return Result<IntentTimes, IntentValidationError>::success(
                    IntentTimes{.known_at = known, .effective_at = effective});
        }

        friend constexpr bool operator==(const IntentTimes &, const IntentTimes &) noexcept = default;
    };

    /**
     * @brief Replay timing and optional exclusive expiry for a persistent target.
     * @param times Validated knowledge and effective timestamps.
     * @param expiry Optional target expiry, strictly later than effective time.
     */
    struct TargetIntentTiming {
        IntentTimes times;                         ///< Knowledge and effective timestamps.
        std::optional<MarketTimestamp> expires_at; ///< Exclusive end of target validity.

        /**
         * @brief Revalidates target times and an optional exclusive expiry.
         * @param target_times Knowledge and effective timestamps.
         * @param expiry Optional expiry, strictly later than effective time.
         * @return Validated timing or `InvalidTiming` for retroactive timing or an empty interval.
         */
        [[nodiscard]] static constexpr Result<TargetIntentTiming, IntentValidationError> make(
                const IntentTimes target_times,
                const std::optional<MarketTimestamp> expiry = std::nullopt) noexcept {
            if (target_times.effective_at < target_times.known_at ||
                (expiry && *expiry <= target_times.effective_at)) {
                return Result<TargetIntentTiming, IntentValidationError>::failure(
                        IntentValidationError::InvalidTiming);
            }
            return Result<TargetIntentTiming, IntentValidationError>::success(
                    TargetIntentTiming{.times = target_times, .expires_at = expiry});
        }

        friend constexpr bool operator==(const TargetIntentTiming &, const TargetIntentTiming &) noexcept = default;
    };

    /**
     * @brief Desired direction and magnitude for one instrument position.
     *
     * `Flat` requires zero magnitude; `Long` and `Short` require a positive
     * magnitude. Quantity units come from the input adapter and instrument
     * terms. This value describes desired state and is not an order.
     */
    struct PositionTarget {
        InstrumentId instrument_id{};               ///< Instrument whose net holding is targeted.
        PositionSide direction{PositionSide::Flat}; ///< Desired net exposure direction.
        Quantity magnitude;                         ///< Desired magnitude in adapter-supplied instrument units.

        /**
         * @brief Validates the direction and magnitude of a desired position.
         * @param instrument Target instrument.
         * @param side Desired net direction.
         * @param size Nonnegative magnitude in adapter-supplied units.
         * @return The target or `InvalidTarget` for an invalid side/magnitude pair.
         */
        [[nodiscard]] static constexpr Result<PositionTarget, IntentValidationError> make(
                const InstrumentId instrument, const PositionSide side,
                const Quantity size) noexcept {
            const bool valid_direction = side == PositionSide::Flat ||
                                         side == PositionSide::Long ||
                                         side == PositionSide::Short;
            const bool valid_magnitude = side == PositionSide::Flat
                                                 ? size.scaled_units() == 0
                                                 : size.scaled_units() != 0;
            if (!valid_direction || !valid_magnitude) {
                return Result<PositionTarget, IntentValidationError>::failure(IntentValidationError::InvalidTarget);
            }
            return Result<PositionTarget, IntentValidationError>::success(
                    PositionTarget{.instrument_id = instrument, .direction = side, .magnitude = size});
        }

        friend constexpr bool operator==(const PositionTarget &, const PositionTarget &) noexcept = default;
    };

    /**
     * @brief Versioned position target with identity and replay timing.
     *
     * Identical revisions are suitable for idempotent retry; registry logic
     * later determines whether an existing revision is an exact retry,
     * conflict, or stale update.
     */
    struct PositionTargetIntent {
        PositionTargetKey key;     ///< Stable producer- and owner-scoped target identity.
        IntentRevision revision;   ///< Positive revision within `key`.
        TargetIntentTiming timing; ///< Availability, effective time, and optional expiry.
        PositionTarget target;     ///< Desired position state, never an executable order.

        /**
         * @brief Combines a validated target identity, revision, timing, and value.
         * @param target_key Stable producer- and owner-scoped identity.
         * @param target_revision Positive revision within `target_key`.
         * @param target_timing Validated availability, effective time, and expiry.
         * @param desired_position Validated desired position state.
         */
        constexpr PositionTargetIntent(const PositionTargetKey &target_key, const IntentRevision target_revision,
                                       const TargetIntentTiming &target_timing,
                                       const PositionTarget desired_position) noexcept
            : key{target_key}, revision{target_revision}, timing{target_timing}, target{desired_position} {}

        friend constexpr bool operator==(const PositionTargetIntent &, const PositionTargetIntent &) noexcept = default;
    };

    /**
     * @brief One-shot order instruction with retry identity and replay timing.
     *
     * `submission_id` remains the idempotency key. The envelope does not assign
     * an `OrderId`; that is reserved for successful admission by the order flow.
     */
    struct DirectOrderIntent {
        OrderSubmissionId submission_id{}; ///< Caller-assigned idempotency identity.
        IntentTimes timing;                ///< Availability and effective time; order expiry is in its validity.
        OrderRequest request;              ///< One-shot order instruction submitted for admission.

        friend constexpr bool operator==(const DirectOrderIntent &, const DirectOrderIntent &) noexcept = default;
    };

    static_assert(sizeof(IntentProducerId) == sizeof(std::uint32_t));
    static_assert(sizeof(AccountId) == sizeof(std::uint64_t));
    static_assert(sizeof(PortfolioId) == sizeof(std::uint64_t));
    static_assert(sizeof(TargetOwner) <= 16);
    static_assert(std::is_trivially_copyable_v<TargetOwner>);
    static_assert(sizeof(PositionTargetKey) <= 32);
    static_assert(std::is_trivially_copyable_v<PositionTargetKey>);
    static_assert(std::is_trivially_copyable_v<PortfolioTargetSetKey>);
    static_assert(sizeof(IntentRevision) == sizeof(std::uint64_t));
    static_assert(std::is_trivially_copyable_v<IntentRevision>);
    static_assert(std::is_trivially_copyable_v<IntentTimes>);
    static_assert(std::is_trivially_copyable_v<TargetIntentTiming>);
    static_assert(std::is_trivially_copyable_v<PositionTarget>);
    static_assert(std::is_trivially_copyable_v<PositionTargetIntent>);
    static_assert(std::is_trivially_copyable_v<DirectOrderIntent>);

} // namespace orvyquant

#endif
