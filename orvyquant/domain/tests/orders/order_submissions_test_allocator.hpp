#ifndef ORVYQUANT_DOMAIN_TESTS_ORDERS_ORDER_SUBMISSIONS_TEST_ALLOCATOR_HPP
#define ORVYQUANT_DOMAIN_TESTS_ORDERS_ORDER_SUBMISSIONS_TEST_ALLOCATOR_HPP

#include <cstddef>

namespace orvyquant::test {

    void fail_allocation_after(std::size_t successful_allocations) noexcept;
    void hook_allocation_after(std::size_t successful_allocations, void (*hook)(void*),
                               void* context, bool fail) noexcept;
    void fail_next_allocation() noexcept;
    bool clear_allocation_fault() noexcept;
    void hook_next_deallocation(void (*hook)(void*) noexcept, void* context) noexcept;
    bool clear_deallocation_hook() noexcept;

}  // namespace orvyquant::test

#endif
