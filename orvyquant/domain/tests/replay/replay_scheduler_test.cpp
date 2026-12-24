#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"
#include "orvyquant/domain/tests/orders/order_submissions_test_allocator.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>
#include <variant>

namespace {

    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketEvent;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderSubmissionId;
    using orvyquant::OrderSubmitterId;
    using orvyquant::OrderUpdate;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::ReplayEvent;
    using orvyquant::ReplayFeedId;
    using orvyquant::ReplayFeedPosition;
    using orvyquant::ReplayScheduleError;
    using orvyquant::ReplayScheduler;
    using orvyquant::WorkingOrder;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{42};
    constexpr MarketTimestamp opened{9h + 30min};

    constexpr ReplayEvent observation(const MarketTimestamp observed, const MarketTimestamp available,
                                       const std::int64_t price_units) {
        const MarketEvent payload{
            .timestamp = observed,
            .price = Price::from_scaled_units(price_units).value(),
            .instrument_id = instrument,
        };
        return ReplayEvent::from_payload(payload, available).value();
    }

    bool pops_observation(ReplayScheduler& scheduler, const MarketTimestamp expected,
                          const std::int64_t expected_price) {
        const auto event = scheduler.pop_next();
        const auto* value = event ? std::get_if<MarketEvent>(&event->payload()) : nullptr;
        return value && value->price.scaled_units() == expected_price &&
               event->available_at() == expected && scheduler.now() == expected;
    }

    bool is_rollback_event(const ReplayEvent &event) noexcept {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        return market != nullptr && market->price.scaled_units() == 102;
    }

    bool delivers_by_availability_across_payload_types() {
        ReplayScheduler scheduler;
        constexpr OrderId order_id{1};
        constexpr auto qty = Quantity::from_scaled_units(1).value();
        constexpr auto request = OrderRequest::market(instrument, OrderSide::Buy, qty).value();
        constexpr auto order = WorkingOrder::from_accepted(order_id, request);
        constexpr OrderSubmissionId key{.sequence = 1, .submitter = OrderSubmitterId{1}};
        constexpr auto acknowledgment = OrderUpdate::from_order(key, order, opened + 1ms);
        constexpr auto fill = Fill::from_execution(ExecutionId{1}, order_id, instrument,
                                                   OrderSide::Buy, Price{}, qty, opened + 1500us).value();
        constexpr auto market = observation(opened, opened, 100);
        constexpr auto ack = ReplayEvent::from_payload(acknowledgment, opened + 2ms).value();
        constexpr auto report = ReplayEvent::from_payload(fill, opened + 5ms).value();
        if (scheduler.now() || scheduler.next_available_at() || scheduler.pop_next() ||
            !scheduler.schedule(report) || !scheduler.schedule(ack) || !scheduler.schedule(market) ||
            scheduler.now() || scheduler.next_available_at() != opened ||
            !pops_observation(scheduler, opened, 100) ||
            scheduler.next_available_at() != opened + 2ms || scheduler.now() != opened) {
            return false;
        }
        const auto second = scheduler.pop_next();
        const auto* delivered_ack = second ? std::get_if<OrderUpdate>(&second->payload()) : nullptr;
        if (!delivered_ack || delivered_ack->effective_at() != opened + 1ms ||
            scheduler.now() != opened + 2ms) {
            return false;
        }
        const auto third = scheduler.pop_next();
        const auto* delivered_fill = third ? std::get_if<Fill>(&third->payload()) : nullptr;
        return delivered_fill && *delivered_fill == fill && !scheduler.next_available_at() &&
               !scheduler.pop_next() &&
               scheduler.now() == opened + 5ms;
    }

    bool retains_fifo_for_ties_and_rejects_past_events() {
        ReplayScheduler scheduler;
        if (!scheduler.schedule(observation(opened + 1ms, opened + 1ms, 105)) ||
            !scheduler.schedule(observation(opened, opened, 101)) ||
            !scheduler.schedule(observation(opened - 1ms, opened, 102)) ||
            !pops_observation(scheduler, opened, 101)) {
            return false;
        }

        const auto past = scheduler.schedule(observation(opened - 1ns, opened - 1ns, 99));
        return !past && past.error() == ReplayScheduleError::BeforeCurrentTime &&
               scheduler.now() == opened &&
               scheduler.schedule(observation(opened, opened, 103)) &&
               pops_observation(scheduler, opened, 102) &&
               pops_observation(scheduler, opened, 103) &&
               pops_observation(scheduler, opened + 1ms, 105) &&
               !scheduler.pop_next() && scheduler.now() == opened + 1ms;
    }

    /**
     * @brief Removes a transaction's queued event and retains equal-time FIFO.
     * @return True when the selected event is absent and the others stay ordered.
     */
    bool removes_rolled_back_events_without_reordering_ties() {
        ReplayScheduler scheduler;
        if (!scheduler.schedule(observation(opened, opened, 101)) ||
            !scheduler.schedule(observation(opened, opened, 102)) ||
            !scheduler.schedule(observation(opened, opened, 103))) {
            return false;
        }
        const auto removed = scheduler.remove_pending_if(
                [](const ReplayEvent &event) noexcept {
                    const auto *market = std::get_if<MarketEvent>(&event.payload());
                    return market != nullptr && market->price.scaled_units() == 102;
                });
        return removed && removed.value() == 1U &&
               pops_observation(scheduler, opened, 101) &&
               pops_observation(scheduler, opened, 103) && !scheduler.pop_next();
    }

    /**
     * @brief Accepts a nonthrowing free function as the pending-event predicate.
     * @return True when the named function removes its matching event.
     */
    bool removes_pending_events_with_function_predicate() {
        ReplayScheduler scheduler;
        if (!scheduler.schedule(observation(opened, opened, 101)) ||
            !scheduler.schedule(observation(opened, opened, 102)) ||
            !scheduler.schedule(observation(opened, opened, 103))) {
            return false;
        }
        const auto removed = scheduler.remove_pending_if(is_rollback_event);
        return removed && removed.value() == 1U &&
               pops_observation(scheduler, opened, 101) &&
               pops_observation(scheduler, opened, 103) && !scheduler.pop_next();
    }

    bool compares_clock_limits_without_arithmetic() {
        ReplayScheduler scheduler;
        constexpr auto first = MarketTimestamp::min();
        constexpr auto last = MarketTimestamp::max();
        return scheduler.schedule(observation(last, last, 2)) &&
               scheduler.schedule(observation(first, first, 1)) &&
               pops_observation(scheduler, first, 1) &&
               pops_observation(scheduler, last, 2) &&
               !scheduler.pop_next() && scheduler.now() == last;
    }

    /**
     * @brief A scheduled historical event retains its originating feed and row.
     */
    bool preserves_historical_source_when_popping() {
        ReplayScheduler scheduler;
        const auto event = observation(opened, opened, 100);
        constexpr ReplayFeedPosition source{ReplayFeedId{3}, 17};
        if (!scheduler.schedule(event, source)) {
            return false;
        }
        const auto scheduled = scheduler.pop_next_with_source();
        const auto* market = scheduled ? std::get_if<MarketEvent>(&scheduled->event.payload()) : nullptr;
        if (!scheduled || !market || market->price.scaled_units() != 100 ||
            scheduled->event.available_at() != event.available_at() || scheduled->source != source ||
            scheduler.now() != opened) {
            return false;
        }
        if (!scheduler.schedule(observation(opened + 1ms, opened + 1ms, 101))) {
            return false;
        }
        const auto ordinary = scheduler.pop_next_with_source();
        return ordinary && !ordinary->source;
    }

    bool failed_enqueue_preserves_the_queue_and_clock() {
        ReplayScheduler scheduler;
        const auto previously_delivered = observation(opened, opened, 100);
        const auto queued = observation(opened + 2ms, opened + 2ms, 102);
        const auto retry = observation(opened + 1ms, opened + 1ms, 101);
        if (!scheduler.schedule(previously_delivered) || !pops_observation(scheduler, opened, 100) ||
            !scheduler.schedule(queued)) {
            return false;
        }
        struct Reentry {
            ReplayScheduler& scheduler;
            const ReplayEvent& event;
            bool blocked{false};
        };
        Reentry reentry{scheduler, queued};
        orvyquant::test::hook_allocation_after(0, [](void* context) {
            auto& state = *static_cast<Reentry*>(context);
            const auto result = state.scheduler.schedule(state.event);
            const auto reserve = state.scheduler.reserve_pending(32);
            state.blocked = !result && result.error() == ReplayScheduleError::MutationInProgress &&
                            !reserve && reserve.error() == ReplayScheduleError::MutationInProgress &&
                            !state.scheduler.next_available_at() && !state.scheduler.pop_next() &&
                            state.scheduler.now() == opened;
        }, &reentry, true);
        try {
            (void)scheduler.schedule(retry);
        } catch (const std::bad_alloc&) {
            return reentry.blocked && scheduler.now() == opened && scheduler.schedule(retry) &&
                   pops_observation(scheduler, opened + 1ms, 101) &&
                   pops_observation(scheduler, opened + 2ms, 102) && !scheduler.pop_next();
        }
        orvyquant::test::clear_allocation_fault();
        return false;
    }

    bool enqueue_owns_copy_after_return() {
        ReplayScheduler scheduler;
        {
            auto event = observation(opened + 1ms, opened + 1ms, 101);
            if (!scheduler.schedule(event)) {
                return false;
            }
            event = observation(opened - 1ms, opened - 1ms, 99);
        }
        return pops_observation(scheduler, opened + 1ms, 101) && !scheduler.pop_next();
    }

    bool reuses_reserved_storage_after_draining() {
        ReplayScheduler scheduler;
        if (!scheduler.reserve_pending(4) || scheduler.now()) {
            return false;
        }

        bool deallocated = false;
        orvyquant::test::hook_next_deallocation([](void* context) noexcept {
            *static_cast<bool*>(context) = true;
        }, &deallocated);
        orvyquant::test::fail_next_allocation();
        bool replayed = false;
        try {
            replayed = scheduler.schedule(observation(opened + 1ms, opened + 1ms, 103)) &&
                       scheduler.schedule(observation(opened, opened, 101)) &&
                       scheduler.schedule(observation(opened, opened, 102)) &&
                       pops_observation(scheduler, opened, 101) &&
                       pops_observation(scheduler, opened, 102) &&
                       pops_observation(scheduler, opened + 1ms, 103) &&
                       !scheduler.pop_next() &&
                       scheduler.schedule(observation(opened + 1ms, opened + 1ms, 104)) &&
                       pops_observation(scheduler, opened + 1ms, 104);
        } catch (const std::bad_alloc&) {
            replayed = false;
        }
        const bool allocation_fault_pending = orvyquant::test::clear_allocation_fault();
        const bool deallocation_hook_pending = orvyquant::test::clear_deallocation_hook();
        return replayed && allocation_fault_pending && deallocation_hook_pending && !deallocated;
    }

    bool reserve_failure_preserves_queued_events() {
        ReplayScheduler scheduler;
        if (!scheduler.schedule(observation(opened, opened, 100)) ||
            !pops_observation(scheduler, opened, 100) ||
            !scheduler.schedule(observation(opened + 1ms, opened + 1ms, 101)) ||
            !scheduler.schedule(observation(opened + 1ms, opened + 1ms, 102))) {
            return false;
        }

        orvyquant::test::fail_next_allocation();
        try {
            (void)scheduler.reserve_pending(4096);
        } catch (const std::bad_alloc&) {
            return scheduler.now() == opened && scheduler.reserve_pending(4096) &&
                   pops_observation(scheduler, opened + 1ms, 101) &&
                   pops_observation(scheduler, opened + 1ms, 102) && !scheduler.pop_next();
        }
        orvyquant::test::clear_allocation_fault();
        return false;
    }

    bool blocks_mutation_during_teardown() {
        const auto delivered = observation(opened, opened, 100);
        const auto pending = observation(opened + 1ms, opened + 1ms, 101);
        struct Reentry {
            ReplayScheduler* scheduler{};
            const ReplayEvent& event;
            bool blocked{false};
        };
        Reentry reentry{nullptr, pending};
        {
            ReplayScheduler scheduler;
            if (!scheduler.schedule(delivered) || !pops_observation(scheduler, opened, 100) ||
                !scheduler.schedule(pending)) {
                return false;
            }
            reentry.scheduler = &scheduler;
            orvyquant::test::hook_next_deallocation([](void* context) noexcept {
                auto& state = *static_cast<Reentry*>(context);
                const auto enqueue = state.scheduler->schedule(state.event);
                const auto reserve = state.scheduler->reserve_pending(32);
                state.blocked = !enqueue && enqueue.error() == ReplayScheduleError::MutationInProgress &&
                                !reserve && reserve.error() == ReplayScheduleError::MutationInProgress &&
                                !state.scheduler->pop_next() && state.scheduler->now() == opened;
            }, &reentry);
        }
        const bool hook_pending = orvyquant::test::clear_deallocation_hook();
        return !hook_pending && reentry.blocked;
    }

}  // namespace

int main() {
    if (!delivers_by_availability_across_payload_types() ||
        !retains_fifo_for_ties_and_rejects_past_events() ||
        !removes_rolled_back_events_without_reordering_ties() ||
        !removes_pending_events_with_function_predicate() ||
        !compares_clock_limits_without_arithmetic() ||
        !preserves_historical_source_when_popping()) {
        std::fputs("Replay scheduling broke delivery order or clock semantics\n", stderr);
        return 1;
    }
    if (!failed_enqueue_preserves_the_queue_and_clock()) {
        std::fputs("Failed enqueue or reentry changed replay state\n", stderr);
        return 1;
    }
    if (!enqueue_owns_copy_after_return()) {
        std::fputs("Queued event depended on the caller's event after scheduling\n", stderr);
        return 1;
    }
    if (!reuses_reserved_storage_after_draining() || !reserve_failure_preserves_queued_events() ||
        !blocks_mutation_during_teardown()) {
        std::fputs("Replay storage reuse or teardown mutation guard failed\n", stderr);
        return 1;
    }
}
