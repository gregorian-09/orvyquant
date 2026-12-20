#ifndef ORVYQUANT_DOMAIN_TARGET_ORDER_TEMPLATE_HPP
#define ORVYQUANT_DOMAIN_TARGET_ORDER_TEMPLATE_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"
#include "orvyquant/domain/headers/orders/quantity_target_reconciliation.hpp"

#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Failures while turning a target delta into an executable order candidate.
    enum class TargetOrderTemplateError : std::uint8_t {
        InvalidExecutionProfile, ///< Profile ID zero is reserved.
        InvalidTarget,           ///< Target direction and magnitude are inconsistent.
        InvalidDelta,            ///< The delta is zero or targets another instrument.
        CandidateMismatch,       ///< Candidate instrument, side, or quantity differs from the delta.
        InvalidOrderValidity,    ///< The supplied time-in-force is malformed.
    };

    /**
     * @brief Nonzero ID selecting an execution profile configured for the run.
     *
     * The ID is carried beside an order candidate. A run-level resolver is
     * responsible for binding it to an execution model that supports the
     * request's order-type and time-in-force combination.
     */
    class ExecutionProfileId {
    public:
        constexpr ExecutionProfileId() noexcept = default;

        /**
         * @brief Creates a nonzero profile ID.
         * @param value Caller-assigned ID for a configured execution profile.
         * @return The ID or `InvalidExecutionProfile` when zero is reserved.
         */
        [[nodiscard]] static constexpr Result<ExecutionProfileId, TargetOrderTemplateError> from_value(
                const std::uint32_t value) noexcept {
            if (value == 0) {
                return Result<ExecutionProfileId, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidExecutionProfile);
            }
            return Result<ExecutionProfileId, TargetOrderTemplateError>::success(ExecutionProfileId{value});
        }

        /// Returns the caller-assigned profile ID, or zero when uninitialized.
        [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }

        friend constexpr bool operator==(ExecutionProfileId, ExecutionProfileId) noexcept = default;

    private:
        explicit constexpr ExecutionProfileId(const std::uint32_t value) noexcept : value_{value} {}

        std::uint32_t value_{};
    };

    /**
     * @brief Executable order instruction paired with its selected execution profile.
     *
     * Keeping the profile beside the request prevents target conversion from
     * silently discarding which execution contract the caller selected.
     */
    class TargetOrderCandidate {
    public:
        /**
         * @brief Binds a request and profile to the target revision that produced it.
         * @param request Explicit order type, quantity, and time-in-force.
         * @param profile_id Configured execution profile to resolve for the run.
         * @param target_key Stable identity of the persistent target stream.
         * @param revision Target revision used to calculate the order delta.
         * @return Candidate or a diagnostic for a zero profile ID.
         */
        [[nodiscard]] static constexpr Result<TargetOrderCandidate, TargetOrderTemplateError> make(
                const OrderRequest &request, const ExecutionProfileId profile_id,
                const PositionTargetKey &target_key, const IntentRevision revision) noexcept {
            if (profile_id.value() == 0) {
                return Result<TargetOrderCandidate, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidExecutionProfile);
            }
            return Result<TargetOrderCandidate, TargetOrderTemplateError>::success(
                    TargetOrderCandidate{request, target_key, revision, profile_id});
        }

        /// Returns the generated request; the reference is valid while this candidate lives.
        [[nodiscard]] constexpr const OrderRequest &request() const noexcept { return request_; }
        /// Returns the persistent target stream that produced this candidate.
        [[nodiscard]] constexpr const PositionTargetKey &target_key() const noexcept { return target_key_; }
        /// Returns the target revision used to calculate this candidate.
        [[nodiscard]] constexpr IntentRevision revision() const noexcept { return revision_; }
        /// Returns the profile the run must resolve before admitting this request.
        [[nodiscard]] constexpr ExecutionProfileId execution_profile() const noexcept { return profile_id_; }

        /**
         * @brief Copies the candidate with a different positive request quantity.
         * @param quantity New quantity in the request's existing unit convention.
         * @return Adjusted candidate, or empty for zero quantity.
         *
         * Target identity, revision, order attributes, and execution profile
         * are retained. Use this for sequential replacement chain totals.
         */
        [[nodiscard]] constexpr std::optional<TargetOrderCandidate> with_quantity(
                const Quantity quantity) const noexcept {
            const auto adjusted = request_.with_quantity(quantity);
            if (!adjusted) {
                return std::nullopt;
            }
            return TargetOrderCandidate{*adjusted, target_key_, revision_, profile_id_};
        }

    private:
        constexpr TargetOrderCandidate(const OrderRequest &request, const PositionTargetKey &target_key,
                                       const IntentRevision revision,
                                       const ExecutionProfileId profile_id) noexcept
            : request_{request}, target_key_{target_key}, revision_{revision}, profile_id_{profile_id} {}

        OrderRequest request_;
        PositionTargetKey target_key_;
        IntentRevision revision_;
        ExecutionProfileId profile_id_;
    };

    /**
     * @brief Checks that a custom template preserved the target delta exactly.
     * @param intent Versioned desired position and stable stream identity.
     * @param delta Reconciled order side and positive quantity.
     * @param candidate Proposed request and execution profile.
     * @return Success only when the request matches the target instrument and delta.
     */
    [[nodiscard]] constexpr Result<void, TargetOrderTemplateError> validate_target_order_candidate(
            const PositionTargetIntent &intent, const TargetOrderDelta &delta,
            const TargetOrderCandidate &candidate) noexcept {
        using Outcome = Result<void, TargetOrderTemplateError>;
        const auto &target = intent.target;
        const bool valid_direction = target.direction == PositionSide::Flat ||
                                     target.direction == PositionSide::Long ||
                                     target.direction == PositionSide::Short;
        const bool valid_size = target.direction == PositionSide::Flat
                                        ? target.magnitude.scaled_units() == 0
                                        : target.magnitude.scaled_units() != 0;
        if (!valid_direction || !valid_size) {
            return Outcome::failure(TargetOrderTemplateError::InvalidTarget);
        }
        if (delta.quantity.scaled_units() == 0) {
            return Outcome::failure(TargetOrderTemplateError::InvalidDelta);
        }
        const auto &request = candidate.request();
        if (candidate.execution_profile().value() == 0) {
            return Outcome::failure(TargetOrderTemplateError::InvalidExecutionProfile);
        }
        if (request.instrument_id() != target.instrument_id || request.side() != delta.side ||
            request.quantity() != delta.quantity || candidate.target_key() != intent.key ||
            candidate.revision() != intent.revision) {
            return Outcome::failure(TargetOrderTemplateError::CandidateMismatch);
        }
        return Outcome::success();
    }

    /**
     * @brief Invokes a user template and validates its candidate before submission.
     * @tparam Policy User-supplied order template with a `create()` operation.
     * @param policy Immutable order-template policy.
     * @param intent Versioned desired position and stable stream identity.
     * @param delta Reconciled order side and positive quantity.
     * @return A candidate matching the target delta, or the template's diagnostic.
     */
    template <typename Policy>
        requires requires(const Policy &policy, const PositionTargetIntent &intent,
                          const TargetOrderDelta &delta) {
            { policy.create(intent, delta) }
              -> std::same_as<Result<TargetOrderCandidate, TargetOrderTemplateError>>;
        }
    [[nodiscard]] Result<TargetOrderCandidate, TargetOrderTemplateError> create_target_order_candidate(
            const Policy &policy, const PositionTargetIntent &intent, const TargetOrderDelta &delta) {
        using Outcome = Result<TargetOrderCandidate, TargetOrderTemplateError>;
        const auto proposed = policy.create(intent, delta);
        if (!proposed) {
            return Outcome::failure(proposed.error());
        }
        const auto valid = validate_target_order_candidate(intent, delta, proposed.value());
        if (!valid) {
            return Outcome::failure(valid.error());
        }
        return Outcome::success(proposed.value());
    }

    /**
     * @brief Explicit market-order template for position-target deltas.
     *
     * This default chooses no universal execution profile. The caller must
     * supply a run-configured profile ID and explicit order validity.
     */
    class MarketTargetOrderTemplate {
    public:
        /**
         * @brief Creates a market template with explicit validity and execution profile.
         * @param validity Order time-in-force; `Unresolved` is permitted for run resolution.
         * @param profile_id Nonzero ID for the execution model selected by the run.
         * @return Template or a diagnostic for invalid configuration.
         */
        [[nodiscard]] static constexpr Result<MarketTargetOrderTemplate, TargetOrderTemplateError> make(
                const OrderValidity validity, const ExecutionProfileId profile_id) noexcept {
            if (!validity.is_well_formed()) {
                return Result<MarketTargetOrderTemplate, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidOrderValidity);
            }
            if (profile_id.value() == 0) {
                return Result<MarketTargetOrderTemplate, TargetOrderTemplateError>::failure(
                        TargetOrderTemplateError::InvalidExecutionProfile);
            }
            return Result<MarketTargetOrderTemplate, TargetOrderTemplateError>::success(
                    MarketTargetOrderTemplate{validity, profile_id});
        }

        /**
         * @brief Builds a market request matching the supplied target delta.
         * @param intent Versioned desired position and stable stream identity.
         * @param delta Required buy or sell change returned by reconciliation.
         * @return Candidate or an error when the target, delta, or request is invalid.
         */
        [[nodiscard]] constexpr Result<TargetOrderCandidate, TargetOrderTemplateError> create(
                const PositionTargetIntent &intent, const TargetOrderDelta &delta) const noexcept {
            using Outcome = Result<TargetOrderCandidate, TargetOrderTemplateError>;
            const auto &target = intent.target;
            const bool valid_direction = target.direction == PositionSide::Flat ||
                                         target.direction == PositionSide::Long ||
                                         target.direction == PositionSide::Short;
            const bool valid_size = target.direction == PositionSide::Flat
                                            ? target.magnitude.scaled_units() == 0
                                            : target.magnitude.scaled_units() != 0;
            if (!valid_direction || !valid_size) {
                return Outcome::failure(TargetOrderTemplateError::InvalidTarget);
            }
            if (delta.quantity.scaled_units() == 0) {
                return Outcome::failure(TargetOrderTemplateError::InvalidDelta);
            }
            const auto request = OrderRequest::market(target.instrument_id, delta.side, delta.quantity, validity_);
            if (!request) {
                return Outcome::failure(TargetOrderTemplateError::InvalidDelta);
            }
            return TargetOrderCandidate::make(*request, profile_id_, intent.key, intent.revision);
        }

    private:
        constexpr MarketTargetOrderTemplate(const OrderValidity validity,
                                            const ExecutionProfileId profile_id) noexcept
            : validity_{validity}, profile_id_{profile_id} {}

        OrderValidity validity_;
        ExecutionProfileId profile_id_;
    };

    static_assert(sizeof(ExecutionProfileId) == sizeof(std::uint32_t));
    static_assert(std::is_trivially_copyable_v<ExecutionProfileId>);
    static_assert(sizeof(TargetOrderCandidate) <= 128);
    static_assert(std::is_trivially_copyable_v<TargetOrderCandidate>);

} // namespace orvyquant

#endif
