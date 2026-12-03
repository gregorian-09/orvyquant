#ifndef ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_CONCEPTS_HPP

#include <concepts>
#include <ranges>
#include <type_traits>

namespace orvyquant {

    class ReplayEvent;

    /// Accepts integral types other than `bool`, including qualified integers.
    template <typename T>
    concept NonBooleanInteger = std::integral<T> && !std::same_as<std::remove_cv_t<T>, bool>;

    /// Accepts single-pass ranges whose values are `ReplayEvent` and whose
    /// elements, including proxies, can be read through a const event reference.
    template <typename Range>
    concept ReplayEventRange =
        std::ranges::input_range<Range> &&
        std::same_as<std::ranges::range_value_t<Range>, ReplayEvent> &&
        std::convertible_to<std::ranges::range_reference_t<Range>, const ReplayEvent&>;

}  // namespace orvyquant

#endif
