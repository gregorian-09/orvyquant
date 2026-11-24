#ifndef ORVYQUANT_DOMAIN_CURRENCY_ID_HPP
#define ORVYQUANT_DOMAIN_CURRENCY_ID_HPP

#include <cstdint>

namespace orvyquant {

    /// Identifies a currency under the caller's currency mapping for one simulation run.
    enum class CurrencyId : std::uint32_t {};

}  // namespace orvyquant

#endif
