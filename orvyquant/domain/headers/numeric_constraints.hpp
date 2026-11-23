#ifndef ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP
#define ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP

#include <concepts>
#include <type_traits>

namespace orvyquant::detail {

    template <typename T>
    concept NonBooleanInteger = std::integral<T> && !std::same_as<std::remove_cv_t<T>, bool>;

}  // namespace orvyquant::detail

#endif
