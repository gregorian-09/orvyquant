#ifndef ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP
#define ORVYQUANT_DOMAIN_NUMERIC_CONSTRAINTS_HPP

#include "orvyquant/concepts/headers/numeric_concepts.hpp"

#include <cstdint>
#include <limits>
#include <type_traits>

namespace orvyquant::detail {

    using orvyquant::NonBooleanInteger;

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
