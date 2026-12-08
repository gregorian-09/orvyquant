#ifndef ORVYQUANT_CONCEPTS_HEADERS_NUMERIC_CONCEPTS_HPP
#define ORVYQUANT_CONCEPTS_HEADERS_NUMERIC_CONCEPTS_HPP

#include <concepts>
#include <type_traits>

namespace orvyquant {

    /// Accepts integral types other than `bool`, including qualified integers.
    template <typename T>
    concept NonBooleanInteger = std::integral<T> && !std::same_as<std::remove_cv_t<T>, bool>;

}  // namespace orvyquant

#endif
