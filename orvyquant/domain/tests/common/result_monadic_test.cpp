#include "orvyquant/domain/headers/common/result.hpp"

#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace {

    using orvyquant::Result;
    using Number = Result<int, int>;

    template <typename T>
    constexpr int category(T&&) {
        constexpr bool is_const = std::is_const_v<std::remove_reference_t<T>>;
        constexpr bool is_lvalue = std::is_lvalue_reference_v<T>;
        return (is_const ? 2 : 0) + (is_lvalue ? 0 : 1);
    }

    template <typename R>
    constexpr bool forwards_each_alternative(R&& value, R&& error, int expected) {
        auto identify = [](auto&& payload) {
            return category(std::forward<decltype(payload)>(payload));
        };
        auto next = [&](auto&& payload) {
            return Number::success(identify(std::forward<decltype(payload)>(payload)));
        };

        return std::forward<R>(value).transform(identify).value() == expected &&
               std::forward<R>(value).and_then(next).value() == expected &&
               std::forward<R>(error).transform_error(identify).error() == expected &&
               std::forward<R>(error).or_else(next).value() == expected;
    }

    constexpr bool forwards_all_reference_categories() {
        auto value = Number::success(5);
        auto error = Number::failure(7);
        const auto const_value = value;
        const auto const_error = error;
        return forwards_each_alternative(value, error, 0) &&
               forwards_each_alternative(Number::success(5), Number::failure(7), 1) &&
               forwards_each_alternative(const_value, const_error, 2) &&
               forwards_each_alternative(static_cast<const Number&&>(const_value),
                                         static_cast<const Number&&>(const_error), 3);
    }

    constexpr bool only_runs_the_active_callback() {
        const auto value = Number::success(5);
        const auto error = Number::failure(7);
        int calls = 0;

        const auto mapped_error = error.transform([&](int) { return ++calls; });
        const auto chained_error = error.and_then([&](int) {
            ++calls;
            return Result<long, int>::success(1);
        });
        const auto mapped_value = value.transform_error([&](int) { return ++calls; });
        const auto recovered_value = value.or_else([&](int) {
            ++calls;
            return Result<int, long>::failure(1);
        });

        return calls == 0 && mapped_error.error() == 7 && chained_error.error() == 7 &&
               mapped_value.value() == 5 && recovered_value.value() == 5;
    }

    constexpr bool supports_void_and_error_type_changes() {
        using Status = Result<void, int>;
        int called_with = 0;
        const auto status = Number::success(5).transform([&](int value) { called_with = value; });
        static_assert(std::is_same_v<decltype(status)::value_type, void>);
        status.value();

        const auto next = status.and_then([] { return Result<long, int>::success(9L); });
        const auto mapped = status.transform([] { return 8L; });
        const auto mapped_error = Status::failure(7).transform_error([](int error) {
            return static_cast<long>(error) + 1;
        });
        static_assert(std::is_same_v<decltype(mapped_error)::error_type, long>);

        const auto success = Status::failure(7).or_else([](int error) {
            return error == 7 ? Result<void, long>::success() : Result<void, long>::failure(0);
        });
        const auto skipped = Status::failure(7).and_then([] { return Number::success(1); });

        return called_with == 5 && next.value() == 9 && mapped.value() == 8 &&
               mapped_error.error() == 8 && success.has_value() && skipped.error() == 7;
    }

    static_assert(forwards_all_reference_categories());
    static_assert(only_runs_the_active_callback());
    static_assert(supports_void_and_error_type_changes());

    struct ExplicitMove {
        explicit constexpr ExplicitMove(int initial_payload) noexcept : payload{initial_payload} {}
        explicit constexpr ExplicitMove(ExplicitMove&&) noexcept = default;
        ExplicitMove(const ExplicitMove&) = delete;

        int payload;
    };

    constexpr bool propagates_explicitly_movable_payloads() {
        using Error = Result<int, ExplicitMove>;
        using Value = Result<ExplicitMove, int>;
        const auto mapped = Error::failure(ExplicitMove{1}).transform([](int) { return 0L; });
        const auto chained = Error::failure(ExplicitMove{2}).and_then([](int) {
            return Result<long, ExplicitMove>::success(0L);
        });
        const auto recovered = Value::success(ExplicitMove{3}).or_else([](int) {
            return Result<ExplicitMove, long>::failure(0L);
        });
        const auto remapped = Value::success(ExplicitMove{4}).transform_error([](int) { return 0L; });
        return mapped.error().payload == 1 && chained.error().payload == 2 &&
               recovered.value().payload == 3 && remapped.value().payload == 4;
    }

    static_assert(propagates_explicitly_movable_payloads());

    bool accepts_member_functions_and_propagates_exceptions() {
        struct Payload {
            constexpr int read() const noexcept { return 23; }
        };

        constexpr auto member = Result<Payload, int>::success(Payload{}).transform(&Payload::read);
        static_assert(member.value() == 23);

        try {
            (void)Number::success(1).transform([](int) -> int {
                throw std::runtime_error("callback failed");
            });
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    }

    template <typename R>
    concept LvalueTransformable = requires(R& result) {
        result.transform([](int value) { return value + 1; });
    };

    static_assert(LvalueTransformable<Number>);
    static_assert(!LvalueTransformable<Result<int, std::unique_ptr<int>>>);

    bool moves_the_inactive_alternative_when_propagating() {
        using OwningError = Result<int, std::unique_ptr<int>>;
        using OwningValue = Result<std::unique_ptr<int>, int>;

        auto propagated_error = OwningError::failure(std::make_unique<int>(39))
                                    .transform([](int value) { return value + 1; });
        auto propagated_value = OwningValue::success(std::make_unique<int>(42))
                                    .transform_error([](int error) { return error + 1; });
        return propagated_error.error() && *propagated_error.error() == 39 &&
               propagated_value.value() && *propagated_value.value() == 42;
    }

}  // namespace

int main() {
    return accepts_member_functions_and_propagates_exceptions() &&
                   moves_the_inactive_alternative_when_propagating()
               ? 0
               : 1;
}
