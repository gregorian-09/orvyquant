#ifndef ORVYQUANT_DOMAIN_ROUNDING_HPP
#define ORVYQUANT_DOMAIN_ROUNDING_HPP

#include <cstdint>

namespace orvyquant {

    /// Explicit rounding behavior for exact decimal operations that cannot be represented exactly.
    enum class RoundingMode : std::uint8_t { TowardZero, AwayFromZero, HalfUp, HalfEven };

}  // namespace orvyquant

#endif
