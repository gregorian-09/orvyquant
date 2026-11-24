#include "orvyquant/domain/headers/common/result.hpp"

#include <cstdio>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace {

    using orvyquant::Result;
    using SameTypeResult = Result<int, int>;

    constexpr auto success = SameTypeResult::success(7);
    constexpr auto failure = SameTypeResult::failure(7);
    static_assert(success.has_value() && success.value() == 7);
    static_assert(!failure.has_value() && failure.error() == 7);
    static_assert(!std::is_default_constructible_v<SameTypeResult>);
    static_assert(std::is_same_v<decltype(std::declval<SameTypeResult&>().value()), int&>);
    static_assert(std::is_same_v<decltype(std::declval<const SameTypeResult&>().error()), const int&>);
    static_assert(std::is_same_v<decltype(std::declval<SameTypeResult&&>().value()), int&&>);
    static_assert(std::is_same_v<decltype(std::declval<const SameTypeResult&&>().error()), const int&&>);

    bool wrong_alternative_throws() {
        try {
            (void)failure.value();
            return false;
        } catch (const std::bad_variant_access&) {
        }

        try {
            (void)success.error();
            return false;
        } catch (const std::bad_variant_access&) {
            return true;
        }
    }

    bool move_only_payloads_transfer_ownership() {
        using OwningResult = Result<std::unique_ptr<int>, std::unique_ptr<int>>;
        auto value = OwningResult::success(std::make_unique<int>(12));
        auto error = OwningResult::failure(std::make_unique<int>(34));
        auto extracted_value = std::move(value).value();
        auto extracted_error = std::move(error).error();
        return extracted_value && *extracted_value == 12 &&
               extracted_error && *extracted_error == 34;
    }

    struct ThrowOnCopy {
        explicit ThrowOnCopy(int initial_value) noexcept : value{initial_value} {}

        ThrowOnCopy(const ThrowOnCopy&) {
            throw std::runtime_error("copy failed");
        }

        ThrowOnCopy(ThrowOnCopy&&) noexcept = default;
        ThrowOnCopy& operator=(const ThrowOnCopy&) = default;
        ThrowOnCopy& operator=(ThrowOnCopy&&) noexcept = default;

        int value;
    };

    bool throwing_copy_preserves_the_active_alternative() {
        using CheckedResult = Result<ThrowOnCopy, int>;
        const auto incoming = CheckedResult::success(ThrowOnCopy{12});
        auto target = CheckedResult::failure(34);
        try {
            target = incoming;
            return false;
        } catch (const std::runtime_error&) {
            if (target || target.error() != 34) {
                return false;
            }
        }

        try {
            (void)incoming.transform_error([](int error) { return error; });
            return false;
        } catch (const std::runtime_error&) {
            if (!incoming || incoming.value().value != 12) {
                return false;
            }
        }

        target = CheckedResult::success(ThrowOnCopy{56});
        return target && target.value().value == 56;
    }

    struct CopyOnce {
        explicit CopyOnce(int& count) noexcept : copies{&count} {}

        CopyOnce(const CopyOnce& other) : copies{other.copies} {
            if (++*copies > 1) {
                throw std::runtime_error("unexpected second copy");
            }
        }

        CopyOnce(CopyOnce&&) noexcept = default;
        CopyOnce& operator=(const CopyOnce&) = default;
        CopyOnce& operator=(CopyOnce&&) = delete;

        int* copies;
    };

    bool switches_alternatives_without_move_assignment() {
        using CheckedResult = Result<CopyOnce, CopyOnce>;
        int value_copies = 0;
        int error_copies = 0;
        const auto value = CheckedResult::success(CopyOnce{value_copies});
        const auto error = CheckedResult::failure(CopyOnce{error_copies});
        auto target = CheckedResult::failure(CopyOnce{error_copies});

        target = value;
        if (!target || target.value().copies != &value_copies || value_copies != 1) {
            return false;
        }
        target = error;
        if (target || target.error().copies != &error_copies || error_copies != 1) {
            return false;
        }
        try {
            target = value;
        } catch (const std::runtime_error&) {
            return !target && target.error().copies == &error_copies;
        }
        return false;
    }

}  // namespace

int main() {
    if (!wrong_alternative_throws()) {
        std::fputs("Result accepted access to its inactive alternative\n", stderr);
        return 1;
    }
    if (!move_only_payloads_transfer_ownership()) {
        std::fputs("Result failed to transfer a move-only payload\n", stderr);
        return 1;
    }
    if (!throwing_copy_preserves_the_active_alternative()) {
        std::fputs("Result lost its active alternative during assignment\n", stderr);
        return 1;
    }
    if (!switches_alternatives_without_move_assignment()) {
        std::fputs("Result failed to copy across alternatives with deleted move assignment\n", stderr);
        return 1;
    }
    return 0;
}
