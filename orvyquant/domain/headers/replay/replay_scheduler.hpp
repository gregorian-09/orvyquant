#ifndef ORVYQUANT_DOMAIN_REPLAY_SCHEDULER_HPP
#define ORVYQUANT_DOMAIN_REPLAY_SCHEDULER_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/replay/replay_feed.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// An event popped from the scheduler with its historical source, if any.
    struct ScheduledReplayEvent {
        ReplayEvent event;
        std::optional<ReplayFeedPosition> source;
    };

    /// Why a replay event was rejected by the scheduler.
    enum class ReplayScheduleError : std::uint8_t {
        BeforeCurrentTime,  ///< The event would precede the last delivered event.
        MutationInProgress, ///< A scheduler mutation is already active on the run thread.
        FeedMergeFailed,    ///< An input feed merge stopped; inspect its merge diagnostic.
        OutsideRunInterval, ///< Captured replay attempted work after the explicit run end.
    };

    /**
     * @brief Orders the pending events and tracks simulated time for one replay.
     *
     * Events are ordered by availability. Equal times preserve enqueue order,
     * including events enqueued at the current time. Enqueue feed events in
     * their documented source order when ties matter. Access the scheduler
     * on the thread that owns the simulation.
     */
    class ReplayScheduler {
    public:
        ReplayScheduler() = default;
        ~ReplayScheduler() noexcept;
        ReplayScheduler(const ReplayScheduler &) = delete;
        ReplayScheduler &operator=(const ReplayScheduler &) = delete;
        ReplayScheduler(ReplayScheduler &&) = delete;
        ReplayScheduler &operator=(ReplayScheduler &&) = delete;

        /**
         * @brief Reserves storage for at least `capacity` pending events.
         * @param capacity Total pending event capacity to reserve.
         * @return Success, or `MutationInProgress` for a reentrant call.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If `capacity` exceeds the storage limit.
         *
         * The scheduler retains capacity until destruction. Reserving leaves
         * the queued events and simulated time unchanged, including on failure.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> reserve_pending(std::size_t capacity);

        /**
         * @brief Reserves room for additional events while preserving the current queue.
         * @param additional Number of new events to fit without reallocation.
         * @return Success, or `MutationInProgress` for a reentrant call.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If the resulting capacity exceeds the storage limit.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> reserve_pending_additional(
                std::size_t additional);

        /**
         * @brief Removes pending events selected by a nonthrowing predicate.
         * @param predicate Predicate called with each pending event.
         * @return Number removed, or `MutationInProgress` if the queue is active.
         *
         * The remaining events preserve their enqueue sequence for equal times.
         * This is intended for rolling back a transaction that already queued
         * events but has not returned control to the replay loop.
         */
        template <typename Predicate>
            requires std::is_nothrow_invocable_r_v<bool, const Predicate &, const ReplayEvent &>
        [[nodiscard]] Result<std::size_t, ReplayScheduleError>
        remove_pending_if(const Predicate &predicate) {
            using PredicateType = std::remove_reference_t<Predicate>;
            if constexpr (std::is_function_v<PredicateType>) {
                using StoredPredicate = std::add_pointer_t<PredicateType>;
                const StoredPredicate stored_predicate = std::addressof(predicate);
                const auto invoke_predicate = [](const void *state,
                                                 const ReplayEvent &event) noexcept {
                    return std::invoke(*static_cast<const StoredPredicate *>(state), event);
                };
                return remove_pending_if_impl(std::addressof(stored_predicate), invoke_predicate);
            } else {
                using StoredPredicate = PredicateType;
                const auto invoke_predicate = [](const void *state,
                                                 const ReplayEvent &event) noexcept {
                    return std::invoke(*static_cast<const StoredPredicate *>(state), event);
                };
                return remove_pending_if_impl(std::addressof(predicate), invoke_predicate);
            }
        }

        /**
         * @brief Copies an event into the pending sequence.
         * @param event Validated event to enqueue. Keep it alive and unchanged
         *              until this call returns, including during allocation callbacks.
         *              Keep any arrays borrowed by a `DepthFrame` valid and
         *              unchanged until the queued copy has been delivered.
         * @return Success, or an error for a past event or reentrant mutation.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If pending storage cannot grow beyond its limit.
         *
         * Scheduling allocates only when the queue must grow. It leaves simulated
         * time unchanged. Failure leaves the pending sequence unchanged.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> schedule(const ReplayEvent &event);

        /**
         * @brief Copies a historical feed event with its source row metadata.
         * @param event Validated historical event to enqueue.
         * @param source Feed ID and zero-based row position assigned by the run.
         * @return Success, or the same time and reentrancy errors as `schedule(event)`.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If pending storage cannot grow beyond its limit.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> schedule(
                const ReplayEvent &event, ReplayFeedPosition source);

        /// Returns the next availability time, or `std::nullopt` if empty or mutating.
        [[nodiscard]] std::optional<MarketTimestamp> next_available_at() const noexcept {
            if (mutation_active_ || pending_.empty()) {
                return std::nullopt;
            }
            return pending_.front().event.available_at();
        }

        /**
         * @brief Removes the next event and advances simulated time to its availability.
         * @return The next event, or `std::nullopt` if empty or called reentrantly.
         *
         * Popping keeps the pending storage available for subsequent events.
         */
        [[nodiscard]] std::optional<ReplayEvent> pop_next() noexcept;

        /// Pops the next event and returns its historical source metadata, if present.
        [[nodiscard]] std::optional<ScheduledReplayEvent> pop_next_with_source() noexcept;

        /// Returns the last popped event's availability, or `std::nullopt` before the first pop.
        [[nodiscard]] std::optional<MarketTimestamp> now() const noexcept {
            return now_;
        }

    private:
        [[nodiscard]] Result<void, ReplayScheduleError> schedule_impl(
                const ReplayEvent &event, std::optional<ReplayFeedPosition> source);
        [[nodiscard]] Result<std::size_t, ReplayScheduleError> remove_pending_if_impl(
                const void *predicate,
                bool (*matches)(const void *, const ReplayEvent &) noexcept);

        struct PendingEvent {
            ReplayEvent event;
            std::optional<ReplayFeedPosition> source;
            std::uint64_t sequence{};
        };

        struct Later {
            bool operator()(const PendingEvent &left, const PendingEvent &right) const noexcept {
                const auto &[left_event, left_source, left_sequence] = left;
                const auto &[right_event, right_source, right_sequence] = right;
                static_cast<void>(left_source);
                static_cast<void>(right_source);
                if (left_event.available_at() == right_event.available_at()) {
                    return left_sequence > right_sequence;
                }
                return left_event.available_at() > right_event.available_at();
            }
        };

        void compact_sequences() noexcept;

        std::vector<PendingEvent> pending_;
        std::optional<MarketTimestamp> now_;
        std::uint64_t next_sequence_{0};
        // Keep guard writes visible to allocation and deallocation callbacks, including at destruction.
        volatile bool mutation_active_{false};
    };

} // namespace orvyquant

#endif
