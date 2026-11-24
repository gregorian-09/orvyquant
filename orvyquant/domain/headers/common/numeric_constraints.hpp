#ifndef ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP
#define ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP

#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace orvyquant::detail {

    template <typename T>
    concept NonBooleanInteger = std::integral<T> && !std::same_as<std::remove_cv_t<T>, bool>;

    template <NonBooleanInteger Integer>
    [[nodiscard]] constexpr bool fits_signed_64(const Integer value) noexcept {
        using Limits = std::numeric_limits<std::int64_t>;
        if constexpr (std::numeric_limits<Integer>::digits > Limits::digits) {
            if constexpr (std::is_signed_v<Integer>) {
                if (value < static_cast<Integer>(Limits::min())) {
                    return false;
                }
            }
            return value <= static_cast<Integer>(Limits::max());
        }
        return true;
    }

}  // namespace orvyquant::detail

#endif
