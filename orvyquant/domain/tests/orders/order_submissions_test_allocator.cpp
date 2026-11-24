#include "orvyquant/domain/tests/orders/order_submissions_test_allocator.hpp"

#include <cstdlib>
#include <new>
#include <optional>
#include <utility>

namespace {

    struct AllocationAction {
        std::size_t remaining;
        void (*hook)(void*);
        void* context;
        bool fail;
    };

    std::optional<AllocationAction> allocation_action;

    struct DeallocationAction {
        void (*hook)(void*) noexcept;
        void* context;
    };

    std::optional<DeallocationAction> deallocation_action;

    void release(void* storage) noexcept {
        if (storage && deallocation_action) {
            const auto action = *std::exchange(deallocation_action, std::nullopt);
            action.hook(action.context);
        }
        std::free(storage);
    }

}  // namespace

namespace orvyquant::test {

    void fail_allocation_after(const std::size_t successful_allocations) noexcept {
        allocation_action = AllocationAction{successful_allocations, nullptr, nullptr, true};
    }

    void hook_allocation_after(const std::size_t successful_allocations, void (*hook)(void*),
                               void* context, const bool fail) noexcept {
        allocation_action = AllocationAction{successful_allocations, hook, context, fail};
    }

    void fail_next_allocation() noexcept {
        fail_allocation_after(0);
    }

    bool clear_allocation_fault() noexcept {
        return std::exchange(allocation_action, std::nullopt).has_value();
    }

    void hook_next_deallocation(void (*hook)(void*) noexcept, void* context) noexcept {
        deallocation_action = DeallocationAction{hook, context};
    }

    bool clear_deallocation_hook() noexcept {
        return std::exchange(deallocation_action, std::nullopt).has_value();
    }

}  // namespace orvyquant::test

void* operator new(const std::size_t size) {
    if (allocation_action) {
        if (allocation_action->remaining == 0) {
            const auto action = *std::exchange(allocation_action, std::nullopt);
            if (action.hook) {
                action.hook(action.context);
            }
            if (action.fail) {
                throw std::bad_alloc{};
            }
        } else {
            --allocation_action->remaining;
        }
    }
    if (void* const storage = std::malloc(size == 0 ? 1 : size)) {
        return storage;
    }
    throw std::bad_alloc{};
}

void operator delete(void* storage) noexcept {
    release(storage);
}

void operator delete(void* storage, std::size_t) noexcept {
    release(storage);
}
