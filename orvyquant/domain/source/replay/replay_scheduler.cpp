#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"

#include <algorithm>
#include <limits>
#include <type_traits>

namespace orvyquant {

    namespace {

        class MutationGuard {
        public:
            explicit MutationGuard(volatile bool& active) noexcept : active_{active} {
                active_ = true;
            }

            MutationGuard(const MutationGuard&) = delete;
            MutationGuard& operator=(const MutationGuard&) = delete;

            ~MutationGuard() {
                active_ = false;
            }

        private:
            volatile bool& active_;
        };

    }  // namespace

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

    Result<void, ReplayScheduleError> ReplayScheduler::schedule(const ReplayEvent& event) {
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
        pending_.emplace_back(event, next_sequence_);
        std::ranges::push_heap(pending_, Later{});
        if (next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            compact_sequences();
        } else {
            ++next_sequence_;
        }
        return Outcome::success();
    }

    std::optional<ReplayEvent> ReplayScheduler::pop_next() noexcept {
        if (mutation_active_ || pending_.empty()) {
            return std::nullopt;
        }
        const MutationGuard guard{mutation_active_};
        std::ranges::pop_heap(pending_, Later{});
        const auto event = pending_.back().event;
        pending_.pop_back();
        if (pending_.empty()) {
            next_sequence_ = 0;
        }
        now_ = event.available_at();
        return event;
    }

    void ReplayScheduler::compact_sequences() noexcept {
        // The final element comes first in delivery order, including FIFO ties.
        std::ranges::sort_heap(pending_, Later{});
        next_sequence_ = static_cast<std::uint64_t>(pending_.size());
        auto sequence = next_sequence_;
        for (auto& entry : pending_) {
            entry.sequence = --sequence;
        }
        std::ranges::make_heap(pending_, Later{});
    }

}  // namespace orvyquant
