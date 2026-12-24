#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace orvyquant {

    namespace {

        class MutationGuard {
        public:
            explicit MutationGuard(volatile bool &active) noexcept : active_{active} {
                active_ = true;
            }

            MutationGuard(const MutationGuard &) = delete;
            MutationGuard &operator=(const MutationGuard &) = delete;
            MutationGuard(MutationGuard &&) = delete;
            MutationGuard &operator=(MutationGuard &&) = delete;

            ~MutationGuard() {
                active_ = false;
            }

        private:
            volatile bool &active_;
        };

    } // namespace

    ReplayScheduler::~ReplayScheduler() noexcept {
        mutation_active_ = true;
        // Release storage while every member is still alive and mutations are blocked.
        std::vector<PendingEvent>{}.swap(pending_);
    }

    Result<void, ReplayScheduleError> ReplayScheduler::reserve_pending(const std::size_t capacity) {
        using Outcome = Result<void, ReplayScheduleError>;
        if (mutation_active_) {
            return Outcome::failure(ReplayScheduleError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        pending_.reserve(capacity);
        return Outcome::success();
    }

    Result<void, ReplayScheduleError> ReplayScheduler::reserve_pending_additional(
            const std::size_t additional) {
        using Outcome = Result<void, ReplayScheduleError>;
        if (mutation_active_) {
            return Outcome::failure(ReplayScheduleError::MutationInProgress);
        }
        if (additional > pending_.max_size() - pending_.size()) {
            throw std::length_error("replay pending capacity exceeds vector maximum size");
        }
        const MutationGuard guard{mutation_active_};
        pending_.reserve(pending_.size() + additional);
        return Outcome::success();
    }

    Result<std::size_t, ReplayScheduleError> ReplayScheduler::remove_pending_if_impl(
            const void *predicate,
            bool (*matches)(const void *, const ReplayEvent &) noexcept) {
        using Outcome = Result<std::size_t, ReplayScheduleError>;
        if (mutation_active_) {
            return Outcome::failure(ReplayScheduleError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        std::size_t removed = 0;
        const auto first_removed = std::ranges::remove_if(
                pending_, [&](const PendingEvent &pending) noexcept {
                    if (!matches(predicate, pending.event)) {
                        return false;
                    }
                    ++removed;
                    return true;
                });
        pending_.erase(first_removed.begin(), first_removed.end());
        if (removed != 0) {
            std::ranges::make_heap(pending_, Later{});
        }
        return Outcome::success(removed);
    }

    Result<void, ReplayScheduleError> ReplayScheduler::schedule(const ReplayEvent &event) {
        return schedule_impl(event, std::nullopt);
    }

    Result<void, ReplayScheduleError> ReplayScheduler::schedule(
            const ReplayEvent &event, const ReplayFeedPosition source) {
        return schedule_impl(event, source);
    }

    Result<void, ReplayScheduleError> ReplayScheduler::schedule_impl(
            const ReplayEvent &event, const std::optional<ReplayFeedPosition> source) {
        static_assert(std::is_nothrow_copy_constructible_v<ReplayEvent>);
        static_assert(std::is_nothrow_move_assignable_v<PendingEvent>);
        static_assert(std::is_nothrow_move_constructible_v<PendingEvent>);

        using Outcome = Result<void, ReplayScheduleError>;
        if (mutation_active_) {
            return Outcome::failure(ReplayScheduleError::MutationInProgress);
        }
        if (now_ && event.available_at() < *now_) {
            return Outcome::failure(ReplayScheduleError::BeforeCurrentTime);
        }
        const MutationGuard guard{mutation_active_};
        pending_.emplace_back(event, source, next_sequence_);
        std::ranges::push_heap(pending_, Later{});
        if (next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            compact_sequences();
        } else {
            ++next_sequence_;
        }
        return Outcome::success();
    }

    std::optional<ReplayEvent> ReplayScheduler::pop_next() noexcept {
        auto scheduled = pop_next_with_source();
        if (!scheduled) {
            return std::nullopt;
        }
        return scheduled->event;
    }

    std::optional<ScheduledReplayEvent> ReplayScheduler::pop_next_with_source() noexcept {
        if (mutation_active_ || pending_.empty()) {
            return std::nullopt;
        }
        const MutationGuard guard{mutation_active_};
        std::ranges::pop_heap(pending_, Later{});
        const auto &[event, source, sequence] = pending_.back();
        static_cast<void>(sequence);
        const ScheduledReplayEvent scheduled{.event = event, .source = source};
        pending_.pop_back();
        if (pending_.empty()) {
            next_sequence_ = 0;
        }
        now_ = scheduled.event.available_at();
        return scheduled;
    }

    void ReplayScheduler::compact_sequences() noexcept {
        // The final element comes first in delivery order, including FIFO ties.
        std::ranges::sort_heap(pending_, Later{});
        next_sequence_ = static_cast<std::uint64_t>(pending_.size());
        auto sequence = next_sequence_;
        for (auto &entry : pending_) {
            entry.sequence = --sequence;
        }
        std::ranges::make_heap(pending_, Later{});
    }

} // namespace orvyquant
