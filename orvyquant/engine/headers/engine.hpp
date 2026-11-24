#ifndef ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP
#define ORVYQUANT_ENGINE_HEADERS_ENGINE_HPP

#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"

#include <concepts>
#include <cstddef>
#include <functional>
#include <ranges>
#include <utility>

namespace orvyquant {

    /// Dispatches events in caller-supplied order. The caller schedules their delivery.
    template <std::ranges::input_range Events, typename Handler>
        requires std::invocable<Handler&, std::ranges::range_reference_t<Events>>
    void replay(Events&& events, Handler&& handle_event) {
        for (auto&& event : events) {
            std::invoke(handle_event, std::forward<decltype(event)>(event));
        }
    }

    /// Lets a replay handler schedule follow-up events on the same simulation clock.
    class ReplayContext {
    public:
        /// Borrows the scheduler for the lifetime of this context.
        explicit ReplayContext(ReplayScheduler& scheduler) noexcept : scheduler_{scheduler} {}
        ReplayContext(const ReplayContext&) = delete;
        ReplayContext& operator=(const ReplayContext&) = delete;

        /**
         * @brief Schedules a follow-up at its availability time.
         * @param event Event to copy. Keep it alive and unchanged until the call returns.
         * @return Success or the scheduler's rejection. The handler decides how to respond.
         * @throws std::bad_alloc If pending storage cannot be allocated.
         * @throws std::length_error If pending storage cannot grow beyond its limit.
         */
        [[nodiscard]] Result<void, ReplayScheduleError> schedule(const ReplayEvent& event) const {
            return scheduler_.schedule(event);
        }

    private:
        ReplayScheduler& scheduler_;
    };

    /**
     * @brief Delivers one historical feed and generated events in availability order.
     * @param events Single-pass range of `ReplayEvent` values in nondecreasing
     *               availability order. Keep the input valid and unchanged during the run.
     * @param handle_event Called with the delivered event and a scheduling context.
     *                     Both references are borrowed for that callback only.
     * @param pending_capacity Initial reservation for pending events.
     * @return Success after the input and queue are exhausted, or
     *         `BeforeCurrentTime` at the first out-of-order historical event.
     *
     * Already-queued follow-ups win ties with historical events. Historical
     * ties retain source order. Follow-ups created for the current time are
     * delivered before advancing the input. After the input ends, queued
     * follow-ups still run. Input, allocation, and handler exceptions
     * propagate. On an error or exception, earlier handler effects remain.
     */
    template <std::ranges::input_range Events, typename Handler>
        requires std::same_as<std::ranges::range_value_t<Events>, ReplayEvent> &&
                 std::convertible_to<std::ranges::range_reference_t<Events>, const ReplayEvent&> &&
                 std::invocable<Handler&, const ReplayEvent&, const ReplayContext&>
    [[nodiscard]] Result<void, ReplayScheduleError> replay_scheduled(
        Events&& events, Handler&& handle_event, const std::size_t pending_capacity = 0) {
        using Outcome = Result<void, ReplayScheduleError>;
        ReplayScheduler scheduler;
        if (const auto reserved = scheduler.reserve_pending(pending_capacity); !reserved) {
            return reserved;
        }

        const ReplayContext context{scheduler};
        const auto deliver_through = [&](const MarketTimestamp limit) {
            auto next_time = scheduler.next_available_at();
            while (next_time && *next_time <= limit) {
                const auto next = scheduler.pop_next();
                std::invoke(handle_event, *next, context);
                next_time = scheduler.next_available_at();
            }
        };

        auto row = std::ranges::begin(events);
        const auto end = std::ranges::end(events);
        for (; row != end; ++row) {
            // A temporary feed proxy may own the event it exposes.
            auto&& entry = *row;
            const ReplayEvent& historical = std::forward<decltype(entry)>(entry);
            const auto historical_time = historical.available_at();
            if (const auto now = scheduler.now(); now && historical_time < *now) {
                return Outcome::failure(ReplayScheduleError::BeforeCurrentTime);
            }

            deliver_through(historical_time);
            if (const auto queued = scheduler.schedule(historical); !queued) {
                return queued;
            }
            deliver_through(historical_time);
        }

        while (const auto next = scheduler.pop_next()) {
            std::invoke(handle_event, *next, context);
        }
        return Outcome::success();
    }

}  // namespace orvyquant

#endif
