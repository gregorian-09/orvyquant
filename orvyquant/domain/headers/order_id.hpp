#ifndef ORVYQUANT_DOMAIN_ORDER_ID_HPP
#define ORVYQUANT_DOMAIN_ORDER_ID_HPP

#include <cstdint>

namespace orvyquant {

    /// Identifies an order within a single simulation run.
    enum class OrderId : std::uint64_t {};

}  // namespace orvyquant

#endif
