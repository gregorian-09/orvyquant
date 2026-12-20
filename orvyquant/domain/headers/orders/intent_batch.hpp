#ifndef ORVYQUANT_DOMAIN_INTENT_BATCH_HPP
#define ORVYQUANT_DOMAIN_INTENT_BATCH_HPP

#include "orvyquant/domain/headers/orders/order_intent.hpp"
#include "orvyquant/domain/headers/orders/portfolio_allocator.hpp"
#include "orvyquant/domain/headers/orders/portfolio_target_set.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <ranges>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Failure while collecting one callback's strategy, exit, and risk intents.
    enum class IntentBatchError : std::uint8_t {
        ConflictingIdentity, ///< An identity already in the batch was reused with different content.
        AllocationFailure,   ///< Storage failed; the batch remains unchanged.
    };

    /// Outcome of adding one intent to a callback batch.
    enum class IntentBatchDisposition : std::uint8_t {
        Added,     ///< A new intent was appended in callback invocation order.
        Duplicate, ///< An exact retry reused an existing entry without changing order.
    };

    /// One source intent collected before normalization, risk checks, or arbitration.
    using IntentBatchEntry = std::variant<DirectOrderIntent, PositionTargetIntent, PortfolioTargetSet>;

    /// Receipt identifies the stable position of an added or duplicate entry.
    struct IntentBatchReceipt {
        IntentBatchDisposition disposition; ///< Whether the intent was new or an exact retry.
        std::size_t index;                  ///< Existing or newly appended callback-order index.
    };

    static_assert(sizeof(IntentBatchError) == 1);
    static_assert(sizeof(IntentBatchDisposition) == 1);
    static_assert(std::is_trivially_copyable_v<IntentBatchReceipt>);
    static_assert(std::is_nothrow_move_constructible_v<IntentBatchEntry>);

    /**
     * @brief Collects one callback's direct intents and persistent targets in source order.
     *
     * Each producer invokes `add()` as its callback emits an intent. The first
     * occurrence retains its insertion position. Reusing an identity with the
     * same payload is an idempotent duplicate; reusing it with different
     * content is rejected. Collection does not normalize targets, submit
     * orders, assign IDs, or resolve conflicts between distinct identities.
     * This type belongs to the run's owner thread and is not thread-safe.
     */
    class IntentBatch {
    public:
        using Submission = Result<IntentBatchReceipt, IntentBatchError>;

        /**
         * @brief Adds a direct one-shot order intent or recognizes its exact retry.
         * @param intent Caller-keyed order instruction and replay timing.
         * @return Its stable batch index, a duplicate receipt, or a typed failure.
         */
        [[nodiscard]] Submission add(const DirectOrderIntent &intent) {
            return add_entry(intent);
        }

        /**
         * @brief Adds a position target revision or recognizes its exact retry.
         * @param intent Producer-scoped desired position and replay timing.
         * @return Its stable batch index, a duplicate receipt, or a typed failure.
         */
        [[nodiscard]] Submission add(const PositionTargetIntent &intent) {
            return add_entry(intent);
        }

        /**
         * @brief Adds a portfolio target-set revision or recognizes its exact retry.
         * @param target_set Versioned weights, values, and cash objectives.
         * @return Its stable batch index, a duplicate receipt, or a typed failure.
         */
        [[nodiscard]] Submission add(const PortfolioTargetSet &target_set) {
            return add_entry(target_set);
        }

        /// Returns the number of unique identities collected in this callback.
        [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
        /// Returns whether this callback produced no collected intents.
        [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
        /// Returns the callback-order entries as a read-only contiguous range.
        [[nodiscard]] const std::vector<IntentBatchEntry> &entries() const noexcept { return entries_; }

        /// Clears the batch before collecting intents for another callback.
        void clear() noexcept { entries_.clear(); }

    private:
        template <typename Intent>
        [[nodiscard]] Submission add_entry(const Intent &intent) {
            for (std::size_t index = 0; index < entries_.size(); ++index) {
                if (!same_identity(entries_.at(index), intent)) {
                    continue;
                }
                if (!same_content(entries_.at(index), intent)) {
                    return Submission::failure(IntentBatchError::ConflictingIdentity);
                }
                return Submission::success(IntentBatchReceipt{
                        .disposition = IntentBatchDisposition::Duplicate,
                        .index = index,
                });
            }

            try {
                IntentBatchEntry candidate{intent};
                entries_.push_back(std::move(candidate));
            } catch (const std::bad_alloc &) {
                return Submission::failure(IntentBatchError::AllocationFailure);
            }
            return Submission::success(IntentBatchReceipt{
                    .disposition = IntentBatchDisposition::Added,
                    .index = entries_.size() - 1U,
            });
        }

        template <typename Intent>
        [[nodiscard]] static bool same_identity(const IntentBatchEntry &existing,
                                                const Intent &candidate) noexcept {
            if constexpr (std::is_same_v<Intent, DirectOrderIntent>) {
                const auto *stored = std::get_if<DirectOrderIntent>(&existing);
                return stored != nullptr && stored->submission_id == candidate.submission_id;
            } else if constexpr (std::is_same_v<Intent, PositionTargetIntent>) {
                const auto *stored = std::get_if<PositionTargetIntent>(&existing);
                return stored != nullptr && stored->key == candidate.key &&
                       stored->revision == candidate.revision;
            } else {
                const auto *stored = std::get_if<PortfolioTargetSet>(&existing);
                return stored != nullptr && stored->key() == candidate.key() &&
                       stored->revision() == candidate.revision();
            }
        }

        template <typename Intent>
        [[nodiscard]] static bool same_content(const IntentBatchEntry &existing,
                                               const Intent &candidate) noexcept {
            if constexpr (std::is_same_v<Intent, DirectOrderIntent>) {
                const auto *stored = std::get_if<DirectOrderIntent>(&existing);
                return stored != nullptr && *stored == candidate;
            } else if constexpr (std::is_same_v<Intent, PositionTargetIntent>) {
                const auto *stored = std::get_if<PositionTargetIntent>(&existing);
                return stored != nullptr && *stored == candidate;
            } else {
                const auto *stored = std::get_if<PortfolioTargetSet>(&existing);
                if (stored == nullptr || stored->key() != candidate.key() ||
                    stored->revision() != candidate.revision() || stored->timing() != candidate.timing() ||
                    stored->components().size() != candidate.components().size()) {
                    return false;
                }
                for (std::size_t index = 0; index < stored->components().size(); ++index) {
                    if (!same_component(stored->components().at(index), candidate.components().at(index))) {
                        return false;
                    }
                }
                return true;
            }
        }

        [[nodiscard]] static bool same_component(const PortfolioTargetComponent &left,
                                                 const PortfolioTargetComponent &right) noexcept {
            if (left.index() != right.index()) {
                return false;
            }
            if (const auto *first = std::get_if<InstrumentPortfolioTarget>(&left)) {
                const auto *second = std::get_if<InstrumentPortfolioTarget>(&right);
                return second != nullptr && first->instrument_id == second->instrument_id &&
                       same_amount(first->amount, second->amount);
            }
            const auto *first = std::get_if<CashPortfolioTarget>(&left);
            const auto *second = std::get_if<CashPortfolioTarget>(&right);
            return first != nullptr && second != nullptr && first->currency_id == second->currency_id &&
                   same_amount(first->amount, second->amount);
        }

        [[nodiscard]] static bool same_amount(const std::variant<PortfolioWeight, Money> &left,
                                              const std::variant<PortfolioWeight, Money> &right) noexcept {
            if (left.index() != right.index()) {
                return false;
            }
            if (const auto *weight = std::get_if<PortfolioWeight>(&left)) {
                const auto *other = std::get_if<PortfolioWeight>(&right);
                return other != nullptr && *weight == *other;
            }
            const auto *money = std::get_if<Money>(&left);
            const auto *other = std::get_if<Money>(&right);
            return money != nullptr && other != nullptr && *money == *other;
        }

        std::vector<IntentBatchEntry> entries_;
    };

    /// Identity source retained when a desired position is normalized for reconciliation.
    using NormalizedTargetSource = std::variant<PositionTargetKey, PortfolioTargetSetKey>;

    /// Quantity-denominated objective with its originating target identity and revision.
    struct NormalizedPositionTarget {
        NormalizedTargetSource source; ///< Position stream or portfolio set that produced this target.
        IntentRevision revision;       ///< Source revision used to produce this objective.
        TargetIntentTiming timing;     ///< Source availability, effective time, and expiry.
        PositionTarget target;         ///< Desired signed position ready for quantity reconciliation.
    };

    /// Portfolio allocation targets normalized in source component order.
    struct NormalizedPortfolioTargets {
        PortfolioTargetSetKey source_key;                  ///< Target set that produced the normalized outputs.
        IntentRevision revision;                           ///< Source set revision.
        TargetIntentTiming timing;                         ///< Source set availability and validity interval.
        std::vector<NormalizedPositionTarget> positions;   ///< Instrument objectives in target-set order.
        std::vector<PortfolioCashAllocation> cash_targets; ///< Cash objectives in target-set order.
    };

    /**
     * @brief Wraps a position-target event without changing its identity or value.
     * @param intent Versioned producer-scoped position objective.
     * @return The normalized target or an error for malformed aggregate input.
     */
    [[nodiscard]] inline Result<NormalizedPositionTarget, IntentValidationError> normalize_position_target(
            const PositionTargetIntent &intent) noexcept {
        using Outcome = Result<NormalizedPositionTarget, IntentValidationError>;
        if (intent.key.producer == IntentProducerId{}) {
            return Outcome::failure(IntentValidationError::InvalidProducerId);
        }
        if (intent.key.owner.value() == 0) {
            return Outcome::failure(IntentValidationError::InvalidOwnerId);
        }
        if (intent.key.owner.kind() != TargetOwnerKind::Account &&
            intent.key.owner.kind() != TargetOwnerKind::Portfolio) {
            return Outcome::failure(IntentValidationError::InvalidOwnerId);
        }
        if (intent.key.target == PositionTargetId{}) {
            return Outcome::failure(IntentValidationError::InvalidTargetId);
        }
        if (intent.revision.value() == 0) {
            return Outcome::failure(IntentValidationError::InvalidRevision);
        }
        if (intent.timing.times.effective_at < intent.timing.times.known_at ||
            (intent.timing.expires_at && *intent.timing.expires_at <= intent.timing.times.effective_at)) {
            return Outcome::failure(IntentValidationError::InvalidTiming);
        }
        const auto &target = intent.target;
        const bool valid_direction = target.direction == PositionSide::Flat ||
                                     target.direction == PositionSide::Long ||
                                     target.direction == PositionSide::Short;
        const bool valid_magnitude = target.direction == PositionSide::Flat
                                             ? target.magnitude.scaled_units() == 0
                                             : target.magnitude.scaled_units() != 0;
        if (target.instrument_id == InstrumentId{} || !valid_direction || !valid_magnitude) {
            return Outcome::failure(IntentValidationError::InvalidTarget);
        }
        return Outcome::success(NormalizedPositionTarget{
                .source = intent.key,
                .revision = intent.revision,
                .timing = intent.timing,
                .target = intent.target,
        });
    }

    /**
     * @brief Normalizes an allocator result while retaining source order and identity.
     * @param target_set Versioned portfolio objective supplied to the allocator.
     * @param allocation Allocation proposal to verify and normalize.
     * @return Position and cash outputs in target-set component order, or a diagnostic.
     * @throws std::bad_alloc If the result vectors cannot allocate storage.
     */
    [[nodiscard]] inline Result<NormalizedPortfolioTargets, PortfolioAllocationError>
    normalize_portfolio_allocation(const PortfolioTargetSet &target_set,
                                   const PortfolioAllocationResult &allocation) {
        using Outcome = Result<NormalizedPortfolioTargets, PortfolioAllocationError>;
        const auto valid = validate_portfolio_allocation(target_set, allocation);
        if (!valid) {
            return Outcome::failure(valid.error());
        }

        NormalizedPortfolioTargets normalized{
                .source_key = target_set.key(),
                .revision = target_set.revision(),
                .timing = target_set.timing(),
                .positions = {},
                .cash_targets = {},
        };
        normalized.positions.reserve(std::ranges::count_if(
                target_set.components(), [](const PortfolioTargetComponent &component) {
                    return std::holds_alternative<InstrumentPortfolioTarget>(component);
                }));
        normalized.cash_targets.reserve(std::ranges::count_if(
                target_set.components(), [](const PortfolioTargetComponent &component) {
                    return std::holds_alternative<CashPortfolioTarget>(component);
                }));
        for (const auto &component : target_set.components()) {
            if (const auto *instrument = std::get_if<InstrumentPortfolioTarget>(&component)) {
                const auto position = std::ranges::find_if(
                        allocation.positions, [instrument](const PositionTarget &candidate) {
                            return candidate.instrument_id == instrument->instrument_id;
                        });
                if (position == allocation.positions.end()) {
                    return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
                }
                normalized.positions.push_back(NormalizedPositionTarget{
                        .source = target_set.key(),
                        .revision = target_set.revision(),
                        .timing = target_set.timing(),
                        .target = *position,
                });
                continue;
            }
            const auto &cash = std::get<CashPortfolioTarget>(component);
            const auto resolved = std::ranges::find_if(
                    allocation.cash_targets, [&cash](const PortfolioCashAllocation &candidate) {
                        return candidate.currency_id == cash.currency_id;
                    });
            if (resolved == allocation.cash_targets.end()) {
                return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
            }
            normalized.cash_targets.push_back(*resolved);
        }
        return Outcome::success(std::move(normalized));
    }

} // namespace orvyquant

#endif
