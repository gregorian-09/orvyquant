#ifndef ORVYQUANT_DOMAIN_ORDER_SIDE_HPP
#define ORVYQUANT_DOMAIN_ORDER_SIDE_HPP

#include <cstdint>

namespace orvyquant {

    /// Buy or sell direction from the order owner's perspective.
    enum class OrderSide : std::uint8_t { Buy, Sell };

}  // namespace orvyquant

#endif
