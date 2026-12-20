#ifndef ORVYQUANT_DOMAIN_POSITION_TARGET_REGISTRY_HPP
#define ORVYQUANT_DOMAIN_POSITION_TARGET_REGISTRY_HPP

#include "orvyquant/domain/headers/orders/order_intent.hpp"

#include <cstdint>
#include <map>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Failure reasons for recording or querying persistent position targets.
    enum class PositionTargetRegistryError : std::uint8_t {
        RunEnded,          ///< The registry is closed for this simulation run.
        InvalidIdentity,   ///< A caller bypassed key factories and supplied a zero ID.
        InvalidRevision,   ///< Revision zero is reserved and cannot be recorded.
        InvalidTiming,     ///< Directly constructed timestamps violate availability ordering.
        InvalidTarget,     ///< Directly constructed direction and quantity are inconsistent.
        RevisionConflict,  ///< A known revision was reused with different event content.
        StaleRevision,     ///< An unseen revision is older than the latest accepted revision.
        AllocationFailure, ///< Storage allocation failed; registry state is unchanged.
    };

    /// Result of submitting a new revision or an exact retry.
    enum class PositionTargetRegistryDisposition : std::uint8_t {
        Accepted,  ///< A new, higher revision was recorded.
        Duplicate, ///< An identical previously recorded revision was a no-op.
    };

    /// A versioned cancellation of a persistent position-target stream.
    struct PositionTargetCancellation {
        PositionTargetKey key;   ///< Target stream being canceled.
        IntentRevision revision; ///< Caller-assigned revision, higher than prior revisions.
        IntentTimes timing;      ///< Knowledge and effective time of cancellation.

        /**
         * @brief Constructs a versioned cancellation event.
         * @param target_key Stable target identity.
         * @param target_revision Higher revision for the cancellation event.
         * @param cancellation_timing Knowledge and effective time.
         */
        constexpr PositionTargetCancellation(const PositionTargetKey &target_key,
                                             const IntentRevision target_revision,
                                             const IntentTimes cancellation_timing) noexcept
            : key{target_key}, revision{target_revision}, timing{cancellation_timing} {}

        friend constexpr bool operator==(const PositionTargetCancellation &,
                                         const PositionTargetCancellation &) noexcept = default;
    };

    /// Receipt for accepted target revisions and exact idempotent retries.
    struct PositionTargetRegistryReceipt {
        PositionTargetKey key;                         ///< Target stream whose revision was processed.
        IntentRevision revision;                       ///< Processed revision.
        PositionTargetRegistryDisposition disposition; ///< Whether it was new or an exact retry.

        constexpr PositionTargetRegistryReceipt(const PositionTargetKey &target_key,
                                                const IntentRevision target_revision,
                                                const PositionTargetRegistryDisposition result) noexcept
            : key{target_key}, revision{target_revision}, disposition{result} {}
    };

    /**
     * @brief Stores versioned position targets and resolves their state at replay time.
     *
     * Revisions are retained so a retry can be compared with the original
     * content, including after a newer revision has superseded it. New
     * revisions must increase strictly. Cancellation is a versioned event;
     * a later higher revision can explicitly establish new desired state.
     * Target expiry is exclusive. A lookup returns only the latest revision
     * whose knowledge and effective times have both arrived. This registry
     * belongs to one replay owner thread and is not thread-safe.
     */
    class PositionTargetRegistry {
    public:
        using Submission = Result<PositionTargetRegistryReceipt, PositionTargetRegistryError>;

        /**
         * @brief Records a validated position-target revision or exact retry.
         * @param intent Target identity, revision, desired state, and timing.
         * @return Accepted or duplicate receipt; rejected input leaves state unchanged.
         */
        [[nodiscard]] Submission submit(const PositionTargetIntent &intent) {
            if (ended_) {
                return Submission::failure(PositionTargetRegistryError::RunEnded);
            }
            if (!valid_key(intent.key)) {
                return Submission::failure(PositionTargetRegistryError::InvalidIdentity);
            }
            if (intent.revision.value() == 0) {
                return Submission::failure(PositionTargetRegistryError::InvalidRevision);
            }
            if (!valid_timing(intent.timing.times, intent.timing.expires_at)) {
                return Submission::failure(PositionTargetRegistryError::InvalidTiming);
            }
            if (!valid_target(intent.target)) {
                return Submission::failure(PositionTargetRegistryError::InvalidTarget);
            }
            return record_revision(intent.key, intent.revision, intent.timing.times,
                                   intent.target, intent.timing.expires_at);
        }

        /**
         * @brief Records a versioned cancellation or exact retry.
         * @param cancellation Target identity, cancellation revision, and timing.
         * @return Accepted or duplicate receipt; rejected input leaves state unchanged.
         */
        [[nodiscard]] Submission cancel(const PositionTargetCancellation &cancellation) {
            if (ended_) {
                return Submission::failure(PositionTargetRegistryError::RunEnded);
            }
            if (!valid_key(cancellation.key)) {
                return Submission::failure(PositionTargetRegistryError::InvalidIdentity);
            }
            if (cancellation.revision.value() == 0) {
                return Submission::failure(PositionTargetRegistryError::InvalidRevision);
            }
            if (!valid_timing(cancellation.timing, std::nullopt)) {
                return Submission::failure(PositionTargetRegistryError::InvalidTiming);
            }
            return record_revision(cancellation.key, cancellation.revision, cancellation.timing,
                                   std::nullopt, std::nullopt);
        }

        /**
         * @brief Resolves the target state visible and effective at `as_of`.
         * @param key Producer- and owner-scoped target identity.
         * @param as_of Current simulated time; no future-known revision is exposed.
         * @return Active target state, or empty if absent, canceled, expired, or run-ended.
         */
        [[nodiscard]] std::optional<PositionTargetIntent> active_target(
                const PositionTargetKey &key, const MarketTimestamp as_of) const noexcept {
            if (ended_) {
                return std::nullopt;
            }
            const auto found = revisions_.find(key);
            if (found == revisions_.end()) {
                return std::nullopt;
            }

            const RevisionRecord *visible{};
            for (const auto &record : found->second) {
                if (record.timing.known_at <= as_of && record.timing.effective_at <= as_of) {
                    visible = &record;
                }
            }
            if (visible == nullptr || !visible->target ||
                (visible->expires_at && as_of >= *visible->expires_at)) {
                return std::nullopt;
            }
            return PositionTargetIntent{key, visible->revision,
                                        TargetIntentTiming{.times = visible->timing, .expires_at = visible->expires_at},
                                        *visible->target};
        }

        /// Ends the run and releases all retained target and retry history.
        void end_run() noexcept {
            revisions_.clear();
            ended_ = true;
        }

        /// Returns whether `end_run()` has closed this registry.
        [[nodiscard]] bool is_ended() const noexcept { return ended_; }

    private:
        struct RevisionRecord {
            IntentRevision revision;
            IntentTimes timing;
            std::optional<PositionTarget> target; ///< Empty means this revision cancels the target.
            std::optional<MarketTimestamp> expires_at;

            friend constexpr bool operator==(const RevisionRecord &, const RevisionRecord &) noexcept = default;
        };

        using History = std::vector<RevisionRecord>;
        static_assert(std::is_trivially_copyable_v<RevisionRecord>);

        [[nodiscard]] static constexpr bool valid_key(const PositionTargetKey &key) noexcept {
            return key.producer != IntentProducerId{} && key.owner.value() != 0 &&
                   key.target != PositionTargetId{};
        }

        [[nodiscard]] static constexpr bool valid_timing(
                const IntentTimes timing, const std::optional<MarketTimestamp> expiry) noexcept {
            return timing.effective_at >= timing.known_at && (!expiry || *expiry > timing.effective_at);
        }

        [[nodiscard]] static constexpr bool valid_target(const PositionTarget &target) noexcept {
            const bool valid_direction = target.direction == PositionSide::Flat ||
                                         target.direction == PositionSide::Long ||
                                         target.direction == PositionSide::Short;
            const bool valid_magnitude = target.direction == PositionSide::Flat
                                                 ? target.magnitude.scaled_units() == 0
                                                 : target.magnitude.scaled_units() != 0;
            return valid_direction && valid_magnitude;
        }

        [[nodiscard]] Submission record_revision(
                const PositionTargetKey &key, const IntentRevision revision,
                const IntentTimes timing, const std::optional<PositionTarget> &target,
                const std::optional<MarketTimestamp> expiry) {
            const RevisionRecord proposed{.revision = revision, .timing = timing, .target = target, .expires_at = expiry};
            auto found = revisions_.find(key);
            if (found != revisions_.end()) {
                auto &history = found->second;
                for (const auto &record : history) {
                    if (record.revision == revision) {
                        if (record == proposed) {
                            return Submission::success(
                                    PositionTargetRegistryReceipt{
                                            key, revision, PositionTargetRegistryDisposition::Duplicate});
                        }
                        return Submission::failure(PositionTargetRegistryError::RevisionConflict);
                    }
                }
                if (!history.empty() && revision < history.back().revision) {
                    return Submission::failure(PositionTargetRegistryError::StaleRevision);
                }
                if (!history.empty() && revision == history.back().revision) {
                    return Submission::failure(PositionTargetRegistryError::RevisionConflict);
                }
                try {
                    history.push_back(proposed);
                } catch (const std::bad_alloc &) {
                    return Submission::failure(PositionTargetRegistryError::AllocationFailure);
                }
            } else {
                History history;
                try {
                    history.push_back(proposed);
                    revisions_.emplace(key, std::move(history));
                } catch (const std::bad_alloc &) {
                    return Submission::failure(PositionTargetRegistryError::AllocationFailure);
                }
            }
            return Submission::success(
                    PositionTargetRegistryReceipt{key, revision,
                                                  PositionTargetRegistryDisposition::Accepted});
        }

        std::map<PositionTargetKey, History> revisions_;
        bool ended_{};
    };

    static_assert(sizeof(PositionTargetRegistryError) == sizeof(std::uint8_t));
    static_assert(sizeof(PositionTargetRegistryDisposition) == sizeof(std::uint8_t));
    static_assert(std::is_trivially_copyable_v<PositionTargetCancellation>);
    static_assert(std::is_trivially_copyable_v<PositionTargetRegistryReceipt>);

} // namespace orvyquant

#endif
