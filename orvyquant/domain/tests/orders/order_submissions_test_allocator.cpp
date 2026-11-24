#include <cstddef>
#include <cstdlib>
#include <new>
#include <utility>

namespace {

    bool fail_next = false;

}  // namespace

namespace orvyquant::test {

    void fail_next_allocation() noexcept {
        fail_next = true;
    }

    bool clear_allocation_fault() noexcept {
        return std::exchange(fail_next, false);
    }

}  // namespace orvyquant::test

void* operator new(const std::size_t size) {
    if (fail_next) {
        fail_next = false;
        throw std::bad_alloc{};
    }
    if (void* const storage = std::malloc(size == 0 ? 1 : size)) {
        return storage;
    }
    throw std::bad_alloc{};
}

void operator delete(void* storage) noexcept {
    std::free(storage);
}

void operator delete(void* storage, std::size_t) noexcept {
    std::free(storage);
}
